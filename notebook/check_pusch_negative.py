#!/usr/bin/env python3
"""Check that a single corrupted PUSCH TX grid position is rejected."""

import argparse
import os
from pathlib import Path
import struct
import subprocess


def verify(output):
    lines = output.splitlines()
    rows = [line for line in lines if line.startswith("PUSCH ")]
    if len(rows) != 1 or not lines or lines[-1] != "FAILED":
        raise RuntimeError(f"Expected one PUSCH negative result:\n{output}")
    fields = dict(part.split("=") for part in rows[0].split()[1:])
    expected = {"rv": "0", "code_bit_errors": "0", "grid_errors": "1", "llr_sign_errors": "0",
                "payload_errors": "0", "crc": "0", "syndrome": "0"}
    if any(fields[key] != value for key, value in expected.items()):
        raise RuntimeError(f"Corruption was not isolated to one reference RE:\n{output}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("destination", type=Path)
    parser.add_argument("--root", type=Path,
                        default=Path(os.environ.get("AERIAL_XSAI_WORK", Path.home() / ".cache/aerial-xsai")))
    parser.add_argument("--gem5-repo", type=Path,
                        default=Path(os.environ.get("AERIAL_GEM5_REPO", Path.home() / "gem5-xsai/source")))
    parser.add_argument("--gem5-binary", type=Path, default=os.environ.get("AERIAL_GEM5_BINARY"))
    args = parser.parse_args()
    root = args.root
    destination = args.destination.resolve()
    original = root / "fixtures/pusch/rb4-mcs2"
    bad = destination / "negative-assets"
    bad.mkdir(parents=True, exist_ok=True)
    for filename in ("reference-payload.bin", "reference-code.bin", "reference-rm.bin", "table.bin",
                     "gold_lut.bin", "wfreq.bin", "shift.bin", "unshift.bin"):
        link = bad / filename
        if link.is_symlink() and link.resolve() == original / filename:
            continue
        link.symlink_to(original / filename)
    grid = bytearray((original / "reference-grid.bin").read_bytes())
    value = struct.unpack_from("<f", grid)[0]
    struct.pack_into("<f", grid, 0, value + .25)
    (bad / "reference-grid.bin").write_bytes(grid)

    executable = root / "build/pusch-rb4-mcs2-ofdm/pusch-rv64"
    qemu = subprocess.run(["qemu-riscv64", str(executable), str(bad), "--rv0-only"],
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=60)
    (destination / "qemu.log").write_text(qemu.stdout)
    if qemu.returncode != 1:
        raise RuntimeError(f"Expected CPU failure status 1, got {qemu.returncode}")
    verify(qemu.stdout)

    repo = args.gem5_repo
    gem5 = args.gem5_binary or repo / "build/RISCV_MATRIX/gem5.opt"
    result = destination / "gem5"
    result.mkdir(exist_ok=True)
    with (result / "sim.log").open("w") as log:
        run = subprocess.run([str(gem5), "--listener-mode=off",
                              f"--outdir={result}", "configs/example/se.py", "-c", str(executable),
                              f"--options={bad} --rv0-only", "--output=program.out", "--mem-type=SimpleMemory",
                              "--mem-size=512MB", "--no-pf", "--no-l3cache", "--warmup-insts-no-switch=0"],
                             cwd=repo, stdout=log, stderr=subprocess.STDOUT, timeout=360)
    if run.returncode not in (0, 1) or "exiting with last active thread context" not in (result / "sim.log").read_text():
        raise RuntimeError("gem5 did not complete the negative PUSCH program")
    output = (result / "program.out").read_text()
    verify(output)
    print(output, end="")
    print("NEGATIVE_CHECK_PASSED: both engines detected exactly one corrupted reference RE")


if __name__ == "__main__":
    main()
