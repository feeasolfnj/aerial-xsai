#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build the isolated UE's ICMP and UDP DRB test transport blocks."""
import argparse
import ipaddress
import re
import runpy
import struct
from pathlib import Path

CAPTURE = runpy.run_path(str(Path(__file__).with_name("verify-capture.py")))
PEER = ipaddress.IPv4Address(CAPTURE["DN"])


def checksum(data):
    if len(data) % 2:
        data += b"\0"
    total = sum(word[0] for word in struct.iter_unpack("!H", data))
    while total >> 16:
        total = (total & 65535) + (total >> 16)
    return (~total) & 65535


def session_address(run):
    matches = re.findall(r"UE SUPI\[imsi-999700000203190\] DNN\[internet\] IPv4\[([^\]]+)\]", (run / "smf.log").read_text())
    if not matches or len(set(matches)) != 1:
        raise ValueError("Missing unique Open5GS IPv4 allocation for the isolated UE")
    return ipaddress.IPv4Address(matches[0])


def packet(ue, index):
    source, destination = ue.packed, PEER.packed
    if index == 0:
        protocol = 1
        header = struct.pack("!BBHHH", 8, 0, 0, 0x2701, 1)
        payload = header + b"XSAIUP"
        payload = payload[:2] + struct.pack("!H", checksum(payload)) + payload[4:]
    else:
        protocol = 17
        payload = struct.pack("!HHHH", 51001, 51002, 14, 0) + b"XSAIUP"
        pseudo = source + destination + struct.pack("!BBH", 0, protocol, len(payload))
        payload = payload[:6] + struct.pack("!H", checksum(pseudo + payload) or 65535) + payload[8:]
    header = struct.pack("!BBHHHBBH4s4s", 0x45, 0, 20 + len(payload), index + 1, 0,
                         64, protocol, 0, source, destination)
    return header[:10] + struct.pack("!H", checksum(header)) + header[12:] + payload


def transport_block(ue, index, size):
    # DRB 1 uses LCID 4 and 18-bit sequence numbers for both RLC AM and PDCP.
    sdu = bytes((0x80, 0, index, 0x80, 0, index)) + packet(ue, index)
    if size < len(sdu) + 2:
        raise ValueError("The real PUSCH grant is too small for the test SDU")
    tb = bytes((4, len(sdu))) + sdu
    return tb if len(tb) == size else (tb + b"\x3f").ljust(size, b"\0")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("index", type=int, choices=(0, 1))
    parser.add_argument("size", type=int)
    args = parser.parse_args()
    print(transport_block(session_address(args.run), args.index, args.size).hex())
