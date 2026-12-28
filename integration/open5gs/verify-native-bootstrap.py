#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check the native OAI SSB, SIB1 and Msg2 against the RV64 IQ reports."""
import argparse
import re
import runpy
import struct
from pathlib import Path

HERE = Path(__file__).parent
SCF = runpy.run_path(str(HERE / "verify-native-msg3.py"))
DATA = runpy.run_path(str(HERE / "verify-native-data.py"))


def verify(run, backend):
    phy = (run / "phy.log").read_text()
    ssb = re.search(r"^SCF_NATIVE_SSB_PHY_RX sfn=(\d+) slot=(\d+) pci=(\d+)$", phy, re.M)
    if not ssb:
        raise ValueError("Native SSB was not acquired from IQ")
    sfn, slot, pci = map(int, ssb.groups())
    ssb_dir = run / f"ssb-{sfn}-{slot}"
    SCF["verify_simulator"](ssb_dir, backend)
    guest = (ssb_dir / "program.out").read_text()
    mib = re.search(rf"^SCF_NATIVE_SSB_RESULT {pci} (\d+)$", guest, re.M)
    if not mib or not re.search(rf"^SCF_FH_IQ sfn={sfn} slot={slot} direction=dl packets=[1-9]\d*$", guest, re.M):
        raise ValueError("Missing the decoded FAPI MIB and its IQ packets")
    matched_mib = False
    msgs = list(SCF["messages"](run / "fapi.bin"))
    for direction, kind, at, control, _ in msgs:
        if direction == 0 and kind == 0x80 and at == (sfn, slot):
            for pdu_type, pdu in SCF["pdus"](control, 14, control[12]):
                if pdu_type == 3 and struct.unpack_from("<H", pdu)[0] == pci and pdu[7] == 1:
                    matched_mib |= int.from_bytes(pdu[8:11], "little") == int(mib[1])
    if not matched_mib:
        raise ValueError("Decoded MIB differs from the captured SCF FAPI SSB PDU")

    stages = []
    for kind in ("sib1", "rar"):
        match = re.search(rf"^SCF_NATIVE_{kind.upper()}_PHY_RX sfn=(\d+) slot=(\d+) rnti=(\d+) tb_bytes=(\d+)$", phy, re.M)
        if not match:
            raise ValueError(f"Missing native {kind} IQ report")
        frame, dl_slot, rnti, size = map(int, match.groups())
        stage = run / f"bootstrap-{kind}" / f"connected-dl-{frame}-{dl_slot}"
        SCF["verify_simulator"](stage, backend)
        guest = (stage / "program.out").read_text()
        raw = re.search(r"^SCF_CONNECTED_DL_PHY_TB ([a-f0-9]+)$", guest, re.M)
        if not raw or not re.search(r"^SCF_CONNECTED_DL_UE_HARQ 0$", guest, re.M) or not re.search(
                rf"^SCF_FH_IQ sfn={frame} slot={dl_slot} direction=dl packets=[1-9]\d*$", guest, re.M):
            raise ValueError(f"Missing valid {kind} TB and IQ")
        tb = bytes.fromhex(raw[1])
        grant = False
        wire = False
        for direction, tag, at, control, payload in msgs:
            if direction != 0 or at != (frame, dl_slot):
                continue
            if tag == 0x80:
                grant |= any(pdu_type == 1 and struct.unpack_from("<H", pdu, 2)[0] == rnti
                             and struct.unpack_from("<I", pdu, 19)[0] == size
                             for pdu_type, pdu in SCF["pdus"](control, 14, control[12]))
            elif tag == 0x84:
                wire |= tb in DATA["tx_data_payloads"](control, payload)
        if len(tb) != size or not grant or not wire:
            raise ValueError(f"Decoded {kind} TB differs from the actual FAPI grant or TX_DATA")
        stages.append(f"{kind}={frame}.{dl_slot}")
    first = sfn * 20 + slot
    tick = [at[0] * 20 + at[1] for direction, tag, at, _, _ in msgs if direction == 1 and tag == 0x82]
    active = [value for value in tick if value >= first]
    if not active or active != list(range(first, active[-1] + 1)):
        raise ValueError("Gap in native slot progression after SSB")
    print(f"SCF_NATIVE_BOOTSTRAP_VERIFIED backend={backend} pci={pci} ssb={sfn}.{slot} "
          + " ".join(stages) + f" iq=pass pdu_bytes=match consecutive_slots={len(active)}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("--backend", choices=("qemu", "gem5"), required=True)
    args = parser.parse_args()
    verify(args.run, args.backend)
