#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check that IPv4 ICMP and UDP crossed both Open5GS N3 and N6."""
import argparse
import ipaddress
import struct
from pathlib import Path

DN = "198.51.100.7"


def fail_unless(condition, message):
    if not condition:
        raise ValueError(message)


def packets(path):
    with path.open("rb") as capture:
        magic, major, minor, _, _, _, link = struct.unpack("<IHHIIII", capture.read(24))
        fail_unless((magic, major, minor, link) == (0xa1b2c3d4, 2, 4, 276), "Unexpected PCAP format")
        while header := capture.read(16):
            _, _, size, wire = struct.unpack("<IIII", header)
            data = capture.read(size)
            fail_unless(len(data) == size == wire and size >= 20, "Truncated capture")
            if struct.unpack_from("!H", data)[0] == 0x0800:
                yield struct.unpack_from("!I", data, 4)[0], data[20:]


def ipv4(packet):
    size = (packet[0] & 15) * 4
    end = struct.unpack_from("!H", packet, 2)[0]
    source = str(ipaddress.IPv4Address(packet[12:16]))
    dest = str(ipaddress.IPv4Address(packet[16:20]))
    return source, dest, packet[9], packet[size:end]


def gtpu(packet):
    flags, kind, length, teid = struct.unpack_from("!BBHI", packet)
    if kind != 255:
        return None
    fail_unless(length + 8 == len(packet), "GTP-U length mismatch")
    offset = 8
    if flags & 7:
        current = packet[11] if flags & 4 else 0
        offset = 12
        while current:
            size = packet[offset] * 4
            fail_unless(size >= 4 and offset + size <= len(packet), "Invalid GTP-U extension")
            current = packet[offset + size - 1]
            offset += size
    return teid, packet[offset:]


def data_flow(packet, ue, native_ping=False):
    source, dest, proto, payload = ipv4(packet)
    if (source, dest) == (ue, DN):
        direction = "UL"
    elif (source, dest) == (DN, ue):
        direction = "DL"
    else:
        return None
    if proto == 1 and len(payload) >= 8:
        kind, code, _, ident, seq = struct.unpack_from("!BBHHH", payload)
        if code == 0 and (native_ping or (ident == 0x2701 and seq == 1 and payload[8:] == b"XSAIUP")):
            fail_unless(kind == (8 if direction == "UL" else 0), "Invalid ICMP echo type")
            return direction, "ICMP"
    if proto == 17 and len(payload) == 14:
        src, dst = struct.unpack_from("!HH", payload)
        expected = (51001, 51002, b"XSAIUP") if direction == "UL" else (51002, 51001, b"NET-OK")
        if (src, dst, payload[8:]) == expected:
            return direction, "UDP"
    return None


def verify(path, ue, teids, native_ping=False):
    n2 = set()
    n4 = set()
    n3 = set()
    n6 = {}
    for interface, packet in packets(path):
        source, dest, proto, payload = ipv4(packet)
        direct = data_flow(packet, ue, native_ping)
        if direct:
            n6.setdefault(interface, set()).add(direct)
        if proto == 132:
            sport, dport = struct.unpack_from("!HH", payload)
            offset = 12
            while offset + 4 <= len(payload):
                kind, _, size = struct.unpack_from("!BBH", payload, offset)
                fail_unless(size >= 4 and offset + size <= len(payload), "Invalid SCTP chunk")
                if kind == 0 and size >= 16 and struct.unpack_from("!I", payload, offset + 12)[0] == 60:
                    n2.add("UL" if dport == 38412 else "DL" if sport == 38412 else "")
                offset += (size + 3) & ~3
        if proto != 17:
            continue
        sport, dport, length = struct.unpack_from("!HHH", payload)
        if (source, dest) in (("127.0.0.4", "127.0.0.7"), ("127.0.0.7", "127.0.0.4")) and 8805 in (sport, dport):
            n4.add(payload[9])
        if sport != 2152 or dport != 2152:
            continue
        parsed = gtpu(payload[8:length])
        if parsed is None:
            continue
        teid, inner = parsed
        flow = data_flow(inner, ue, native_ping)
        if flow:
            direction = flow[0]
            expected = ("127.0.0.2", "127.0.0.7") if direction == "UL" else ("127.0.0.7", "127.0.0.2")
            fail_unless((source, dest) == expected and teid == teids[direction], "Unexpected N3 endpoint or TEID")
            n3.add(flow)
    required = {(direction, protocol) for direction in ("DL", "UL") for protocol in ("ICMP", "UDP")}
    fail_unless({"UL", "DL"} <= n2, "NGAP SCTP data absent in one direction")
    fail_unless({50, 51, 52, 53} <= n4, "PFCP establishment or modification missing")
    fail_unless(n3 == required and sum(observed == required for observed in n6.values()) >= 2,
                "Expected complete N3, TUN and data-network interface captures")
    print(f"OPEN5GS_CAPTURE_PASS ue={ue} dn={DN} ngap=bidirectional pfcp=establish+modify "
          "n3_icmp=bidirectional n6_icmp=bidirectional n3_udp=bidirectional n6_udp=bidirectional")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pcap", type=Path)
    parser.add_argument("--ue", required=True)
    parser.add_argument("--ul-teid", type=int, required=True)
    parser.add_argument("--dl-teid", type=int, required=True)
    parser.add_argument("--native-ping", action="store_true", help="Accept regular system ping payloads")
    args = parser.parse_args()
    verify(args.pcap, args.ue, {"UL": args.ul_teid, "DL": args.dl_teid}, args.native_ping)
