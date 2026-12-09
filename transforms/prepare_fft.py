#!/usr/bin/env python3
"""Build deterministic inputs and independent NumPy FP64 references."""

import argparse
import re
import struct
from pathlib import Path

import numpy as np


def write_iq(file, values):
    file.write(np.ascontiguousarray(values, dtype="<c8").tobytes())


def official_sizes(sdk):
    path = sdk / "cuPHY/src/cuphy/channel_eq/dft_s_ofdm_bluestein_workspace.hpp"
    text = re.search(r"CUPHY_PUSCH_DFT_S_OFDM_DFT_SIZES\s*=\s*\{(.*?)\};", path.read_text(), re.S)[1]
    return [int(i) for i in re.findall(r"\b\d+\b", re.sub(r"//[^\n]*", "", text))]


def vector(rng, shape):
    return (rng.normal(size=shape) + 1j * rng.normal(size=shape)).astype("<c8")


def transform(file, rng, n, inverse, mode, dft=False):
    values = vector(rng, n)
    if mode == 2:
        norm = "ortho"
    else:
        norm = None
    reference = (np.fft.ifft if inverse else np.fft.fft)(values.astype(np.complex128), norm=norm)
    if inverse and mode == 0:
        reference *= n
    file.write(struct.pack("<4I", (2 if dft else 0) + inverse, n, mode, 1))
    write_iq(file, values)
    write_iq(file, reference)


def ofdm(file, rng, n, active, prefix):
    grid = vector(rng, (len(prefix), active))
    expanded = np.zeros((len(prefix), n), np.complex128)
    lo = (n - active) // 2
    expanded[:, lo:lo + active] = grid
    time = np.fft.ifft(np.fft.ifftshift(expanded, axes=-1), axis=-1, norm="ortho")
    wave = np.concatenate([np.concatenate((row[n - cp:], row)) for cp, row in zip(prefix, time)])
    file.write(struct.pack("<4I", 4, n, active, len(prefix)))
    file.write(np.asarray(prefix, dtype="<u4").tobytes())
    write_iq(file, grid)
    write_iq(file, wave)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("sdk", type=Path)
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    args.destination.mkdir(parents=True, exist_ok=True)
    sizes = official_sizes(args.sdk)
    if len(sizes) != 53 or 600 not in sizes:
        raise ValueError("Unexpected Aerial DFT-s-OFDM table")
    rng = np.random.default_rng(20261209)
    with (args.destination / "full.bin").open("wb") as file:
        file.write(struct.pack("<I", 7 * 6 + len(sizes) * 2 + 2))
        for n in (128, 256, 512, 1024, 2048, 4096, 8192):
            for mode in (0, 1, 2):
                for inverse in (False, True):
                    transform(file, rng, n, inverse, mode)
        for n in sizes:
            for inverse in (False, True):
                transform(file, rng, n, inverse, 2, dft=True)
        ofdm(file, rng, 2048, 106 * 12, [176] + [144] * 13)
        ofdm(file, rng, 4096, 273 * 12, [352] + [288] * 13)
    with (args.destination / "fft-dft.bin").open("wb") as file:
        file.write(struct.pack("<I", 4))
        for inverse in (False, True):
            transform(file, rng, 128, inverse, 2)
            transform(file, rng, 600, inverse, 2, dft=True)
    with (args.destination / "ofdm.bin").open("wb") as file:
        file.write(struct.pack("<I", 1))
        ofdm(file, rng, 2048, 106 * 12, [176, 144])


if __name__ == "__main__":
    main()
