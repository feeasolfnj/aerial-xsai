#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare the fixed 4-RB PUSCH stage exports from 5GModel and gem5-XSAI."""
import argparse
import hashlib
import json
from pathlib import Path

import numpy as np


def read(directory, name, dtype, count):
    path = directory / f"{name}.bin"
    raw = path.read_bytes()
    if len(raw) != np.dtype(dtype).itemsize * count:
        raise ValueError(f"Unexpected byte count in {path}")
    values = np.frombuffer(raw, dtype=dtype)
    if not np.isfinite(values).all():
        raise ValueError(f"Non-finite values in {path}")
    return values


def bit_errors(a, b):
    return int(np.count_nonzero(np.unpackbits(np.bitwise_xor(a, b))))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("official", type=Path)
    parser.add_argument("gem5", type=Path)
    args = parser.parse_args()

    stages = {}
    # H and LLR use mixed absolute/relative limits for FP32 accumulation.
    for name, dtype, count, absolute, relative in (
        ("dmrs", "<c8", 24, 0, 0),
        ("ls", "<c8", 48, 1e-6, 1e-5),
        ("channel", "<c8", 96, 1e-6, 1e-5),
        ("noise", "<f4", 4, 1e-6, 1e-5),
        ("demapper", "<f4", 1056, 1e-5, 1e-5),
        ("llr", "<f4", 1056, 1e-5, 1e-5),
    ):
        expected = read(args.official, name, dtype, count)
        actual = read(args.gem5, name, dtype, count)
        delta = np.abs(actual - expected)
        stages[name] = {
            "count": count,
            "max_abs_error": float(delta.max()),
            "rms_error": float(np.sqrt(np.mean(delta.astype(np.float64) ** 2))),
            "absolute_tolerance": absolute,
            "relative_tolerance": relative,
            "outside_tolerance": int(np.count_nonzero(delta > absolute + relative * np.abs(expected))),
        }
        if name in ("demapper", "llr"):
            stages[name]["sign_errors"] = int(np.count_nonzero((expected < 0) != (actual < 0)))

    expected = read(args.official, "result", "u1", 25)
    actual = read(args.gem5, "result", "u1", 25)
    transmitted = read(args.capture, "payload", "u1", 24)
    crc_ok = bool(expected[0] == actual[0] == 0)
    payload = {
        "bits": 192,
        "gem5_vs_5gmodel_bit_errors": bit_errors(actual[1:], expected[1:]),
        "gem5_vs_transmitted_bit_errors": bit_errors(actual[1:], transmitted),
        "5gmodel_vs_transmitted_bit_errors": bit_errors(expected[1:], transmitted),
    }
    iterations, syndrome = read(args.gem5, "stats", "<u4", 2)
    passed = (crc_ok and all(value == 0 for key, value in payload.items() if key.endswith("_errors"))
              and all(row["outside_tolerance"] == 0 and row.get("sign_errors", 0) == 0 for row in stages.values()))
    print(json.dumps({
        "iq_sha256": hashlib.sha256((args.capture / "iq.bin").read_bytes()).hexdigest(),
        "slot": int(read(args.capture, "slot", "<u4", 1)[0]),
        "stages": stages,
        "crc_status": {"5gmodel": int(expected[0]), "gem5": int(actual[0])},
        "gem5_decoder": {"iterations": int(iterations), "syndrome_violations": int(syndrome)},
        "payload": payload,
        "passed": passed,
    }, indent=2))
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
