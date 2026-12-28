#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise the uncompressed O-RAN 7.2 U-plane subset on a local datagram channel."""
from pathlib import Path
import socket
import struct
import sys

import numpy as np

ECPRI = struct.Struct('!BBHHBB')
RADIO = struct.Struct('!BBHI')
MAX_PRB = 24


def encode(iq, frame, slot, antenna, symbol, prb, section, sequence, downlink):
    count = len(iq) // 12
    if not 0 < count <= MAX_PRB or 12 * count != len(iq) or symbol >= 14:
        raise ValueError('Invalid U-plane section geometry')
    payload = np.clip(np.rint(np.column_stack((iq.real, iq.imag)) * 32768), -32768, 32767)
    data = payload.astype('>i2').tobytes()
    # eCPRI IQ Type 0, eAxC is the PC_ID. The configured RU uses one
    # uncompressed section per packet and no eCPRI fragmentation.
    ecpri = ECPRI.pack(0x10, 0, 4 + RADIO.size + len(data), antenna, sequence, 0x80)
    timing = (slot // 2 << 12) | (slot % 2 << 6) | symbol
    radio = RADIO.pack((0x80 if downlink else 0) | 0x10, frame & 255, timing,
                       (section << 20) | (prb << 8) | count)
    return ecpri + radio + data


def decode(packet, expected):
    if len(packet) < ECPRI.size + RADIO.size:
        raise ValueError('Truncated U-plane header')
    version, kind, length, antenna, sequence, subseq = ECPRI.unpack_from(packet)
    direction, frame, timing, allocation = RADIO.unpack_from(packet, ECPRI.size)
    slot = 2 * (timing >> 12) + ((timing >> 6) & 63)
    symbol = timing & 63
    start = (allocation >> 8) & 1023
    count = allocation & 255
    section = allocation >> 20
    data = packet[ECPRI.size + RADIO.size:]
    if ((version, kind, subseq) != (0x10, 0, 0x80)
            or length != len(packet) - 4 or direction not in (0x10, 0x90)
            or ((timing >> 6) & 63) > 1 or slot >= 20 or symbol >= 14
            or allocation & 0xc0000 or not 0 < count <= MAX_PRB or len(data) != 48 * count
            or expected != (frame, slot, antenna, symbol, start, section, sequence, direction == 0x90)):
        raise ValueError('U-plane header does not match the assigned section')
    iq = np.frombuffer(data, dtype='>i2').astype(np.float32).reshape(-1, 2) / 32768
    return iq[:, 0] + 1j * iq[:, 1]


def main():
    mailbox = Path(sys.argv[1])
    counts = [0, 0]
    re_total = 0
    max_error = 0.0
    negative_checks = False
    tx, rx = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
    with tx, rx:
        for index in range(len(list(mailbox.glob('du-*.bin')))):
            raw = (mailbox / f'du-{index}.bin').read_bytes()
            kind, frame, slot = struct.unpack_from('<III', raw)
            if kind == 1:
                grid = np.frombuffer(raw[12:], dtype='<c8').reshape(1, 14, 1272)
                dl = True
            elif kind == 2:
                answer = (mailbox / f'ue-{index}.bin').read_bytes()
                if not struct.unpack_from('<II', answer)[1]:
                    continue
                halves = np.frombuffer(answer[8:], dtype='<f2').astype(np.float32).reshape(2, 14, 48, 2)
                grid = halves[..., 0] + 1j * halves[..., 1]
                dl = False
            else:
                continue

            restored = np.zeros_like(grid)
            for antenna in range(grid.shape[0]):
                sequence = 0
                for symbol in range(14):
                    for section, k in enumerate(range(0, grid.shape[-1], 12 * MAX_PRB)):
                        data = grid[antenna, symbol, k:k + 12 * MAX_PRB]
                        expected = (frame & 255, slot, antenna, symbol, k // 12, section, sequence, dl)
                        packet = encode(data, frame, slot, antenna, symbol, k // 12, section, sequence, dl)
                        if not negative_checks:
                            bad = bytearray(packet)
                            bad[2] ^= 1
                            for unusable in (bytes(bad), packet[:-4]):
                                try:
                                    decode(unusable, expected)
                                except ValueError:
                                    pass
                                else:
                                    raise AssertionError('Invalid U-plane packet accepted')
                            negative_checks = True
                        tx.send(packet)
                        restored[antenna, symbol, k:k + len(data)] = decode(rx.recv(2048), expected)
                        counts[dl] += 1
                        sequence = (sequence + 1) & 255
            ref = np.clip(grid.real, -1, 32767 / 32768) + 1j * np.clip(grid.imag, -1, 32767 / 32768)
            max_error = max(max_error, float(np.max(np.abs(ref - restored))))
            re_total += grid.size
    assert all(counts) and negative_checks and max_error <= np.sqrt(2) / 65536 + 1e-7
    print(f'XSAI_ECPRI_UPLANE_REPLAY_PASS dl_packets={counts[1]} ul_packets={counts[0]} '
          f'iq_re={re_total} max_quantization_error={max_error:.9f} negative_checks=2')


if __name__ == '__main__':
    main()
