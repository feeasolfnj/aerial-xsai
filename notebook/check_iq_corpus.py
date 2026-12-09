#!/usr/bin/env python3
"""Replay the same CUDA IQ as Aerial-Vortex with the RISC-V CPU receiver."""

import argparse
from collections import Counter
import csv
import json
import os
from pathlib import Path
import subprocess

from prepare_capture import export_capture


DATASETS = {
    "rb4-mcs2-tdla": ("rb4-mcs2", "rb4-mcs2-ofdm", "rb4-mcs2-tdla-results"),
    "rb4-mcs14-tdlc": ("rb4-mcs14", "rb4-mcs14", "rb4-mcs14-tdlc-results"),
    "rb50-mcs2-tdla": ("rb50-mcs2", "rb50-mcs2", "rb50-mcs2-tdla-r2-results"),
}


def load_vortex_archive(directory):
    archive = {}
    for path in sorted(directory.glob("part-*.jsonl")):
        for line in path.read_text().splitlines():
            item = json.loads(line)
            if item["file"] in archive:
                raise ValueError(f"Duplicate Vortex record: {item['file']}")
            archive[item["file"]] = item
    return archive


def summarize(rows):
    bits = sum(row["tb_bits"] for row in rows)
    result = {"samples": len(rows), "bits": bits}
    for impl in ("cpu", "cuda", "vortex"):
        errors = sum(row[f"{impl}_payload_errors"] for row in rows)
        result[f"{impl}_bit_errors"] = errors
        result[f"{impl}_ber"] = errors / bits
        wrong_blocks = sum(row[f"{impl}_payload_errors"] > 0 for row in rows)
        result[f"{impl}_block_errors"] = wrong_blocks
        result[f"{impl}_bler"] = wrong_blocks / len(rows)
        result[f"{impl}_crc_failures"] = sum(row[f"{impl}_crc"] != 0 for row in rows)
    result["cpu_crc_payload_disagreements"] = sum(
        (row["cpu_crc"] == 0) != (row["cpu_payload_errors"] == 0) for row in rows)
    result["cpu_vortex_payload_decision_disagreements"] = sum(
        (row["cpu_payload_errors"] == 0) != (row["vortex_payload_errors"] == 0) for row in rows)
    result["cpu_vortex_crc_decision_disagreements"] = sum(
        (row["cpu_crc"] == 0) != (row["vortex_crc"] == 0) for row in rows)
    result["vortex_observation_matches"] = sum(row["vortex_observation_match"] for row in rows)
    return result


def run(dataset, paired, root, destination):
    profile, build, results = DATASETS[dataset]
    source = paired / dataset
    metadata = json.loads((source / "config.json").read_text())
    if [metadata[key] for key in ("rx", "start_rb", "rnti", "data_id", "dmrs_id", "scid")] != [2, 0, 1234, 0, 41, 0]:
        raise ValueError(f"Unsupported received-IQ geometry for {dataset}")
    input_files = sorted(source.glob("*.npz"))
    archive = load_vortex_archive(paired / results)
    count = len(metadata["snr_db"]) * metadata["trials_per_snr"]
    if len(input_files) != count or set(archive) != {p.name for p in input_files}:
        raise ValueError(f"Incomplete corpus or Vortex archive for {dataset}")
    fixture_dirs = [destination / "fixtures" / path.stem for path in input_files]
    records = [export_capture(path, folder, metadata) for path, folder in zip(input_files, fixture_dirs)]
    if Counter(r["snr_db"] for r in records) != {snr: metadata["trials_per_snr"] for snr in metadata["snr_db"]}:
        raise ValueError(f"Incomplete per-SNR corpus for {dataset}")
    for record in records:
        old = archive[record["source"]]
        if (record["sha256"], record["slot"], record["snr_db"]) != (old["vector_sha256"], old["slot"], old["snr_db"]):
            raise ValueError(f"Vortex capture provenance mismatch for {record['source']}")

    executable = root / "build" / f"pusch-{build}" / "pusch-rv64"
    assets = root / "fixtures/pusch" / profile
    command = ["qemu-riscv64", str(executable), str(assets), "--capture-only", *map(str, fixture_dirs)]
    with (destination / "qemu.log").open("w") as log:
        subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, check=True, timeout=300)
    lines = (destination / "qemu.log").read_text().splitlines()
    if len(lines) != count + 1 or lines[-1] != "PASSED":
        raise ValueError(f"Incomplete CPU results for {dataset}")
    rows = []
    for record, line in zip(records, lines[:-1]):
        if not line.startswith("CAPTURE "):
            raise ValueError(f"Unexpected CPU result line: {line}")
        fields = {key: int(value) for key, value in (part.split("=") for part in line.split()[1:])}
        old = archive[record["source"]]["fused"]
        if (fields["slot"], fields["tb_bits"], fields["cuda_payload_errors"], fields["cuda_crc"]) != (
                record["slot"], metadata["tbs_bits"], old["cuda_bit_errors"], old["cuda_crc"]):
            raise ValueError(f"CPU run used a different CUDA reference for {record['source']}")
        match = (fields["cpu_payload_errors"], fields["cpu_crc"], fields["output_bit_mismatches"]) == (
            old["vortex_bit_errors"], old["vortex_crc"], old["output_bit_mismatches"])
        rows.append({**record, **{k: v for k, v in fields.items() if k != "rx_cycles"},
                     "vortex_payload_errors": old["vortex_bit_errors"], "vortex_crc": old["vortex_crc"],
                     "vortex_observation_match": match})
    with (destination / "per-tb.csv").open("w", newline="") as file:
        writer = csv.DictWriter(file, rows[0].keys())
        writer.writeheader()
        writer.writerows(rows)
    per_snr = [{"snr_db": snr, **summarize([r for r in rows if r["snr_db"] == snr])} for snr in metadata["snr_db"]]
    result = {"dataset": dataset, "engine": "qemu-riscv64", "total": summarize(rows), "per_snr": per_snr}
    (destination / "summary.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps({"dataset": dataset, **result["total"]}), flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("dataset", choices=DATASETS)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--paired", type=Path, required=True)
    parser.add_argument("--root", type=Path,
                        default=Path(os.environ.get("AERIAL_XSAI_WORK", Path.home() / ".cache/aerial-xsai")))
    args = parser.parse_args()
    run(args.dataset, args.paired, args.root, args.destination)


if __name__ == "__main__":
    main()
