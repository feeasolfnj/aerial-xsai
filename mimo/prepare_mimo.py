#!/usr/bin/env python3
"""Export the existing independent NumPy MIMO oracle for the CPU port."""

import argparse
import struct
import sys
from pathlib import Path

import numpy as np


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("vortex_mimo", type=Path)
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    sys.path.insert(0, str(args.vortex_mimo))
    from backend import pack, qam, wfreq_tables
    from test_mimo import fixture, reference

    def save(file, values, dtype):
        file.write(np.ascontiguousarray(values, dtype=dtype).tobytes())

    def record(file, config):
        rb, layers, rx, qm, estimator, residual, multiuser = config
        case = fixture(rb, layers, rx, qm, 30, False, 20261209 + layers + rx + qm)
        case["estimator"] = estimator
        if residual:
            case["noise_obs"] = None
        ref = reference(case, case["bits"])
        f, d = 12 * rb, case["data_symbols"]
        obs = case["noise_obs"]
        count = 0 if obs is None else len(obs)
        width = 0 if estimator == "linear" else (8 if rb >= 8 and rb % 4 == 0 else 4)
        beta = np.sqrt(2) if width else 1.
        file.write(struct.pack("<9If", f, layers, rx, d, qm, count, case["diag"], width, multiuser, beta))
        if multiuser:
            user_bits = case["bits"].reshape(d, f, layers, qm)
            for layer in range(layers):
                save(file, pack(user_bits[:, :, layer, :]), "<u4")
        else:
            save(file, pack(case["bits"]), "<u4")
        save(file, case["pilot"], "<c8")
        save(file, qam(qm), "<f4")
        save(file, case["h"], "<c8")
        save(file, case["noise"], "<c8")
        if count:
            save(file, obs, "<c8")
        if width:
            wfreq, shift, unshift = wfreq_tables(width)
            save(file, wfreq, "<f4")
            save(file, shift, "<c8")
            save(file, unshift, "<c8")
        for key in ("tx", "rx", "ls", "est", "cov", "ri", "w", "gain", "precision", "E", "sym", "llr"):
            save(file, ref[key], "<f4" if key in ("gain", "precision", "llr") else "<c8")

    two_layer = (4, 2, 4, 4, "wfreq", False, False)
    four_layer = (4, 4, 8, 4, "wfreq", True, False)
    multiuser = (4, 2, 4, 4, "linear", False, True)
    full = [two_layer, four_layer, multiuser,
            (4, 1, 2, 2, "linear", False, False),
            (4, 2, 2, 2, "linear", False, False),
            (4, 3, 4, 6, "wfreq", False, False),
            (4, 4, 4, 6, "linear", False, False),
            (8, 2, 4, 8, "wfreq", False, False)]
    args.destination.mkdir(parents=True, exist_ok=True)
    for name, cases in (("full", full), ("two-layer", [two_layer]),
                        ("four-layer", [four_layer]), ("multiuser", [multiuser])):
        with (args.destination / (name + ".bin")).open("wb") as file:
            file.write(struct.pack("<I", len(cases)))
            for case in cases:
                record(file, case)


if __name__ == "__main__":
    main()
