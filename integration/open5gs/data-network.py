#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
import socket

with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as endpoint:
    endpoint.bind(("198.51.100.7", 51002))
    print("DATA_NETWORK_READY", flush=True)
    payload, addr = endpoint.recvfrom(1500)
    if payload != b"XSAIUP" or addr[1] != 51001:
        raise SystemExit("Unexpected data-network UDP payload")
    endpoint.sendto(b"NET-OK", addr)
    print(f"DATA_NETWORK_UDP_PASS ue={addr[0]} uplink={payload.hex()} downlink=4e45542d4f4b", flush=True)
