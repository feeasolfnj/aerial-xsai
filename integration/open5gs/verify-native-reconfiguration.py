#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Verify the live segmented SRB1 reconfiguration and PDU session setup."""
import argparse
import re
import runpy
import struct
import subprocess
from pathlib import Path

HERE = Path(__file__).parent
AUTH = runpy.run_path(str(HERE / "verify-native-auth.py"))
SCF = AUTH["SCF"]
REASSEMBLE = runpy.run_path(str(HERE / "native-reconfiguration.py"))["reassemble"]
REQUIRE = AUTH["require"]


def verify(run, dl_backend, ul_backend, helper):
    phy = (run / "phy.log").read_text()
    gnb = (run / "gnb.log").read_text()
    frame, slot, rnti, size = map(int, REQUIRE(
        r"^SCF_NATIVE_RECONFIGURATION_UL_PHY_RX sfn=(\d+) slot=(\d+) rnti=(\d+) tb_bytes=(\d+)$",
        phy, "RRCReconfigurationComplete uplink").groups())
    stage = run / f"reconfiguration-ul-{frame}-{slot}"
    SCF["verify_simulator"](stage, ul_backend)
    guest = (stage / "program.out").read_text()
    REQUIRE(rf"^SCF_FH_IQ sfn={frame} slot={slot} direction=ul packets=[1-9]\d*$", guest, "reconfiguration uplink IQ")
    tb = bytes.fromhex(REQUIRE(r"^SCF_RECONFIGURATION_UL_PHY_TB (.+)$", guest, "RRCReconfigurationComplete TB")[1])
    pdcp = REASSEMBLE(run)
    clear = REQUIRE(rf"^SCF_NATIVE_CONNECTED_DL_PHY_RX sfn=(\d+) slot=(\d+) rnti={rnti} ", phy, "authentication challenge")
    challenge = REQUIRE(r"^SCF_CONNECTED_DL_PHY_TB ([0-9a-f]+)$",
                        (run / f"connected-dl-{clear[1]}-{clear[2]}" / "program.out").read_text(), "authentication TB")[1]
    result = subprocess.run([str(helper), "--reconfiguration-response"], input=f"{challenge}\n{pdcp.hex()}\n",
                            text=True, capture_output=True, check=True)
    response = bytes.fromhex(result.stdout)
    if len(tb) != size or tb[:4] != bytes((1, len(response) + 2, 0x80, 7)) or tb[4:4 + len(response)] != response:
        raise ValueError("ReconfigurationComplete differs from the independently rebuilt protected response")

    downlink = {}
    for report in sorted(run.glob("reconfiguration-dl-*/program.out")):
        dl_frame, dl_slot = map(int, report.parent.name.split("-")[-2:])
        SCF["verify_simulator"](report.parent, dl_backend)
        text = report.read_text()
        REQUIRE(rf"^SCF_FH_IQ sfn={dl_frame} slot={dl_slot} direction=dl packets=[1-9]\d*$", text, "reconfiguration downlink IQ")
        downlink[dl_frame, dl_slot] = bytes.fromhex(REQUIRE(r"^SCF_CONNECTED_DL_PHY_TB ([0-9a-f]+)$", text, "PDSCH fragment")[1])
    matched = set()
    rx = crc = None
    for direction, kind, at, control, payload in SCF["messages"](run / "fapi.bin"):
        if direction == 0 and kind == 0x84 and at in downlink and payload == downlink[at]:
            matched.add(at)
        elif direction == 1 and at == (frame, slot):
            if kind == 0x85:
                rx = (struct.unpack_from("<IHBI", control, 14), payload)
            elif kind == 0x86:
                crc = struct.unpack_from("<IHBB", control, 14)
    if matched != set(downlink) or crc is None or crc[1] != rnti or crc[3] or rx != ((crc[0], rnti, crc[2], size), tb):
        raise ValueError("Reconfiguration PHY reports differ from FAPI TX_DATA, RX_DATA or CRC")
    REQUIRE(rf"UE ID \d+ RNTI {rnti:04x}\) Received RRCReconfigurationComplete", gnb, "same-RNTI native RRC response")
    REQUIRE(r"PDU Session Setup Response: ID=1, outgoing TEID=0x[0-9a-f]+", gnb, "native OAI N3 session setup")

    setup = None
    completed = False
    for direction, raw in AUTH["n2_data"](run / "core.pcap"):
        if (direction, raw[:2]) in (("DL", b"\x00\x1d"), ("UL", b"\x20\x1d")):
            fields = AUTH["ngap_fields"](raw)
            endpoint = (fields.get(10), fields.get(85))
            if direction == "DL" and all(endpoint):
                setup = endpoint
            elif setup == endpoint and 75 in fields:
                completed = True
    if not completed:
        raise ValueError("Open5GS did not receive the same-UE successful PDU Session Resource Setup Response")
    print(f"SCF_NATIVE_RECONFIGURATION_VERIFIED dl_backend={dl_backend} ul_backend={ul_backend} rnti={rnti} "
          f"downlink_pdsch={len(downlink)} pdcp_bytes={len(pdcp)} ul={frame}.{slot} crc=pass "
          "n2=pdu_session_resource_setup_response")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("--dl-backend", required=True, choices=("qemu", "gem5"))
    parser.add_argument("--ul-backend", required=True, choices=("qemu", "gem5"))
    parser.add_argument("--helper", required=True, type=Path)
    args = parser.parse_args()
    verify(args.run, args.dl_backend, args.ul_backend, args.helper)
