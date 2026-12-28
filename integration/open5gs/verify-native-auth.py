#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Verify live XSAI UCI, SRB1 authentication and the Open5GS N2 response."""
import argparse
import re
import runpy
import struct
import subprocess
from pathlib import Path

HERE = Path(__file__).parent
SCF = runpy.run_path(str(HERE / "verify-native-msg3.py"))
PCAP = runpy.run_path(str(HERE / "verify-capture.py"))


def require(pattern, text, label):
    match = re.search(pattern, text, re.MULTILINE)
    if not match:
        raise ValueError(f"Missing {label}")
    return match


def tiny_length(data, offset):
    if offset >= len(data):
        raise ValueError("Truncated aligned PER length")
    length = data[offset]
    if length < 128:
        return length, offset + 1
    if length >= 192 or offset + 1 == len(data):
        raise ValueError("Unsupported fragmented aligned PER length")
    return (length & 63) * 256 + data[offset + 1], offset + 2


def n2_data(path):
    for _, packet in PCAP["packets"](path):
        _, _, proto, payload = PCAP["ipv4"](packet)
        if proto != 132 or len(payload) < 12:
            continue
        sport, dport = struct.unpack_from("!HH", payload)
        offset = 12
        while offset + 4 <= len(payload):
            kind, flags, size = struct.unpack_from("!BBH", payload, offset)
            if size < 4 or offset + size > len(payload):
                raise ValueError("Invalid SCTP chunk")
            chunk = payload[offset:offset + size]
            offset += (size + 3) & ~3
            if kind or flags & 3 != 3 or size < 21 or chunk[12:16] != b"\x00\x00\x00\x3c":
                continue
            direction = "UL" if dport == 38412 else "DL" if sport == 38412 else None
            if direction:
                yield direction, chunk[16:]


def ngap_fields(ngap):
    size, off = tiny_length(ngap, 3)
    if off + size != len(ngap) or len(ngap) - off < 3 or ngap[off]:
        raise ValueError("Invalid native lab NGAP message")
    size = struct.unpack_from("!H", ngap, off + 1)[0]
    off += 3
    fields = {}
    for _ in range(size):
        ident = struct.unpack_from("!H", ngap, off)[0]
        extent, off = tiny_length(ngap, off + 3)
        fields[ident] = ngap[off:off + extent]
        off += extent
    if off != len(ngap):
        raise ValueError("NGAP information element length mismatch")
    return fields


def n2_nas(path):
    for direction, ngap in n2_data(path):
        if ngap[:2] not in (b"\x00\x04", b"\x00\x2e", b"\x00\x0e"):
            continue
        if (direction, ngap[1]) not in (("DL", 4), ("UL", 46), ("DL", 14)):
            raise ValueError("NGAP procedure direction mismatch")
        fields = ngap_fields(ngap)
        if not {10, 85} <= set(fields):
            raise ValueError("NGAP message lacks UE IDs")
        nas = fields.get(38, b"")
        if nas:
            size, off = tiny_length(nas, 0)
            if size + off != len(nas):
                raise ValueError("Invalid NAS PDU size")
            nas = nas[off:]
        yield direction, ngap[1], (fields[10], fields[85]), nas


def verify_security(run, backend, extractor, phy, rnti, downlink_nas):
    frame, slot, size = map(int, require(
        rf"^SCF_NATIVE_SECURITY_DL_PHY_RX sfn=(\d+) slot=(\d+) rnti={rnti} tb_bytes=(\d+)$",
        phy, "live Security Mode Command PDSCH").groups())
    stage = run / f"security-dl-{frame}-{slot}"
    SCF["verify_simulator"](stage, backend)
    guest = (stage / "program.out").read_text()
    require(rf"^SCF_FH_IQ sfn={frame} slot={slot} direction=dl packets=[1-9]\d*$", guest, "downlink IQ")
    require(r"^SCF_CONNECTED_DL_UE_HARQ 0$", guest, "security PDSCH CRC")
    tb = require(r"^SCF_CONNECTED_DL_PHY_TB ([0-9a-f]+)$", guest, "decoded security TB")[1]
    if len(bytes.fromhex(tb)) != size:
        raise ValueError("Security mode TB differs from its grant")
    extracted = subprocess.run([str(extractor), "--extract-security"], input=tb+"\n",
                               text=True, capture_output=True, check=True)
    if bytes.fromhex(extracted.stdout) != downlink_nas:
        raise ValueError("Security Mode Command from IQ differs from N2")
    print(f"SCF_NATIVE_SECURITY_DL_VERIFIED backend={backend} rnti={rnti} at={frame}.{slot} "
          f"tb_bytes={size} crc=pass nas_matches_n2=1")


def verify_security_uplink(run, backend, phy, rnti, endpoint):
    frame, slot, size = map(int, require(
        rf"^SCF_NATIVE_SECURITY_UL_PHY_RX sfn=(\d+) slot=(\d+) rnti={rnti} tb_bytes=(\d+)$",
        phy, "live Security Mode Complete PUSCH").groups())
    stage = run / f"security-ul-{frame}-{slot}"
    SCF["verify_simulator"](stage, backend)
    guest = (stage / "program.out").read_text()
    require(rf"^SCF_FH_IQ sfn={frame} slot={slot} direction=ul packets=[1-9]\d*$", guest, "security uplink IQ")
    tb = bytes.fromhex(require(r"^SCF_SECURITY_UL_PHY_TB (.+)$", guest, "security uplink TB")[1])
    crc, rx = None, None
    for direction, kind, at, control, data in SCF["messages"](run / "fapi.bin"):
        if direction == 1 and at == (frame, slot):
            if kind == 0x85:
                rx = (struct.unpack_from("<IHBI", control, 14), data)
            elif kind == 0x86:
                crc = struct.unpack_from("<IHBB", control, 14)
    if len(tb) != size or crc is None or crc[1] != rnti or crc[3] or rx != ((crc[0], rnti, crc[2], size), tb):
        raise ValueError("Security uplink FAPI TB or CRC mismatch")
    completion = False
    for direction, procedure, address, nas in n2_nas(run / "core.pcap"):
        if address != endpoint:
            continue
        if direction == "UL" and nas[:2] == b"\x7e\x04" and nas[7:10] == b"\x7e\x00\x5e":
            completion = True
        if direction == "DL" and procedure == 14 and completion:
            print(f"SCF_NATIVE_SECURITY_UL_VERIFIED backend={backend} rnti={rnti} at={frame}.{slot} "
                  "crc=pass n2=security_mode_complete open5gs=initial_context_setup_request")
            return
    raise ValueError("No same-UE Initial Context Setup after Security Mode Complete")


def verify_access_security(run, dl_backend, ul_backend, extractor, phy, gnb, rnti):
    clear = require(rf"^SCF_NATIVE_CONNECTED_DL_PHY_RX sfn=(\d+) slot=(\d+) rnti={rnti} ",
                    phy, "original authentication challenge")
    auth_program = run / f"connected-dl-{clear[1]}-{clear[2]}" / "program.out"
    challenge = require(r"^SCF_CONNECTED_DL_PHY_TB ([0-9a-f]+)$", auth_program.read_text(), "authentication TB")[1]
    frame, slot, size = map(int, require(
        rf"^SCF_NATIVE_AS_SECURITY_DL_PHY_RX sfn=(\d+) slot=(\d+) rnti={rnti} tb_bytes=(\d+)$",
        phy, "RRC SecurityModeCommand PDSCH").groups())
    stage = run / f"as-security-dl-{frame}-{slot}"
    SCF["verify_simulator"](stage, dl_backend)
    command = require(r"^SCF_CONNECTED_DL_PHY_TB ([0-9a-f]+)$", (stage / "program.out").read_text(),
                      "actual access security IQ TB")[1]
    if len(bytes.fromhex(command)) != size:
        raise ValueError("Access security TB length mismatch")
    prepared = subprocess.run([str(extractor), "--as-security-response"], input=f"{challenge}\n{command}\n",
                              text=True, capture_output=True, check=True)
    pdcp = bytes.fromhex(prepared.stdout)
    print(f"SCF_NATIVE_AS_SECURITY_DL_VERIFIED backend={dl_backend} rnti={rnti} at={frame}.{slot} "
          "crc=pass rrc=security_mode_command pdcp_integrity=pass")
    if not ul_backend:
        return
    frame, slot, size = map(int, require(
        rf"^SCF_NATIVE_AS_SECURITY_UL_PHY_RX sfn=(\d+) slot=(\d+) rnti={rnti} tb_bytes=(\d+)$",
        phy, "RRC SecurityModeComplete PUSCH").groups())
    stage = run / f"as-security-ul-{frame}-{slot}"
    SCF["verify_simulator"](stage, ul_backend)
    guest = (stage / "program.out").read_text()
    tb = bytes.fromhex(require(r"^SCF_AS_SECURITY_UL_PHY_TB (.+)$", guest, "decoded RRC SecurityModeComplete")[1])
    if len(tb) != size or tb[:4] != bytes((1, len(pdcp) + 2, 0x80, 3)) or tb[4:4 + len(pdcp)] != pdcp:
        raise ValueError("Protected PDCP PDU differs from the decoded AS SecurityModeComplete TB")
    for direction, kind, at, control, payload in SCF["messages"](run / "fapi.bin"):
        if direction == 1 and kind == 0x85 and at == (frame, slot) and payload == tb:
            if struct.unpack_from("<H", control, 18)[0] == rnti:
                break
    else:
        raise ValueError("Missing actual AS security FAPI RX_DATA")
    ue = require(rf"UE ID (\d+) RNTI {rnti:04x}\) Received Security Mode Complete",
                 gnb, "OAI accepts protected RRC SecurityModeComplete")[1]
    require(rf"UE {ue}: .*Generate NR UECapabilityEnquiry", gnb, "same-UE capability query")
    print(f"SCF_NATIVE_AS_SECURITY_UL_VERIFIED backend={ul_backend} rnti={rnti} at={frame}.{slot} "
          "rrc=security_mode_complete next=ue_capability_enquiry")


def verify_capability(run, dl_backend, ul_backend, extractor, phy, gnb, rnti, endpoint):
    dl_frame, dl_slot, dl_size = map(int, require(
        rf"^SCF_NATIVE_CAPABILITY_DL_PHY_RX sfn=(\d+) slot=(\d+) rnti={rnti} tb_bytes=(\d+)$",
        phy, "capability enquiry PDSCH").groups())
    stage = run / f"capability-dl-{dl_frame}-{dl_slot}"
    SCF["verify_simulator"](stage, dl_backend)
    guest = (stage / "program.out").read_text()
    require(rf"^SCF_FH_IQ sfn={dl_frame} slot={dl_slot} direction=dl packets=[1-9]\d*$", guest, "capability downlink IQ")
    require(r"^SCF_CONNECTED_DL_UE_HARQ 0$", guest, "capability downlink CRC")
    query = require(r"^SCF_CONNECTED_DL_PHY_TB ([0-9a-f]+)$", guest, "capability enquiry TB")[1]
    if len(bytes.fromhex(query)) != dl_size:
        raise ValueError("Capability enquiry TB differs from the grant size")

    clear = require(rf"^SCF_NATIVE_CONNECTED_DL_PHY_RX sfn=(\d+) slot=(\d+) rnti={rnti} ",
                    phy, "original authentication challenge")
    challenge = require(r"^SCF_CONNECTED_DL_PHY_TB ([0-9a-f]+)$",
                        (run / f"connected-dl-{clear[1]}-{clear[2]}" / "program.out").read_text(), "authentication TB")[1]
    response = subprocess.run([str(extractor), "--capability-response"], input=f"{challenge}\n{query}\n",
                              text=True, capture_output=True, check=True)
    pdcp = bytes.fromhex(response.stdout)
    frame, slot, size = map(int, require(
        rf"^SCF_NATIVE_CAPABILITY_UL_PHY_RX sfn=(\d+) slot=(\d+) rnti={rnti} tb_bytes=(\d+)$",
        phy, "capability response PUSCH").groups())
    stage = run / f"capability-ul-{frame}-{slot}"
    SCF["verify_simulator"](stage, ul_backend)
    guest = (stage / "program.out").read_text()
    require(rf"^SCF_FH_IQ sfn={frame} slot={slot} direction=ul packets=[1-9]\d*$", guest, "capability uplink IQ")
    tb = bytes.fromhex(require(r"^SCF_CAPABILITY_UL_PHY_TB (.+)$", guest, "capability response TB")[1])
    if len(tb) != size or tb[:4] != bytes((1, len(pdcp) + 2, 0x80, 4)) or tb[4:4 + len(pdcp)] != pdcp:
        raise ValueError("Capability response differs from the verified SRB1 PDU")

    crc = rx = None
    downlink = False
    for direction, kind, at, control, payload in SCF["messages"](run / "fapi.bin"):
        if direction == 0 and kind == 0x84 and at == (dl_frame, dl_slot):
            downlink |= payload == bytes.fromhex(query)
        elif direction == 1 and at == (frame, slot):
            if kind == 0x85:
                rx = (struct.unpack_from("<IHBI", control, 14), payload)
            elif kind == 0x86:
                crc = struct.unpack_from("<IHBB", control, 14)
    if not downlink or crc is None or crc[1] != rnti or crc[3] or rx != ((crc[0], rnti, crc[2], size), tb):
        raise ValueError("Capability IQ differs from the captured FAPI TX_DATA, RX_DATA or CRC")
    require(rf"UE ID \d+ RNTI {rnti:04x}\) Received UE capabilities", gnb, "OAI accepts UE capability")

    procedures = []
    for direction, raw in n2_data(run / "core.pcap"):
        if direction == "UL" and raw[:2] in (b"\x00\x2c", b"\x20\x0e"):
            fields = ngap_fields(raw)
            if (fields.get(10), fields.get(85)) == endpoint:
                procedures.append(raw[:2])
    if procedures != [b"\x00\x2c", b"\x20\x0e"]:
        raise ValueError("Missing ordered same-UE capability indication and Initial Context Setup Response on N2")
    print(f"SCF_NATIVE_CAPABILITY_VERIFIED dl_backend={dl_backend} ul_backend={ul_backend} rnti={rnti} "
          f"dl={dl_frame}.{dl_slot} ul={frame}.{slot} crc=pass pdcp_integrity=pass "
          "n2=ue_radio_capability_info_indication,initial_context_setup_response")


def verify_registration(run, dl_backend, ul_backend, extractor, phy, rnti, endpoint):
    dl_frame, dl_slot, dl_size = map(int, require(
        rf"^SCF_NATIVE_REGISTRATION_DL_PHY_RX sfn=(\d+) slot=(\d+) rnti={rnti} tb_bytes=(\d+)$",
        phy, "Registration Accept PDSCH").groups())
    stage = run / f"registration-dl-{dl_frame}-{dl_slot}"
    SCF["verify_simulator"](stage, dl_backend)
    guest = (stage / "program.out").read_text()
    require(rf"^SCF_FH_IQ sfn={dl_frame} slot={dl_slot} direction=dl packets=[1-9]\d*$", guest, "registration downlink IQ")
    require(r"^SCF_CONNECTED_DL_UE_HARQ 0$", guest, "registration downlink CRC")
    accept = require(r"^SCF_CONNECTED_DL_PHY_TB ([0-9a-f]+)$", guest, "Registration Accept TB")[1]
    if len(bytes.fromhex(accept)) != dl_size:
        raise ValueError("Registration Accept TB differs from the grant size")
    clear = require(rf"^SCF_NATIVE_CONNECTED_DL_PHY_RX sfn=(\d+) slot=(\d+) rnti={rnti} ", phy, "authentication challenge")
    challenge = require(r"^SCF_CONNECTED_DL_PHY_TB ([0-9a-f]+)$",
                        (run / f"connected-dl-{clear[1]}-{clear[2]}" / "program.out").read_text(), "authentication TB")[1]

    def extract(mode):
        result = subprocess.run([str(extractor), mode], input=f"{challenge}\n{accept}\n",
                                text=True, capture_output=True, check=True)
        return bytes.fromhex(result.stdout)

    nas_accept = extract("--extract-registration")
    pdcp = extract("--registration-response")
    frame, slot, size = map(int, require(
        rf"^SCF_NATIVE_REGISTRATION_UL_PHY_RX sfn=(\d+) slot=(\d+) rnti={rnti} tb_bytes=(\d+)$",
        phy, "Registration Complete PUSCH").groups())
    stage = run / f"registration-ul-{frame}-{slot}"
    SCF["verify_simulator"](stage, ul_backend)
    guest = (stage / "program.out").read_text()
    require(rf"^SCF_FH_IQ sfn={frame} slot={slot} direction=ul packets=[1-9]\d*$", guest, "registration uplink IQ")
    tb = bytes.fromhex(require(r"^SCF_REGISTRATION_UL_PHY_TB (.+)$", guest, "Registration Complete TB")[1])
    if len(tb) != size or tb[:4] != bytes((1, len(pdcp) + 2, 0x80, 5)) or tb[4:4 + len(pdcp)] != pdcp:
        raise ValueError("Registration Complete differs from the protected SRB1 PDU")

    crc = rx = None
    downlink = False
    for direction, kind, at, control, payload in SCF["messages"](run / "fapi.bin"):
        if direction == 0 and kind == 0x84 and at == (dl_frame, dl_slot):
            downlink |= payload == bytes.fromhex(accept)
        elif direction == 1 and at == (frame, slot):
            if kind == 0x85:
                rx = (struct.unpack_from("<IHBI", control, 14), payload)
            elif kind == 0x86:
                crc = struct.unpack_from("<IHBB", control, 14)
    if not downlink or crc is None or crc[1] != rnti or crc[3] or rx != ((crc[0], rnti, crc[2], size), tb):
        raise ValueError("Registration IQ differs from the captured FAPI TX_DATA, RX_DATA or CRC")

    accepted = completed = False
    for direction, procedure, address, nas in n2_nas(run / "core.pcap"):
        if address == endpoint:
            accepted |= direction == "DL" and procedure == 14 and nas == nas_accept
            completed |= accepted and direction == "UL" and nas[:2] == b"\x7e\x02" and nas[6:] == b"\x01\x7e\x00\x43"
    if not completed:
        raise ValueError("Missing same-UE Registration Accept and Registration Complete on N2")
    require(r"\bRegistration complete\b", (run / "amf.log").read_text(), "Open5GS accepts Registration Complete")
    print(f"SCF_NATIVE_REGISTRATION_VERIFIED dl_backend={dl_backend} ul_backend={ul_backend} rnti={rnti} "
          f"dl={dl_frame}.{dl_slot} ul={frame}.{slot} crc=pass pdcp_integrity=pass nas_integrity=pass "
          "nas_matches_n2=1 open5gs=registration_complete")


def verify_session_request(run, dl_backend, ul_backend, extractor, phy, gnb, rnti, endpoint):
    config = require(rf"^SCF_NATIVE_CONFIGURATION_DL_PHY_RX sfn=(\d+) slot=(\d+) rnti={rnti} ",
                     phy, "Configuration Update Command PDSCH")
    dl = run / f"configuration-dl-{config[1]}-{config[2]}"
    SCF["verify_simulator"](dl, dl_backend)
    guest = (dl / "program.out").read_text()
    require(rf"^SCF_FH_IQ sfn={config[1]} slot={config[2]} direction=dl packets=[1-9]\d*$", guest, "configuration IQ")
    require(r"^SCF_CONNECTED_DL_UE_HARQ 0$", guest, "Configuration Update Command CRC")
    config_tb = require(r"^SCF_CONNECTED_DL_PHY_TB ([0-9a-f]+)$", guest, "Configuration Update Command TB")[1]
    clear = require(rf"^SCF_NATIVE_CONNECTED_DL_PHY_RX sfn=(\d+) slot=(\d+) rnti={rnti} ", phy, "authentication challenge")
    challenge = require(r"^SCF_CONNECTED_DL_PHY_TB ([0-9a-f]+)$",
                        (run / f"connected-dl-{clear[1]}-{clear[2]}" / "program.out").read_text(), "authentication TB")[1]
    response = subprocess.run([str(extractor), "--session-request"], input=f"{challenge}\n{config_tb}\n",
                              text=True, capture_output=True, check=True)
    pdcp = bytes.fromhex(response.stdout)
    frame, slot, size = map(int, require(
        rf"^SCF_NATIVE_SESSION_UL_PHY_RX sfn=(\d+) slot=(\d+) rnti={rnti} tb_bytes=(\d+)$",
        phy, "PDU Session Establishment Request PUSCH").groups())
    ul = run / f"session-ul-{frame}-{slot}"
    SCF["verify_simulator"](ul, ul_backend)
    guest = (ul / "program.out").read_text()
    require(rf"^SCF_FH_IQ sfn={frame} slot={slot} direction=ul packets=[1-9]\d*$", guest, "session request uplink IQ")
    tb = bytes.fromhex(require(r"^SCF_SESSION_UL_PHY_TB (.+)$", guest, "PDU Session Establishment Request TB")[1])
    if len(tb) != size or tb[:4] != bytes((1, len(pdcp) + 2, 0x80, 6)) or tb[4:4 + len(pdcp)] != pdcp:
        raise ValueError("Decoded PDU Session Establishment Request differs from protected SRB1 PDU")
    crc = rx = None
    downlink = False
    for direction, kind, at, control, payload in SCF["messages"](run / "fapi.bin"):
        if direction == 0 and kind == 0x84 and at == (int(config[1]), int(config[2])):
            downlink |= payload == bytes.fromhex(config_tb)
        elif direction == 1 and at == (frame, slot):
            if kind == 0x85:
                rx = (struct.unpack_from("<IHBI", control, 14), payload)
            elif kind == 0x86:
                crc = struct.unpack_from("<IHBB", control, 14)
    if not downlink or crc is None or crc[1] != rnti or crc[3] or rx != ((crc[0], rnti, crc[2], size), tb):
        raise ValueError("Session request IQ differs from FAPI TX_DATA, RX_DATA or CRC")

    requested = any(direction == "UL" and address == endpoint and nas[:2] == b"\x7e\x02" and
                    nas[6:10] == b"\x02\x7e\x00\x67" and b"\x2e\x01\x01\xc1" in nas[10:]
                    for direction, _, address, nas in n2_nas(run / "core.pcap"))
    setup_fields = (ngap_fields(raw) for direction, raw in n2_data(run / "core.pcap")
                    if direction == "DL" and raw[:2] == b"\x00\x1d")
    setup = any((fields.get(10), fields.get(85)) == endpoint for fields in setup_fields)
    if not requested or not setup:
        raise ValueError("Missing same-UE N2 PDU Session request and resource setup")
    require(r"UE \d+: received PDU Session Resource Setup Request", gnb, "native OAI receives resource setup")
    require(rf"UE ID \d+ RNTI {rnti:04x}\) Generate RRCReconfiguration", gnb, "native OAI generates RRCReconfiguration")
    print(f"SCF_NATIVE_SESSION_REQUEST_VERIFIED dl_backend={dl_backend} ul_backend={ul_backend} rnti={rnti} "
          f"dl={config[1]}.{config[2]} ul={frame}.{slot} crc=pass n2=pdu_session_resource_setup_request "
          "rrc=reconfiguration_generated")


def verify(run, uci_backend, auth_backend=None, security_backend=None, extractor=None,
           security_ul_backend=None, as_dl_backend=None, as_ul_backend=None, capability_dl_backend=None,
           capability_ul_backend=None, registration_dl_backend=None, registration_ul_backend=None,
           configuration_dl_backend=None, session_ul_backend=None):
    phy = (run / "phy.log").read_text()
    gnb = (run / "gnb.log").read_text()
    frame, slot, rnti, bits = map(int, require(
        r"^SCF_NATIVE_CONNECTED_UCI_SENT sfn=(\d+) slot=(\d+) rnti=(\d+) harq_payload=(\d+)$",
        phy, "Format 2 UCI indication").groups())
    count = int(require(rf"^SCF_NATIVE_CONNECTED_UCI_GRANT sfn={frame} slot={slot} rnti={rnti} format=2 harq=(\d+) ",
                        phy, "first native Format 2 allocation")[1])
    if count not in (1, 2) or bits != (1 << count) - 1:
        raise ValueError("The first connected PUCCH did not acknowledge all its allocated HARQ positions")
    for index in range(count):
        require(rf"{frame}\.\s*{slot} bit {index} pid \d+ ack/nack 1", gnb, "native OAI HARQ handling")
    sf, ss, cqi = map(int, require(
        rf"^SCF_NATIVE_AUTH_SR_SENT sfn=(\d+) slot=(\d+) rnti={rnti} cqi=(\d+)$", phy, "decoded SR").groups())
    require(rf"SR UE {rnti:04x} ul_cqi {cqi}", gnb, "native OAI scheduling request handling")
    for mode, at in (("f2", (frame, slot)), ("sr", (sf, ss))):
        stage = run / f"pucch-{mode}-{at[0]}-{at[1]}"
        SCF["verify_simulator"](stage, uci_backend)
        require(r"^XSAI_CONTROL_REPLAY_PASS ", (stage / "program.out").read_text(), f"{mode} RV64 replay")
    uf, us, size = map(int, require(
        rf"^SCF_NATIVE_AUTH_UL_GRANT sfn=(\d+) slot=(\d+) rnti={rnti} .* tb_bytes=(\d+)$",
        phy, "matching post-SR PUSCH grant").groups())
    print(f"SCF_NATIVE_CONNECTED_UCI_VERIFIED backend={uci_backend} rnti={rnti} ack={frame}.{slot} "
          f"ack_bits={count} sr={sf}.{ss} next_pusch={uf}.{us} tb_bytes={size}")
    if auth_backend is None:
        return
    stage = run / f"auth-{uf}-{us}"
    SCF["verify_simulator"](stage, auth_backend)
    require(rf"^SCF_NATIVE_AUTH_PHY_RX sfn={uf} slot={us} rnti={rnti} tb_bytes={size}$",
            phy, "authentication PUSCH delivery")
    guest = (stage / "program.out").read_text()
    tb = bytes.fromhex(require(r"^SCF_AUTH_PHY_TB (.+)$", guest, "decoded authentication TB")[1])
    if len(tb) != size:
        raise ValueError("Authentication TB differs from the native grant")
    crc = rx = None
    for direction, kind, at, control, data in SCF["messages"](run / "fapi.bin"):
        if direction == 1 and at == (uf, us):
            if kind == 0x85:
                rx = (struct.unpack_from("<IHBI", control, 14), data)
            elif kind == 0x86:
                crc = struct.unpack_from("<IHBB", control, 14)
    if crc is None or crc[1] != rnti or crc[3] or rx != ((crc[0], rnti, crc[2], size), tb):
        raise ValueError("Authentication FAPI data does not match the decoded TB and CRC")
    require(rf"RNTI {rnti:04x}\) Received RRC UL Information Transfer", gnb, "native OAI SRB1 NAS")
    endpoint = None
    for direction, _, address, nas in n2_nas(run / "core.pcap"):
        if direction == "UL" and nas.startswith(b"\x7e\x00\x57\x2d\x10"):
            endpoint = address
        if endpoint and direction == "DL" and address == endpoint and nas[:2] == b"\x7e\x03" \
                and nas[7:10] == b"\x7e\x00\x5d":
            print(f"SCF_NATIVE_AUTH_VERIFIED backend={auth_backend} rnti={rnti} at={uf}.{us} crc=pass "
                  "n2=authentication_response open5gs=security_mode_command")
            if security_backend:
                verify_security(run, security_backend, extractor, phy, rnti, nas)
            if security_ul_backend:
                verify_security_uplink(run, security_ul_backend, phy, rnti, endpoint)
            if as_dl_backend:
                verify_access_security(run, as_dl_backend, as_ul_backend, extractor, phy, gnb, rnti)
            if capability_dl_backend:
                verify_capability(run, capability_dl_backend, capability_ul_backend, extractor, phy, gnb, rnti, endpoint)
            if registration_dl_backend:
                verify_registration(run, registration_dl_backend, registration_ul_backend, extractor, phy, rnti, endpoint)
            if configuration_dl_backend:
                verify_session_request(run, configuration_dl_backend, session_ul_backend, extractor, phy, gnb, rnti, endpoint)
            return
    raise ValueError("No same-UE Open5GS Security Mode Command after Authentication Response")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("--uci-backend", choices=("qemu", "gem5"), required=True)
    parser.add_argument("--auth-backend", choices=("qemu", "gem5"))
    parser.add_argument("--security-backend", choices=("qemu", "gem5"))
    parser.add_argument("--security-ul-backend", choices=("qemu", "gem5"))
    parser.add_argument("--as-security-dl-backend", choices=("qemu", "gem5"))
    parser.add_argument("--as-security-ul-backend", choices=("qemu", "gem5"))
    parser.add_argument("--capability-dl-backend", choices=("qemu", "gem5"))
    parser.add_argument("--capability-ul-backend", choices=("qemu", "gem5"))
    parser.add_argument("--registration-dl-backend", choices=("qemu", "gem5"))
    parser.add_argument("--registration-ul-backend", choices=("qemu", "gem5"))
    parser.add_argument("--configuration-dl-backend", choices=("qemu", "gem5"))
    parser.add_argument("--session-ul-backend", choices=("qemu", "gem5"))
    parser.add_argument("--nas-extractor", type=Path)
    args = parser.parse_args()
    if args.security_backend and not (args.auth_backend and args.nas_extractor):
        parser.error("Security verification requires the authentication backend and NAS extractor")
    if args.security_ul_backend and not args.security_backend:
        parser.error("Security uplink verification requires the security downlink backend")
    if args.as_security_dl_backend and not args.security_ul_backend:
        parser.error("AS security verification requires NAS security uplink verification")
    if args.as_security_ul_backend and not args.as_security_dl_backend:
        parser.error("AS security uplink verification requires the matching downlink")
    if (args.capability_dl_backend or args.capability_ul_backend) and not (
            args.capability_dl_backend and args.capability_ul_backend and args.as_security_ul_backend):
        parser.error("Capability verification requires both directions after AS security uplink verification")
    if (args.registration_dl_backend or args.registration_ul_backend) and not (
            args.registration_dl_backend and args.registration_ul_backend and args.capability_ul_backend):
        parser.error("Registration verification requires both directions after capability exchange verification")
    if (args.configuration_dl_backend or args.session_ul_backend) and not (
            args.configuration_dl_backend and args.session_ul_backend and args.registration_ul_backend):
        parser.error("PDU session request verification requires configuration downlink after registration")
    verify(args.run, args.uci_backend, args.auth_backend, args.security_backend, args.nas_extractor,
           args.security_ul_backend, args.as_security_dl_backend, args.as_security_ul_backend,
           args.capability_dl_backend, args.capability_ul_backend, args.registration_dl_backend,
           args.registration_ul_backend, args.configuration_dl_backend, args.session_ul_backend)
