#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Make FP16 slot grids with known PUCCH F0/F1 HARQ, SR and DTX outcomes."""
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
    from backend import f0_reference_params, f0_table, f1_configuration
    from test_control import f0_expected

    rng = np.random.default_rng(2026121301)
    base, phase = f0_table()
    channel = np.array([.75 + .13j, .55 - .12j])
    # format, start, symbols, first PRB, second PRB, hopping, initial shift, OCC, HARQ, SR flag, hypothesis, DTX
    cases = [
        (3, 41, [(0, 13, 1, 1, 0, 0, 6, 0, 0, 1, 0, 0)]),
        (4, 42, [(0, 12, 2, 1, 3, 1, 7, 0, 2, 1, 7, 0)]),
        (5, 43, [(0, 12, 2, 1, 3, 1, 3, 0, 2, 1, 0, 1)]),
        (6, 44, [(1, 10, 4, 2, 0, 0, 5, 1, 2, 1, 2, 0)]),
        (7, 45, [(1, 0, 14, 2, 0, 0, 9, 3, 1, 0, 1, 0)]),
        (8, 46, [(1, 6, 8, 2, 0, 0, 5, 2, 2, 1, 0, 1)]),
        (9, 47, [(0, 12, 2, 1, 0, 0, 4, 0, 1, 0, 1, 0),
                 (1, 3, 11, 2, 0, 0, 8, 1, 2, 0, 1, 0)]),
    ]
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open('wb') as output:
        output.write(b'XSAIPUC1')
        output.write(struct.pack('<I', len(cases)))
        for slot, hopping_id, requests in cases:
            output.write(struct.pack('<3I', slot, hopping_id, len(requests)))
            grid = np.zeros((2, 14, 48), np.complex64)
            for format_id, start, ns, rb, second, hop, initial, occ, nh, sr, index, dtx in requests:
                if format_id == 0:
                    offset = ({0: [0], 1: [0, 9, 3, 6] if sr else [0, 6],
                               2: [0, 1, 9, 10, 3, 4, 6, 7] if sr else [0, 9, 3, 6]})[nh][index]
                    sequences, common = f0_reference_params(hopping_id, slot, start, ns, hop, hop)
                    ideal = np.array([base[sequences[s]] * phase[(common[s] + initial + offset) % 12]
                                      for s in range(ns)])
                    bits, requested_sr = f0_expected(index, nh, sr)
                else:
                    b, p, _, w, cs, *_ = f1_configuration(ns, hopping_id, slot, start, initial, occ)
                    ideal = np.array([np.conj(b[hopping_id % 30] * p[:, cs[s]] * w[s]) for s in range(ns)])
                    real = 1 - 2 * (index & 1)
                    imag = 1 - 2 * ((index & 1) if nh == 1 else ((index >> 1) & 1))
                    ideal[1::2] *= complex(real, imag) / np.sqrt(2.)
                    bits = [(index >> bit) & 1 for bit in range(nh)]
                    requested_sr = sr
                if not dtx:
                    for sym in range(ns):
                        target = second if hop and sym else rb
                        rx = channel[:, None] * ideal[sym] + .001 * (rng.normal(size=(2, 12)) + 1j * rng.normal(size=(2, 12)))
                        grid[:, start + sym, target * 12:(target + 1) * 12] = rx
                else:
                    bits, requested_sr = [2, 2], 0
                data = [format_id, start, ns, rb, second, hop, initial, occ, nh, sr, requested_sr, dtx,
                        *(bits + [0] * (2 - len(bits)))]
                output.write(struct.pack('<14I', *data))
            np.stack((grid.real, grid.imag), axis=-1).astype('<f2').tofile(output)


if __name__ == '__main__':
    main()
