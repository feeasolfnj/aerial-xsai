#!/usr/bin/env python3
"""Export an existing CUDA PUSCH capture without rerunning its channel."""

import argparse
import hashlib
import json
from pathlib import Path

import numpy as np


def export_capture(capture, output, metadata):
    width = 12 * metadata["rb"]
    with np.load(capture, allow_pickle=False) as data:
        assert data["iq"].shape == (3276, 14, 2, 2)
        assert data["iq"].dtype == np.float16
        assert data["payload"].shape == data["fused_payload"].shape == (metadata["tbs_bits"] // 8,)
        assert metadata["start_rb"] == 0
        output.mkdir(parents=True, exist_ok=True)
        np.ascontiguousarray(data["iq"][:width].transpose(2, 1, 0, 3), dtype="<f2").tofile(output / "iq.bin")
        data["payload"].astype("u1").tofile(output / "payload.bin")
        data["fused_payload"].astype("u1").tofile(output / "cuda-payload.bin")
        data["slot"].astype("<u4").tofile(output / "slot.bin")
        data["fused_crc"].astype("<u4").tofile(output / "cuda-crc.bin")
        record = dict(source=capture.name, sha256=hashlib.sha256(capture.read_bytes()).hexdigest(),
                      slot=int(data["slot"]), snr_db=float(data["snr"]), rb=metadata["rb"], mcs=metadata["mcs"],
                      channel=metadata["channel"], cuda_gpu=metadata["cuda_gpu"])
        (output / "source.json").write_text(json.dumps(record, indent=2) + "\n")
    return record


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("capture", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    metadata = json.loads((args.capture.parent / "config.json").read_text())
    export_capture(args.capture, args.output, metadata)


if __name__ == "__main__":
    main()
