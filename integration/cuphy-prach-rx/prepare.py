#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Produce independent two-cell PRACH fixtures from Aerial geometry and a NumPy FFT."""
import argparse
from pathlib import Path
import os
import struct
import sys

import numpy as np

from gen_tables import read_tables


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('aerial_sdk', type=Path)
    parser.add_argument('destination', type=Path)
    args = parser.parse_args()
    os.environ.setdefault('AERIAL_XSAI_CONTROL_ROOT', str(args.destination.parent))
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'control'))
    from test_control import reference_prach, half

    t = read_tables(args.aerial_sdk)
    # Both cells use FR1 TDD. Root-index wrap is exercised on the short format.
    formats = [(t['FR1TDD'].index(2), 1, 7, 136, 2, 144, 12), (0, 0, 1, 7, 2, 864, 1)]
    rng = np.random.default_rng(139839)
    channels = np.array([.75 - .12j, .53 + .17j])

    def db(p):
        return 10. * np.log10(p) if p > 0 else -100.

    def emit(stream, static, dynamic, force, targets):
        index, mu, zcz, root_index, nr, l_oran, rep = formats[static]
        short = t['FR1TDD'][index] == 2
        length, nfft = (139, 256) if short else (839, 1024)
        ncs = t['NCS_15kplus' if short else 'NCS_1p25k'][zcz]
        kbar, spacing = (2, 15000 << mu) if short else (1 if mu else 7, 1250)
        threshold = force or t['threshold'][12 * mu + (0 if short else 6) + nr - 1]
        zones = length // ncs
        roots = t[f'logIdx2u_{length}']
        k = np.arange(length)
        refs = np.array([np.fft.fft(np.exp(-1j * np.pi * roots[(root_index + j) % len(roots)] * k * (k + 1) / length))
                         / np.sqrt(length) for j in range((64 + zones - 1) // zones)], dtype=np.complex64)
        samples = np.zeros((nr, rep, l_oran), np.complex64)
        for preamble, tap, amp in targets:
            sequence = refs[preamble // zones] * np.exp(2j * np.pi * k * ((preamble % zones) * ncs / length - tap / nfft))
            samples[:, :, kbar:kbar + length] += amp * channels[:, None, None] * sequence[None, None, :]
        if targets:
            samples += .001 * (rng.normal(size=samples.shape) + 1j * rng.normal(size=samples.shape))
        _, mean, peak, _, ids, locs, _ = reference_prach(samples, refs, ncs, kbar, 1, threshold)
        if ids != sorted(preamble for preamble, *_ in targets):
            raise RuntimeError(f'Unexpected independent detection {ids}')
        noise_zones = mean.mean(axis=0)[peak.mean(axis=0) < mean.mean() * threshold]
        power_per_antenna = np.mean(np.abs(half(samples)) ** 2, axis=(1, 2))
        stream.write(struct.pack('<2IfI2f', static, dynamic, force, len(ids), db(power_per_antenna.mean()),
                                 db(noise_zones.mean() if noise_zones.size else 0.)))
        stream.write(struct.pack('<2f', *(db(p) for p in power_per_antenna)))
        for preamble in ids:
            stream.write(struct.pack('<I2f', preamble, max(0, locs[preamble]) / (nfft * spacing), peak[:, preamble].mean()))
        np.stack((samples.real, samples.imag), axis=-1).astype('<f2').tofile(stream)

    with args.destination.open('wb') as stream:
        stream.write(b'XSAIPRA1')
        for config in formats:
            stream.write(struct.pack('<7I', *config))
        stream.write(struct.pack('<I', 2))
        stream.write(struct.pack('<I', 2))
        emit(stream, 0, 1, 0., [(3, 2, .7), (17, 1, .55)])
        emit(stream, 1, 0, 12., [(7, 3, .75), (41, 4, .55)])
        stream.write(struct.pack('<I', 1))
        emit(stream, 0, 0, 0., [])


if __name__ == '__main__':
    main()
