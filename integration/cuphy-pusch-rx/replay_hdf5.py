#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Replay fixed-profile native cuPHY PUSCH HDF5 test vectors on the CPU backend."""
import argparse
import os
from pathlib import Path
import struct
import subprocess

import h5py
import numpy as np


def row(file, dataset, fields):
    records = file[dataset]
    if records.size != 1 or not records.dtype.names:
        raise ValueError(f"{dataset} must contain one compound record")
    record = records[...].reshape(-1)[0]
    for name, expected in fields.items():
        if name not in records.dtype.names or int(record[name]) != expected:
            raise ValueError(f"Unsupported {dataset}.{name}; expected {expected}")
    return record


def export(file, output):
    gnb = row(file, "gnb_pars", {"nUserGroups": 1, "numTb": 1, "nRx": 2, "nPrb": 4, "mu": 1})
    slot = int(gnb["slotNumber"])
    if not 0 <= slot < 20:
        raise ValueError("Invalid slot for 30 kHz")
    row(file, "ueGrp_pars", {"startPrb": 0, "nPrb": 4, "nUes": 1, "nUplinkStreams": 2,
                            "StartSymbolIndex": 2, "NrOfSymbols": 12, "dmrsSymLocBmsk": 4})
    tb = row(file, "tb_pars", {"userGroupIndex": 0, "numDmrsCdmGrpsNoData": 2, "dmrsScramId": 41,
                              "enableTfPrcd": 0, "nSCID": 0, "dmrsPortBmsk": 1, "mcsTableIndex": 0,
                              "mcsIndex": 2, "rv": 0, "targetCodeRate": 1930, "qamModOrder": 2,
                              "nTbByte": 24, "nRnti": 1234, "dataScramId": 0, "numLayers": 1})
    if "pduBitmap" in tb.dtype.names and int(tb["pduBitmap"]) not in (1, 17):
        raise ValueError("HDF5 replay supports UL-SCH without UCI")
    if ("ndi" in tb.dtype.names and int(tb["ndi"]) != 1) or ("I_LBRM" in tb.dtype.names and tb["I_LBRM"]):
        raise ValueError("HDF5 replay supports a fresh TB without limited-buffer rate matching")

    iq = file["DataRx"]
    if iq.ndim != 3 or iq.shape[:2] != (2, 14) or iq.shape[2] not in (48, 3276):
        raise ValueError("DataRx must have HDF5 order [Rx][symbol][subcarrier]")
    if not {"re", "im"}.issubset(iq.dtype.names or ()):
        raise ValueError("DataRx must use the cuPHY re/im compound type")
    selected = iq[:, :, :48]
    iq16 = np.empty((2, 14, 48, 2), dtype="<f2")
    for index, part in enumerate(("re", "im")):
        if selected[part].dtype.kind != "f" or not np.all(np.isfinite(selected[part])):
            raise ValueError("DataRx components must be finite floating-point samples")
        if np.any(np.abs(selected[part]) > np.finfo(np.float16).max):
            raise ValueError("DataRx is outside the FP16 input range")
        iq16[..., index] = selected[part]
    truth = file["tb_data"][...].reshape(-1)
    if truth.dtype != np.uint8 or truth.size not in (24, 26, 28):
        raise ValueError("tb_data must contain one 24-byte TB with optional CRC and alignment")
    output.mkdir()
    iq16.tofile(output / "iq.bin")
    (output / "slot.bin").write_bytes(struct.pack("<I", slot))
    return slot, truth[:24].tobytes()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("files", type=Path, nargs="+")
    args = parser.parse_args()
    runner = Path(__file__).resolve().parent.parent / "oai-fapi" / "run-phy.sh"
    if not os.environ.get("XSAI_FAPI_CUPHY_GUEST"):
        parser.error("Run through run-hdf5.sh to build the cuPHY CPU guest")
    for i, path in enumerate(args.files):
        directory = args.output / f"slot-{i}"
        with h5py.File(path, "r") as file:
            slot, truth = export(file, directory)
        result_path = directory / "result.bin"
        subprocess.run(["bash", runner, directory, str(slot), result_path], check=True)
        result = result_path.read_bytes()
        if len(result) != len(truth) + 1 or result[0]:
            raise ValueError(f"UL-SCH CRC or output size mismatch for {path}")
        errors = sum((a ^ b).bit_count() for a, b in zip(result[1:], truth))
        if errors:
            raise ValueError(f"{errors} mismatched payload bits for {path}")
        print(f"XSAI_CUPHY_PUSCH_HDF5 slot={slot} payload_bits={8 * len(truth)} bit_errors=0 crc=0", flush=True)
    print(f"XSAI_CUPHY_PUSCH_HDF5_PASS cases={len(args.files)}", flush=True)


if __name__ == "__main__":
    main()
