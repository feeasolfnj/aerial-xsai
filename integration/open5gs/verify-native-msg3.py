#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Tie the gem5 Msg3 transport block to SCF FAPI and the native OAI Msg4."""
import argparse
import re
import struct
from pathlib import Path


def messages(path):
    with path.open("rb") as trace:
        while record := trace.read(9):
            direction, control_size, data_size = struct.unpack("<BII", record)
            if direction > 1 or not 8 <= control_size <= 32768 or data_size > 65536:
                raise ValueError("Invalid NVIPC record header")
            control = trace.read(control_size)
            payload = trace.read(data_size)
            if len(control) != control_size or len(payload) != data_size:
                raise ValueError("Truncated NVIPC record")
            kind = struct.unpack_from("<H", control, 2)[0]
            if kind >= 0x80:
                yield direction, kind, struct.unpack_from("<HH", control, 8), control, payload


def pdus(control, offset, count):
    for _ in range(count):
        kind, length = struct.unpack_from("<HH", control, offset)
        if length < 4 or offset + length > len(control):
            raise ValueError("Invalid SCF PDU length")
        yield kind, control[offset + 4:offset + length]
        offset += length


def verify_simulator(run, backend):
    if backend == "gem5" and "exiting with last active thread context" not in (run / "simulator.log").read_text():
        raise ValueError(f"{run.name} gem5 run did not exit via the RV64 program")


def verify_fronthaul(out, phy, slot_ticks, rnti, msg3, msg4, ack, backend):
    prach = re.search(r"^SCF_NATIVE_PRACH_PHY sfn=(\d+) slot=(\d+) symbol=\d+ "
                      r"preamble=(\d+) ta=(\d+)$", phy, re.MULTILINE)
    if prach is None:
        raise ValueError("Missing online PRACH detection")
    access = tuple(map(int, prach.groups()[:2]))
    prach_run = out / f"prach-{access[0]}-{access[1]}"
    verify_simulator(prach_run, backend)
    report = re.search(r"^SCF_PRACH_REPORT (?:\d+ ){4}(\d+) (\d+) \d+$",
                       (prach_run / "program.out").read_text(), re.MULTILINE)
    if report is None or report.groups() != prach.groups()[2:]:
        raise ValueError("Native PRACH does not match the simulator report")
    for stage, at, side in (("prach", access, "ul"), ("msg3", msg3, "ul"),
                            ("msg4", msg4, "dl"), ("pucch", ack, "ul")):
        program = (out / f"{stage}-{at[0]}-{at[1]}" / "program.out").read_text()
        if not re.search(rf"^SCF_FH_IQ sfn={at[0]} slot={at[1]} direction={side} packets=[1-9]\d*$",
                         program, re.MULTILINE):
            raise ValueError(f"Missing in-line {stage} IQ packets")

    first = access[0] * 20 + access[1]
    last = slot_ticks[-1] if slot_ticks else 0
    after_prach = [value for value in slot_ticks if value >= first]
    if last < ack[0] * 20 + ack[1] + 8 or after_prach != list(range(first, last + 1)):
        raise ValueError("Gap in native OAI slot progression from PRACH through Msg4 ACK")
    print(f"SCF_NATIVE_FH_PASS rnti={rnti} prach={access[0]}.{access[1]} "
          f"last={last // 20}.{last % 20} consecutive_slots={len(after_prach)}")


def verify_srb1_phy(out, at, rnti, grant, crc, payload, backend):
    run = out / f"srb1-{at[0]}-{at[1]}"
    verify_simulator(run, backend)
    guest = (run / "program.out").read_text()
    decoded = re.search(r"^SCF_SRB1_PHY_TB (.+)$", guest, re.MULTILINE)
    rrc = re.search(r"^SCF_SRB1_SETUP_COMPLETE txn=([0-3]) rrc_bytes=(\d+)$", guest, re.MULTILINE)
    if not decoded or not rrc or not payload or not grant or not crc:
        raise ValueError("Missing evidence for native SRB1 PUSCH")
    handle, harq_id, size = grant
    if crc != (handle, rnti, harq_id, 0) or payload != ((handle, rnti, harq_id, size), bytes.fromhex(decoded[1])):
        raise ValueError("Native SRB1 CRC or RX_DATA does not match gem5")
    if not re.search(rf"RNTI {rnti:04x}\) Received RRCSetupComplete", (out / "gnb.log").read_text(), re.I):
        raise ValueError("Native OAI did not accept RRCSetupComplete for this UE")
    if "registration request" not in (out / "amf.log").read_text().lower():
        raise ValueError("Open5GS did not receive the Initial Registration Request")
    print(f"SCF_NATIVE_SRB1_VERIFIED rnti={rnti} at={at[0]}.{at[1]} "
          f"rrc_transaction={rrc[1]} rrc_bytes={rrc[2]} tb_bytes={size} crc=pass amf=initial_registration_request")


def verify_connected_downlink(out, backend):
    phy = (out / "phy.log").read_text()
    decodes = re.findall(r"^SCF_NATIVE_CONNECTED_DL_PHY_RX sfn=(\d+) slot=(\d+) rnti=(\d+) tb_bytes=(\d+)$",
                         phy, re.MULTILINE)
    if not decodes or "SCF_NATIVE_OAI_NV_IPC_PASS" not in phy:
        raise ValueError("Missing live connected downlink completion")
    blocks = {}
    rnti = int(decodes[0][2])
    for frame, slot, address, size in (map(int, report) for report in decodes):
        if address != rnti or (frame, slot) in blocks:
            raise ValueError("Unexpected connected downlink address or duplicate slot")
        run = out / f"connected-dl-{frame}-{slot}"
        verify_simulator(run, backend)
        program = (run / "program.out").read_text()
        transport = re.search(r"^SCF_CONNECTED_DL_PHY_TB ([0-9a-f]+)$", program, re.MULTILINE)
        if not transport or "SCF_CONNECTED_DL_UE_HARQ 0" not in program or not re.search(
                rf"^SCF_FH_IQ sfn={frame} slot={slot} direction=dl packets=[1-9]\d*$", program, re.MULTILINE):
            raise ValueError("No CRC-passed connected TB after IQ transport")
        tb = bytes.fromhex(transport[1])
        if len(tb) != size:
            raise ValueError("Incorrect connected transport block size")
        blocks[frame, slot] = tb
    grants, transmissions = {}, {}
    uci = re.search(rf"^SCF_NATIVE_CONNECTED_UCI_GRANT sfn=(\d+) slot=(\d+) rnti={rnti} "
                    r"format=(\d+) harq=(\d+) sr=(\d+) csi=(\d+)(?: decoded_pdsch=(\d+))?$",
                    phy, re.MULTILINE)
    if not uci:
        raise ValueError("Missing live connected UCI grant")
    uci_frame, uci_slot, fmt, harq, sr, csi = map(int, uci.groups()[:6])
    if uci[7] and int(uci[7]) != len(blocks):
        raise ValueError("Connected downlink count does not match the simulator reports")
    uci_match = False
    for direction, kind, at, control, data in messages(out / "fapi.bin"):
        if direction != 0:
            continue
        if at in blocks and kind == 0x80:
            for pdu_type, pdu in pdus(control, 14, control[12]):
                if pdu_type == 1 and struct.unpack_from("<H", pdu, 2)[0] == rnti:
                    grants.setdefault(at, set()).add(struct.unpack_from("<H", pdu, 4)[0])
        elif at in blocks and kind == 0x84 and struct.unpack_from("<H", control, 12)[0] == 1:
            length, index = struct.unpack_from("<IH", control, 14)
            if length == len(data):
                transmissions[at, index] = data
        elif at == (uci_frame, uci_slot) and kind == 0x81:
            for pdu_type, pdu in pdus(control, 17, control[12]):
                if (pdu_type == 2 and struct.unpack_from("<H", pdu, 0)[0] == rnti and pdu[12] == fmt
                        and struct.unpack_from("<BHH", pdu, 39) == (sr, harq, csi)):
                    uci_match = True
    if not uci_match:
        raise ValueError("The UCI allocation does not match the native FAPI capture")
    for at, tb in blocks.items():
        if not any(transmissions.get((at, index)) == tb for index in grants.get(at, ())):
            raise ValueError(f"The decoded TB at {at[0]}.{at[1]} does not match native FAPI TX_DATA")
        print(f"SCF_NATIVE_CONNECTED_DL_VERIFIED backend={backend} rnti={rnti} at={at[0]}.{at[1]} "
              f"tb_bytes={len(tb)} crc=pass tx_data=exact uci_grant={uci_frame}.{uci_slot} "
              f"format={fmt} harq_bits={harq} sr_bits={sr} csi_bits={csi}")


def verify(out, require_pucch_phy=False, require_pdsch_phy=False, backend="gem5",
           require_fronthaul=False, require_srb1=False):
    phy = (out / "phy.log").read_text()
    match = re.search(
        r"^SCF_NATIVE_MSG3_PHY_RX sfn=(\d+) slot=(\d+) tc_rnti=(\d+) tb_bytes=(\d+)$",
        phy, re.MULTILINE,
    )
    if not match:
        raise ValueError("Native probe did not report a physical Msg3 decode")
    sfn, slot, rnti, size = map(int, match.groups())
    if size != 36:
        raise ValueError("Expected the 36-byte Msg3 allocation")

    msg3_run = out / f"msg3-{sfn}-{slot}"
    program = (msg3_run / "program.out").read_text()
    decoded = re.search(r"^SCF_MSG3_PHY_TB (.*)$", program, re.MULTILINE)
    if decoded is None:
        raise ValueError("RV64 program did not report the decoded Msg3 transport block")
    payload = bytes.fromhex(decoded[1])
    verify_simulator(msg3_run, backend)
    if len(payload) != size or payload[0] != 0x34:
        raise ValueError("Invalid decoded UL-CCCH transport block")

    msg3 = (sfn, slot)
    srb1_report = re.search(rf"^SCF_NATIVE_SRB1_PHY_RX sfn=(\d+) slot=(\d+) rnti={rnti} ",
                            phy, re.MULTILINE)
    if require_srb1 and not srb1_report:
        raise ValueError("Missing native post-access SRB1 report")
    srb1 = tuple(map(int, srb1_report.groups())) if srb1_report else None
    srb1_grant = srb1_crc = srb1_data = None
    grant = None
    crc = None
    rx_data = None
    msg4_sent = {}
    tx_data = {}
    pucch_handles = {}
    ack_reports = {}
    slot_ticks = []
    later_ul = {}
    for direction, kind, at, control, data in messages(out / "fapi.bin"):
        if direction == 0 and kind == 0x81 and at == msg3:
            for pdu_type, pdu in pdus(control, 17, control[12]):
                if pdu_type == 1 and struct.unpack_from("<H", pdu, 2)[0] == rnti:
                    if struct.unpack_from("<H", pdu, 73)[0] != 8 or pdu[17] != 1:
                        raise ValueError("Msg3 PUSCH is not the measured 8 RB/MCS 1 grant")
                    grant = struct.unpack_from("<I", pdu, 4)[0]
        elif direction == 1 and kind == 0x86 and at == msg3:
            crc = struct.unpack_from("<I H B B", control, 14)
        elif direction == 1 and kind == 0x85 and at == msg3:
            rx_data = (struct.unpack_from("<I H B I", control, 14), data)
        elif direction == 1 and kind == 0x86 and at == srb1:
            srb1_crc = struct.unpack_from("<I H B B", control, 14)
        elif direction == 1 and kind == 0x85 and at == srb1:
            srb1_data = (struct.unpack_from("<I H B I", control, 14), data)
        elif direction == 0 and kind == 0x80 and at > msg3:
            for pdu_type, pdu in pdus(control, 14, control[12]):
                if pdu_type == 1:
                    address, index = struct.unpack_from("<HH", pdu, 2)
                    if address == rnti:
                        msg4_sent[at] = (index, pdu)
        elif direction == 0 and kind == 0x84 and at > msg3 and struct.unpack_from("<H", control, 12)[0] == 1:
            length, index = struct.unpack_from("<IH", control, 14)
            if length != len(data):
                raise ValueError("Invalid TX_DATA length")
            tx_data[at] = (index, data)
        elif direction == 0 and kind == 0x81 and at > msg3:
            for pdu_type, pdu in pdus(control, 17, control[12]):
                if pdu_type == 2 and struct.unpack_from("<H", pdu)[0] == rnti and pdu[12] == 0:
                    pucch_handles[at] = struct.unpack_from("<I", pdu, 2)[0]
                elif pdu_type == 1 and len(pdu) >= 91 and struct.unpack_from("<H", pdu, 2)[0] == rnti:
                    if struct.unpack_from("<H", pdu)[0] & 1:
                        start, rb_size = struct.unpack_from("<HH", pdu, 71)
                        tb_bytes = struct.unpack_from("<I", pdu, 85)[0]
                        later_ul[at] = (start, rb_size, pdu[17], tb_bytes)
                        if at == srb1:
                            srb1_grant = (struct.unpack_from("<I", pdu, 4)[0], pdu[83], tb_bytes)
        elif direction == 1 and kind == 0x87 and at > msg3:
            for pdu_type, pdu in pdus(control, 14, struct.unpack_from("<H", control, 12)[0]):
                if pdu_type == 1 and len(pdu) == 16 and pdu[0] == 2:
                    handle, address, fmt = struct.unpack_from("<IHB", pdu, 1)
                    if address == rnti and fmt == 0 and pdu[-3:] == b"\x01\x00\x00":
                        ack_reports[at] = handle
        elif direction == 1 and kind == 0x82:
            slot_ticks.append(at[0] * 20 + at[1])

    if grant is None or crc is None or crc[:2] != (grant, rnti) or crc[3] != 0:
        raise ValueError("No matching successful CRC.indication")
    if rx_data != ((grant, rnti, crc[2], size), payload):
        raise ValueError("FAPI RX_DATA differs from RV64 Msg3 output")
    if srb1:
        verify_srb1_phy(out, srb1, rnti, srb1_grant, srb1_crc, srb1_data, backend)

    phy_ack = re.search(rf"^SCF_NATIVE_MSG4_PHY_ACK sfn=(\d+) slot=(\d+) tc_rnti={rnti}$", phy, re.MULTILINE)
    if (require_pucch_phy or require_pdsch_phy or require_fronthaul) and phy_ack is None:
        raise ValueError("Native probe did not return a PUCCH ACK detected from IQ")
    ack_source = "fixture"
    if phy_ack:
        ack_sfn, ack_slot = map(int, phy_ack.groups())
        run = out / f"pucch-{ack_sfn}-{ack_slot}"
        if (run / "program.out").read_text().splitlines().count("SCF_PUCCH_PHY_HARQ 0") != 1:
            raise ValueError("PUCCH decoder did not detect the ACK")
        verify_simulator(run, backend)
        ack_handle = pucch_handles.get((ack_sfn, ack_slot))
        if ack_handle is None or ack_reports.get((ack_sfn, ack_slot)) != ack_handle:
            raise ValueError("FAPI UCI ACK does not match the scheduled PUCCH resource")
        ack_source = f"pucch_iq@{ack_sfn}.{ack_slot}"

    gnb = (out / "gnb.log").read_text()
    if not re.search(rf"UE\s+{rnti:04x}: Received Ack of Msg4\. CBRA procedure succeeded", gnb):
        raise ValueError("OAI did not complete contention resolution for this RNTI")
    for at, (index, pdu) in msg4_sent.items():
        tx_index, tb = tx_data.get(at, (None, b""))
        if tx_index != index or not tb.startswith(b"\x3e" + payload[1:7]):
            continue
        if len(tb) < 10 or tb[7] != 0 or tb[8] == 0 or 9 + tb[8] > len(tb):
            raise ValueError("Missing or truncated Msg4 SRB0 payload")
        if len(pdu) < 81 or pdu[12] != 1 or struct.unpack_from("<I", pdu, 19)[0] != len(tb):
            raise ValueError("Unexpected Msg4 PDSCH codeword size")
        bwp_size, bwp_start = struct.unpack_from("<HH", pdu, 6)
        rb_start, rb_count = struct.unpack_from("<HH", pdu, 74)
        dmrs = struct.unpack_from("<H", pdu, 28)[0]
        pdsch_decision = re.search(
            rf"^SCF_NATIVE_MSG4_PHY_DECISION sfn={at[0]} slot={at[1]} tc_rnti={rnti} feedback=0$",
            phy, re.MULTILINE,
        )
        pdsch_source = "fapi"
        if (require_pdsch_phy or require_fronthaul) and pdsch_decision is None:
            raise ValueError("No native feedback decision from Msg4 PDSCH IQ")
        if pdsch_decision:
            run = out / f"msg4-{at[0]}-{at[1]}"
            verify_simulator(run, backend)
            program = (run / "program.out").read_text()
            result = re.search(r"^SCF_MSG4_PHY_TB ([a-f0-9]+)$", program, re.MULTILINE)
            if not result or bytes.fromhex(result[1]) != tb:
                raise ValueError("RV64 Msg4 decode differs from native PDSCH TX_DATA")
            if not re.search(
                rf"^SCF_MSG4_IQ sfn={at[0]} slot={at[1]} rnti={rnti} fft=\d+ "
                rf"rb={bwp_start + rb_start}\+{rb_count} symbols={pdu[79]}\+{pdu[80]} "
                r"crc=0 syndrome=0 iterations=[1-9]\d* identity=match$",
                program, re.MULTILINE,
            ):
                raise ValueError("Msg4 IQ report does not match the native grant, CRC, and contention identity")
            if ("SCF_MSG4_UE_HARQ 0" not in program.splitlines() or phy_ack is None
                or pdsch_decision.start() >= phy_ack.start()):
                raise ValueError("Native PUCCH did not follow the ACK decision from the PDSCH IQ")
            pdsch_source = "iq+crc+identity"
        if require_fronthaul:
            verify_fronthaul(out, phy, slot_ticks, rnti, msg3, at, (ack_sfn, ack_slot), backend)
            first = min((key for key in later_ul if key > (ack_sfn, ack_slot)), default=None)
            if first:
                start, rb_size, mcs, tb_bytes = later_ul[first]
                print(f"SCF_NATIVE_POST_ACK_UL_GRANT rnti={rnti} at={first[0]}.{first[1]} "
                      f"rb={start}+{rb_size} mcs={mcs} tb_bytes={tb_bytes}")
        print(f"SCF_NATIVE_MSG3_MSG4_VERIFIED rnti={rnti} msg3={sfn}.{slot} "
              f"msg3_bytes={size} crc=pass msg4={at[0]}.{at[1]} "
              f"msg4_bytes={len(tb)} srb0_bytes={tb[8]} contention_identity=match "
              f"pdsch={pdsch_source} ack={ack_source} backend={backend}")
        print(f"SCF_NATIVE_MSG4_PDSCH bwp={bwp_start}+{bwp_size} rb={rb_start}+{rb_count} "
              f"qm={pdu[15]} mcs={pdu[16]} rv={pdu[18]} symbols={pdu[79]}+{pdu[80]} dmrs=0x{dmrs:04x}")
        return
    raise ValueError("OAI Msg4 did not carry the decoded Msg3 contention identity")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("--require-pucch-phy", action="store_true")
    parser.add_argument("--require-pdsch-phy", action="store_true")
    parser.add_argument("--require-fronthaul", action="store_true")
    parser.add_argument("--require-native-srb1", action="store_true")
    parser.add_argument("--backend", choices=("gem5", "qemu"), default="gem5")
    parser.add_argument("--connected-downlink-backend", choices=("gem5", "qemu"))
    args = parser.parse_args()
    verify(args.run, args.require_pucch_phy, args.require_pdsch_phy, args.backend,
           args.require_fronthaul, args.require_native_srb1)
    if args.connected_downlink_backend:
        verify_connected_downlink(args.run, args.connected_downlink_backend)
