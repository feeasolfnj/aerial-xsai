#!/usr/bin/env python3
"""Generate independent CSI-RS and SRS reference vectors for the CPU port."""

import argparse
import struct
import sys
from pathlib import Path

import numpy as np


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("vortex_source", type=Path)
    parser.add_argument("assets", type=Path)
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    sys.path.insert(0, str(args.vortex_source))
    from geometry import csi_plan, scalar_csi_grid, scalar_srs, srs_sequence_cfg
    from test_geometry import csi_config, srs_config

    def save(file, value, dtype="<c8"):
        file.write(np.ascontiguousarray(value, dtype=dtype).tobytes())

    def csi(file, row):
        config = csi_config(row, start_prb=2, num_prb=4)
        plan = csi_plan(config, 12)
        nsc, nr = 144, 2
        file.write(struct.pack("<9If", 0, row, nsc, nr, plan.rows_out, plan.ports, len(plan.entries),
                               config.idx_slot_in_frame, config.scramb_id, config.beta))
        lut = (args.assets / "gold_lut.bin").read_bytes()
        if len(lut) != 52 * 8:
            raise ValueError("Invalid CSI-RS Gold table")
        file.write(lut)
        for entry in plan.entries:
            file.write(struct.pack("<3I", entry.port, entry.out_rb, len(entry.terms)))
            for term in entry.terms:
                file.write(struct.pack("<3Ii", term.sc, term.sym, term.m, term.sign))
            file.write(bytes(16 * (8 - len(entry.terms))))
        grid = np.zeros((plan.ports, 14, nsc), np.complex64)
        grid[:, -1, -1] = .17 - .04j
        for location, value in scalar_csi_grid(config, plan).items():
            grid[location] = value
        h = np.array([[.5 + .031 * k + .11j for k in range(plan.ports)],
                      [.3 + .013 * k - .07j for k in range(plan.ports)]], dtype=np.complex64)
        save(file, h)
        save(file, grid)
        save(file, np.repeat(h[:, :, None], plan.rows_out, axis=-1))

    def srs(file):
        config = srs_config()
        n, prime, root = srs_sequence_cfg(config)
        nsc = n * 2
        h = np.array([.7 + .2j, .9 - .25j, .5 + .1j, .8 - .4j])
        file.write(struct.pack("<7I", 1, nsc, len(h), prime, root, config.start_sym, config.comb_offset))
        sequence = np.asarray(scalar_srs(config), dtype=np.complex128)
        grid = np.zeros((14, nsc), np.complex128)
        grid[config.start_sym, config.comb_offset::2] = sequence
        y = h[:, None] * grid[config.start_sym]
        y = y.real.astype(np.float16).astype(np.float64) + 1j * y.imag.astype(np.float16).astype(np.float64)
        wide = np.fromfile(args.assets / "srs_wide.bin", "<c8").astype(np.complex128).reshape(24, 24)
        narrow = np.fromfile(args.assets / "srs_narrow.bin", "<c8").astype(np.complex128).reshape(24, 24)
        removed = (y[:, config.comb_offset::2] * sequence.conj()).reshape(len(h), 68, 24)
        filtered = np.einsum("kj,rbj->rbk", wide, removed)
        corr = (filtered[:, :, 1:] * filtered[:, :, :-1].conj()).mean(axis=(0, 2))
        rot = np.exp(-1j * np.angle(corr[:, None]) * np.arange(24))
        filtered = np.einsum("kj,rbj->rbk", narrow, removed * rot[None, :, :])
        estimates = filtered.reshape(len(h), 136, 12).mean(axis=-1)
        signal = (np.abs(filtered) ** 2).reshape(len(h), 136, 12).mean(axis=-1)
        residual = (np.abs(removed - filtered * rot[None, :, :].conj()) ** 2).reshape(len(h), 136, 12).mean(axis=-1)
        for values in (wide, narrow, y, grid, corr, estimates, signal + 1j * residual):
            save(file, values)

    args.destination.mkdir(parents=True, exist_ok=True)
    for name, rows, include_srs in (("full", range(1, 19), True), ("csi-rs", [6, 18], False), ("srs", [], True)):
        with (args.destination / (name + ".bin")).open("wb") as file:
            file.write(struct.pack("<I", len(rows) + include_srs))
            for row in rows:
                csi(file, row)
            if include_srs:
                srs(file)


if __name__ == "__main__":
    main()
