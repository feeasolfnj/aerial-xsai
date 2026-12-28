#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Reassemble the lab's segmented SRB1 SDU from verified PDSCH outputs."""
import argparse
import re
from pathlib import Path


def reassemble(run):
    fragments = {}
    start = finish = False
    for report in run.glob("reconfiguration-dl-*/program.out"):
        output = report.read_text()
        payload = re.search(r"^SCF_CONNECTED_DL_PHY_TB ([0-9a-f]+)$", output, re.M)
        if not payload or not re.search(r"^SCF_CONNECTED_DL_UE_HARQ 0$", output, re.M):
            raise ValueError(f"Missing validated PDSCH payload in {report.parent.name}")
        tb = bytes.fromhex(payload[1])
        if len(tb) < 5 or tb[0] & 0xbf != 1:
            raise ValueError("Expected an SRB1 MAC subPDU")
        header = 3 if tb[0] & 0x40 else 2
        length = int.from_bytes(tb[1:header], "big")
        if header + length > len(tb):
            raise ValueError("Truncated RLC AMD PDU")
        pdu = tb[header:header + length]
        if len(pdu) < 3 or pdu[0] & 0x8f != 0x80 or pdu[1] != 6:
            raise ValueError("Unexpected RLC AMD sequence number")
        segment = (pdu[0] >> 4) & 3
        start |= segment in (0, 1)
        finish |= segment in (0, 2)
        if segment >= 2:
            if len(pdu) < 5:
                raise ValueError("RLC segment is missing its offset or data")
            offset = int.from_bytes(pdu[2:4], "big")
            data = pdu[4:]
        else:
            offset, data = 0, pdu[2:]
        previous = fragments.setdefault(offset, (segment, data))
        if previous != (segment, data):
            raise ValueError("Conflicting duplicated RLC segment")

    if not start or not finish:
        raise ValueError("RRC reconfiguration has not finished arriving")
    pdcp = bytearray()
    ordered = sorted(fragments.items())
    for index, (offset, (segment, data)) in enumerate(ordered):
        expected = 0 if len(ordered) == 1 else 1 if index == 0 else 2 if index == len(ordered) - 1 else 3
        if offset != len(pdcp) or segment != expected:
            raise ValueError("RLC segment order, offset or continuity mismatch")
        pdcp.extend(data)
    if pdcp[:2] != b"\x00\x06":
        raise ValueError("The reassembled PDCP PDU is not SRB1 SN 6")
    return bytes(pdcp)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    print(reassemble(parser.parse_args().run).hex())
