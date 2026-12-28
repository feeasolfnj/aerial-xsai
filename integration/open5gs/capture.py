#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Write test traffic as Linux cooked v2 PCAP inside the user network namespace."""
import ctypes
import shutil
import signal
import socket
import struct
import subprocess
import sys
import time


def attach_ipv4_filter(capture):
    # SOCK_DGRAM hands the filter the IP header, matching libpcap's RAW format.
    tcpdump = shutil.which("tcpdump")
    if not tcpdump:
        return
    result = subprocess.run([tcpdump, "-ddd", "-y", "RAW",
                             "ip and (icmp or sctp port 38412 or "
                             "(udp and (port 2152 or port 8805 or port 51002)))"],
                            capture_output=True, text=True, check=True)
    count, *rows = result.stdout.splitlines()

    class Instruction(ctypes.Structure):
        _fields_ = [("code", ctypes.c_uint16), ("jt", ctypes.c_uint8),
                    ("jf", ctypes.c_uint8), ("k", ctypes.c_uint32)]

    class Filter(ctypes.Structure):
        _fields_ = [("length", ctypes.c_ushort), ("code", ctypes.POINTER(Instruction))]

    program = (Instruction * int(count))(*(Instruction(*map(int, row.split())) for row in rows))
    capture.setsockopt(socket.SOL_SOCKET, 26, bytes(Filter(len(program), program)))  # Linux SO_ATTACH_FILTER
    print("CAPTURE_KERNEL_FILTER_READY", flush=True)


def selected(packet):
    if len(packet) < 20 or packet[0] >> 4 != 4:
        return False
    proto = packet[9]
    start = (packet[0] & 15) * 4
    if proto == 1:
        return True
    if proto not in (17, 132) or len(packet) < start + 4:
        return False
    ports = struct.unpack_from('!HH', packet, start)
    return 38412 in ports if proto == 132 else bool({2152, 8805, 51002}.intersection(ports))


def end_capture(signum, frame):
    raise KeyboardInterrupt


signal.signal(signal.SIGINT, end_capture)
signal.signal(signal.SIGTERM, end_capture)
with socket.socket(socket.AF_PACKET, socket.SOCK_DGRAM, socket.htons(3)) as capture:
    capture.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 * 1024 * 1024)
    try:
        attach_ipv4_filter(capture)
    except (OSError, subprocess.SubprocessError, ValueError) as error:
        print(f"CAPTURE_SOFTWARE_FILTER {error}", flush=True)
    interfaces = dict((name, index) for index, name in socket.if_nameindex())
    with open(sys.argv[1], 'xb') as out:
        out.write(struct.pack('<IHHIIII', 0xa1b2c3d4, 2, 4, 0, 0, 65535, 276))
        out.flush()
        print('CAPTURE_READY', flush=True)
        try:
            while True:
                packet, (name, protocol, direction, kind, mac) = capture.recvfrom(65535)
                if name == 'lo' and direction == socket.PACKET_OUTGOING or not selected(packet):
                    continue
                header = struct.pack('!HHIHBB8s', protocol, 0, interfaces[name], kind, direction, len(mac), mac)
                sec, usec = divmod(time.time_ns() // 1000, 1_000_000)
                size = len(header) + len(packet)
                out.write(struct.pack('<IIII', sec, usec, size, size) + header + packet)
                out.flush()
        except KeyboardInterrupt:
            pass
