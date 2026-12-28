#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Verify the offline UPF exchange and export the accepted inner IP packets."""
import argparse
import ipaddress
import struct
from pathlib import Path


def require(condition, message):
    if not condition:
        raise ValueError(message)


def checksum(data):
    if len(data) % 2:
        data += bytes(1)
    total = sum(word for word, in struct.iter_unpack('!H', data))
    while total >> 16:
        total = (total & 0xffff) + (total >> 16)
    return ~total & 0xffff


def decode_gtpu(packet, downlink):
    require(len(packet) == 50, 'Unexpected GTP-U packet length')
    flags, message_type, length, teid = struct.unpack_from('!BBHI', packet)
    require((flags, message_type, length) == (0x34, 0xff, 42), 'Invalid G-PDU header')
    require(teid == (0x10010002 if downlink else 0x10010001), 'Invalid TEID')
    direction = 0 if downlink else 0x10
    require(packet[8:16] == bytes((0, 0, 0, 0x85, 1, direction, 9, 0)), 'Invalid QFI container')
    ip = packet[16:]
    require(ip[0] == 0x45 and ip[9] == 17, 'Expected IPv4 without options and UDP')
    require(struct.unpack_from('!H', ip, 2)[0] == len(ip) and checksum(ip[:20]) == 0, 'Invalid IPv4 length/checksum')
    src = str(ipaddress.IPv4Address(ip[12:16]))
    dst = str(ipaddress.IPv4Address(ip[16:20]))
    expected = ('198.51.100.7', '10.45.0.2') if downlink else ('10.45.0.2', '198.51.100.7')
    require((src, dst) == expected, 'Incorrect source or destination IPv4 address')
    udp = ip[20:]
    src_port, dst_port, udp_length, udp_checksum = struct.unpack_from('!HHHH', udp)
    require((src_port, dst_port) == ((51002, 51001) if downlink else (51001, 51002)), 'Invalid UDP ports')
    pseudo = ip[12:20] + struct.pack('!BBH', 0, 17, len(udp))
    require(udp_length == len(udp) and udp_checksum and checksum(pseudo + udp) == 0, 'Invalid UDP length/checksum')
    return ip, (src, dst, src_port, dst_port, udp[8:], teid)


def verify(mailbox):
    packets = []
    attempts = []
    for path in sorted(mailbox.glob('du-*.bin'), key=lambda entry: int(entry.stem[3:])):
        du = path.read_bytes()
        kind, frame, slot = struct.unpack_from('<III', du)
        if kind not in (13, 14):
            continue
        response = (mailbox / ('ue-' + path.name[3:])).read_bytes()
        accepted, = struct.unpack_from('<I', response)
        if kind == 13:
            require(accepted == 1 and not packets and len(du) == 12, 'Unexpected N3 downlink exchange')
            ip, fields = decode_gtpu(response[4:], True)
            packets.append(('DL', frame, slot, ip, fields))
        else:
            require(len(response) == 4, 'Invalid N3 uplink acknowledgement')
            attempts.append((accepted, du[12:]))
            if accepted:
                ip, fields = decode_gtpu(du[12:], False)
                packets.append(('UL', frame, slot, ip, fields))
    require([packet[0] for packet in packets] == ['DL', 'UL'], 'Expected one accepted packet in each direction')
    require([r for r, _ in attempts] == [0, 0, 1], 'Expected two negative uplink cases and one success')
    _, uplink = attempts[-1]
    for (_, packet), offset in zip(attempts[:2], (7, -1)):
        corrupted = bytearray(uplink)
        corrupted[offset] ^= 1
        require(packet == corrupted, 'Negative case differs outside its test field')
    require(packets[0][4][4] == b'XSAIIP' and packets[1][4][4] == b'PIIASX', 'UDP application bytes mismatch')
    return packets


def export_pcap(path, packets):
    with path.open('xb') as handle:
        handle.write(struct.pack('<IHHIIII', 0xa1b2c3d4, 2, 4, 0, 0, 65535, 101))
        for _, frame, slot, ip, _ in packets:
            # 30 kHz numerology. Timestamps are relative to SFN 0.
            sec, usec = divmod((frame * 20 + slot) * 500, 1_000_000)
            handle.write(struct.pack('<IIII', sec, usec, len(ip), len(ip)) + ip)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mailbox', type=Path)
    parser.add_argument('--pcap', type=Path)
    args = parser.parse_args()
    packets = verify(args.mailbox)
    print('direction\tsfn.slot\tsource\tdestination\tgtpu_teid\tqfi\tip_bytes\tudp_payload_hex')
    for direction, frame, slot, ip, (src, dst, sport, dport, body, teid) in packets:
        print(f'{direction}\t{frame}.{slot}\t{src}:{sport}\t{dst}:{dport}\t0x{teid:08x}\t9\t{len(ip)}\t{body.hex()}')
    if args.pcap:
        export_pcap(args.pcap, packets)
    print('IP_WIRE_PASS ipv4_checksum=2 udp_checksum=2 gtpu=2 qfi=9 rejected_uplink=2')


if __name__ == '__main__':
    main()
