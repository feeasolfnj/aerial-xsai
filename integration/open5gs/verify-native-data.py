#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Verify that the native Aerial PHY path carried ICMP and UDP through UPF."""
import argparse
import re
import runpy
import struct
from pathlib import Path

HERE = Path(__file__).parent
AUTH = runpy.run_path(str(HERE / "verify-native-auth.py"))
DATA = runpy.run_path(str(HERE / "native-data.py"))
SCF = AUTH["SCF"]
REQUIRE = AUTH["require"]


def downlink_sdu(tb):
    offset = 0
    while offset < len(tb):
        header = tb[offset]
        offset += 1
        lcid = header & 63
        if lcid == 63:
            return
        if lcid == 61:  # Timing Advance command.
            offset += 1
            continue
        if lcid not in (1, 2, 4):
            raise ValueError(f"Unexpected downlink MAC LCID {lcid}")
        width = 2 if header & 64 else 1
        end = offset + width
        if end > len(tb):
            raise ValueError("Truncated MAC subheader")
        length = int.from_bytes(tb[offset:end], "big")
        offset = end + length
        if offset > len(tb):
            raise ValueError("Truncated MAC subPDU")
        pdu = tb[end:offset]
        if lcid != 4 or not pdu or not pdu[0] & 0x80:
            continue  # Skip SRB traffic and RLC STATUS.
        if len(pdu) < 26 or pdu[0] & 0x3c or not pdu[3] & 0x80:
            raise ValueError("Expected a complete IPv4 DRB SDU in the lab bearer configuration")
        ip = pdu[6:]
        if ip[0] != 0x45 or int.from_bytes(ip[2:4], "big") != len(ip) or DATA["checksum"](ip[:20]):
            raise ValueError("Downlink DRB did not contain a complete IPv4 packet")
        yield ip


def tx_data_payloads(control, data):
    count = struct.unpack_from("<H", control, 12)[0]
    if len(control) != 14 + count * 18:
        raise ValueError("Unexpected TX_DATA TLV layout")
    for index in range(count):
        size, _, tlvs, tag, length, start = struct.unpack_from("<IHIHHI", control, 14 + index * 18)
        if tlvs != 1 or tag != 2 or length != size or start + length > len(data):
            raise ValueError("Invalid TX_DATA TLV payload extent")
        yield data[start:start + length]


def verify(run, backend):
    ue = DATA["session_address"](run)
    phy = (run / "phy.log").read_text()
    gnb = (run / "gnb.log").read_text()
    downlink = {}
    flows = set()
    def radio_time(report):
        return tuple(map(int, report.parent.name.split("-")[-2:]))

    required = {("DL", "ICMP"), ("DL", "UDP")}
    for report in sorted(run.glob("data-dl-*/program.out"), key=radio_time):
        frame, slot = radio_time(report)
        SCF["verify_simulator"](report.parent, backend)
        guest = report.read_text()
        REQUIRE(rf"^SCF_FH_IQ sfn={frame} slot={slot} direction=dl packets=[1-9]\d*$", guest, "DRB downlink IQ")
        REQUIRE(r"^SCF_CONNECTED_DL_UE_HARQ 0$", guest, "DRB downlink CRC")
        tb = bytes.fromhex(REQUIRE(r"^SCF_CONNECTED_DL_PHY_TB ([0-9a-f]+)$", guest, "DRB downlink payload")[1])
        downlink[frame, slot] = tb
        for ip in downlink_sdu(tb):
            flow = AUTH["PCAP"]["data_flow"](ip, str(ue))
            if flow:
                flows.add(flow)
        if flows == required:
            break
    if flows != required:
        raise ValueError(f"The simulated UE decoded only these expected return flows: {sorted(flows)}")

    uplink = {}
    for index, (frame, slot, rnti, size) in enumerate(re.findall(
            r"^SCF_NATIVE_DATA_UL_PHY_RX sfn=(\d+) slot=(\d+) rnti=(\d+) tb_bytes=(\d+)$", phy, re.M)):
        frame, slot, rnti, size = map(int, (frame, slot, rnti, size))
        stage = run / f"data-ul-{frame}-{slot}"
        SCF["verify_simulator"](stage, backend)
        guest = (stage / "program.out").read_text()
        REQUIRE(rf"^SCF_FH_IQ sfn={frame} slot={slot} direction=ul packets=[1-9]\d*$", guest, "DRB uplink IQ")
        tb = bytes.fromhex(REQUIRE(r"^SCF_DATA_UL_PHY_TB (.+)$", guest, "DRB uplink payload")[1])
        if tb != DATA["transport_block"](ue, index, size):
            raise ValueError("Decoded uplink differs from the intended UE packet")
        uplink[frame, slot] = (rnti, tb)
    if len(uplink) != 2 or len({rnti for rnti, _ in uplink.values()}) != 1:
        raise ValueError("Expected both uplink packets from the same UE")

    rx, crc, matched = {}, {}, set()
    for direction, kind, at, control, payload in SCF["messages"](run / "fapi.bin"):
        if direction == 0 and kind == 0x84 and at in downlink:
            if downlink[at] in tx_data_payloads(control, payload):
                matched.add(at)
        elif direction == 1 and at in uplink:
            if kind == 0x85:
                rx[at] = (struct.unpack_from("<IHBI", control, 14), payload)
            elif kind == 0x86:
                crc[at] = struct.unpack_from("<IHBB", control, 14)
    if matched != set(downlink) or set(rx) != set(uplink) or set(crc) != set(uplink):
        raise ValueError("Missing FAPI records for a data-plane IQ transfer")
    for at, (rnti, tb) in uplink.items():
        if crc[at][1] != rnti or crc[at][3] or rx[at] != ((crc[at][0], rnti, crc[at][2], len(tb)), tb):
            raise ValueError("Data-plane IQ output differs from the MAC's FAPI RX_DATA or CRC")

    ul_teid = int(REQUIRE(r"PDU Session ID=1, incoming TEID=0x([0-9a-f]+)", gnb, "UPF uplink TEID")[1], 16)
    dl_teid = int(REQUIRE(r"PDU Session Setup Response: ID=1, outgoing TEID=0x([0-9a-f]+)", gnb, "OAI downlink TEID")[1], 16)
    AUTH["PCAP"]["verify"](run / "core.pcap", str(ue), {"UL": ul_teid, "DL": dl_teid})
    REQUIRE(rf"^DATA_NETWORK_UDP_PASS ue={re.escape(str(ue))} uplink=585341495550 downlink=4e45542d4f4b$",
            (run / "dn.log").read_text(), "UDP echo from the isolated data-network host")
    print(f"SCF_NATIVE_DATA_VERIFIED backend={backend} ue={ue} peer={DATA['PEER']} icmp=echo_request+echo_reply "
          "udp=XSAIUP+NET-OK fapi=iq+crc open5gs=n3+n6")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("--backend", required=True, choices=("qemu", "gem5"))
    args = parser.parse_args()
    verify(args.run, args.backend)
