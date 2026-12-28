#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Generate wide-format PUCCH IQ from known UCI payloads and independent encoders."""
import argparse
import os
from pathlib import Path
import struct
import sys

import numpy as np


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('control_work', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    os.environ['AERIAL_XSAI_CONTROL_ROOT'] = str(args.control_work)
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'control'))
    from backend import ASSETS, half
    from control_reference import gold_reference
    from polar import encode_reference, segment_config
    from uci import f2_params, f3_config, short_reference_encode

    rng = np.random.default_rng(2026121302)
    channel = np.array([.84 + .12j, .72 - .21j])
    rot = np.fromfile(ASSETS / 'pucch0_phase.bin', '<c8').reshape(12, 12)
    # format, RBs, symbols, start, PRB, second PRB, add DMRS, modulation, HARQ, SR, CSI1, expected status
    cases = [
        [(2, 1, 1, 13, 3, 0, 0, 2, 1, 0, 0, 4)],
        [(2, 2, 2, 12, 3, 14, 0, 2, 7, 1, 3, 4)],
        [(2, 4, 2, 12, 3, 14, 0, 2, 7, 1, 4, 1)],
        [(2, 5, 2, 12, 3, 14, 0, 2, 7, 1, 24, 1)],
        [(2, 7, 1, 13, 3, 0, 0, 2, 12, 1, 12, 1)],
        [(2, 5, 2, 12, 3, 14, 0, 2, 8, 1, 23, 2)],
        [(2, 2, 2, 12, 3, 14, 0, 2, 7, 1, 3, 3)],
        [(3, 1, 4, 10, 3, 0, 0, 2, 2, 1, 0, 4)],
        [(3, 1, 5, 9, 3, 0, 0, 1, 1, 1, 0, 4)],
        [(3, 2, 8, 6, 3, 0, 0, 2, 10, 1, 14, 1)],
        [(3, 3, 10, 4, 3, 0, 1, 1, 8, 0, 4, 1)],
        [(3, 4, 14, 0, 3, 0, 1, 2, 12, 0, 20, 1)],
        [(3, 8, 14, 0, 3, 0, 1, 2, 300, 1, 64, 1)],
        [(3, 2, 8, 6, 3, 0, 0, 2, 10, 1, 14, 3)],
        [(2, 2, 2, 12, 2, 8, 0, 2, 7, 1, 3, 4), (3, 2, 8, 6, 14, 0, 0, 2, 10, 1, 14, 1)],
        [(4, 1, 4, 10, 3, 0, 0, 2, 3, 1, 0, 4, 2, 1)],
        [(4, 1, 10, 4, 3, 0, 1, 2, 6, 0, 10, 1, 4, 1)],
        [(4, 1, 14, 0, 3, 0, 1, 1, 3, 0, 2, 4, 4, 3)],
        [(4, 1, 5, 9, 3, 0, 0, 2, 2, 0, 0, 3, 2, 0)],
    ]

    def polar_tx(payload, coded, invalid_crc):
        c, blocks = segment_config(len(payload), coded)
        if blocks == 1:
            segments = [payload]
        else:
            first, second = payload[:len(payload) // 2], payload[len(payload) // 2:]
            segments = [np.pad(first, (len(payload) % 2, 0)), second]
        if not invalid_crc:
            return np.concatenate([encode_reference(c, segment)[1] for segment in segments])
        # Linearity gives the difference between the original codeword and one with one CRC bit inverted.
        u = np.zeros(c.N, np.uint8)
        u[np.flatnonzero(c.types == 1)[-1]] = 1
        word = np.array([sum(int(u[j]) for j in range(c.N) if (j & i) == i) & 1 for i in range(c.N)], np.uint8)
        return encode_reference(c, payload)[1] ^ word[c.mapping]

    def frequency_grid(config, slot, hop, payload):
        fmt, rb, ns, start, first, second, extra, qm, *_ = config
        spread, occ = config[12:] if fmt == 4 else (1, 0)
        if fmt == 2:
            _, seeds, _ = f2_params(ns, rb, slot, start, first, second or None, 41, 1234, 77)
            coded = rb * ns * 16
        else:
            p, cs, prime, q, group, coded, seed = f3_config(ns, rb, slot, start, hop, 1234, 77, extra, qm)
            seeds = [seed]
            coded //= spread
        tx = short_reference_encode(payload, coded, qm) if len(payload) <= 11 else polar_tx(payload, coded, config[11] == 2)
        a = (tx ^ np.asarray(gold_reference(seeds[0], coded), np.uint8)).astype(np.float32)
        f = 12 * rb
        grid = np.zeros((ns, f), np.complex64)
        if fmt == 2:
            for i in range(ns):
                b = first if i == 0 or not second else second
                pilot_bits = np.asarray(gold_reference(seeds[1 + i], 8 * (b + rb))[8 * b:], np.float32).reshape(-1, 2)
                z = a[i * 16 * rb:(i + 1) * 16 * rb].reshape(-1, 2)
                grid[i, 1::3] = .70703125 * ((1 - 2 * pilot_bits[:, 0]) + 1j * (1 - 2 * pilot_bits[:, 1]))
                grid[i, np.arange(f) % 3 != 1] = .70703125 * ((1 - 2 * z[:, 0]) + 1j * (1 - 2 * z[:, 1]))
        else:
            if qm == 1:
                symbols = (1 - 2 * a) * (1 + 1j) / np.sqrt(2.) * np.exp(.5j * np.pi * (np.arange(coded) % 2))
            else:
                z = a.reshape(-1, 2)
                symbols = ((1 - 2 * z[:, 0]) + 1j * (1 - 2 * z[:, 1])) / np.sqrt(2.)
            blocks = symbols.reshape(-1, f // spread)
            phase = np.exp(-2j * np.pi * occ * np.arange(spread) / spread)
            spread_symbols = (blocks[:, None, :] * phase[None, :, None]).reshape(-1, f)
            grid[p['data']] = np.fft.fft(spread_symbols, axis=1) / np.sqrt(f)
            if f < 36:
                phi = np.fromfile(ASSETS / f'f3_phi{f}.bin', np.int8).reshape(30, f)
                base = half(np.exp(1j * np.pi * phi[group] / 4))
            else:
                m = np.arange(f) % prime
                base = np.exp(-1j * np.pi * (q * m * (m + 1) % (2 * prime)) / prime)
            m0 = (0, 6, 3, 9)[occ] if fmt == 4 else 0
            grid[p['dmrs']] = [base * rot[(cs[j] + m0) % 12, np.arange(f) % 12] for j in p['dmrs']]
        return grid

    with args.output.open('wb') as stream:
        stream.write(b'XSAIPUC2')
        stream.write(struct.pack('<I', len(cases)))
        for index, requests in enumerate(cases):
            slot, hop = index + 1, 41 + index
            stream.write(struct.pack('<3I', slot, hop, len(requests)))
            slot_grid = np.zeros((2, 14, 24 * 12), np.complex64)
            for config in requests:
                _, rb, ns, start, first, second, _, _, harq, sr, csi, status = config[:12]
                payload = rng.integers(0, 2, harq + sr + csi, np.uint8)
                stream.write(struct.pack(f'<{len(config)}I', *config))
                stream.write((np.zeros_like(payload) if status == 3 else payload).tobytes())
                if status == 3:
                    continue
                grid = frequency_grid(config, slot, hop, payload)
                iq = grid[:, None, :] * channel[None, :, None]
                iq += .002 * (rng.normal(size=iq.shape) + 1j * rng.normal(size=iq.shape))
                for s in range(ns):
                    prb = second if s and second else first
                    slot_grid[:, start + s, prb * 12:(prb + rb) * 12] = iq[s]
            np.stack((slot_grid.real, slot_grid.imag), axis=-1).astype('<f2').tofile(stream)


if __name__ == '__main__':
    main()
