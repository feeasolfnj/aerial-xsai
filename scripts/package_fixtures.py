#!/usr/bin/env python3
"""Package the allowlisted synthetic fixtures from a local validation checkout."""

import argparse
import gzip
import hashlib
import json
from pathlib import Path
import tarfile


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--source-home", type=Path, default=Path.home())
    parser.add_argument("--output", type=Path, default=Path(__file__).resolve().parents[1] / "data")
    args = parser.parse_args()
    home, out = args.source_home, args.output
    out.mkdir(parents=True, exist_ok=True)
    files = {}

    def add(source, target, names):
        for name in names.split():
            src = source / name
            if not src.is_file():
                raise FileNotFoundError(src)
            files[f"{target}/{name}"] = src

    add(home / "vortex-aerial-ldpc-20261125", "encoder/ldpc", "input.bin reference.bin table.bin")
    for case in ("seed0", "seed42", "seed20261022", "negative"):
        add(home / "vortex-aerial-full-20261125" / case, f"encoder/dlsch/{case}",
            "raw.bin prepared.bin tb.bin cb.bin ldpc.bin rate.bin final.bin")
    for case in ("rb4-mcs2", "rb4-mcs14", "rb50-mcs2"):
        assets = home / "vortex-paired-validation-20261204/profiles-build/profiles" / case / "assets"
        add(assets, f"pusch/{case}", "profile.h reference-payload.bin reference-code.bin reference-rm.bin "
            "reference-grid.bin reference-grid-rv1.bin reference-grid-rv2.bin reference-grid-rv3.bin "
            "table.bin gold_lut.bin wfreq.bin shift.bin unshift.bin")
    for name, assets in (("fft", "full.bin fft-dft.bin ofdm.bin"),
                         ("mimo", "full.bin two-layer.bin four-layer.bin multiuser.bin"),
                         ("rs", "full.bin csi-rs.bin srs.bin")):
        add(home / "aerial-xsai/fixtures" / name, name, assets)
    add(home / "vortex-reference-signals-20261125/assets", "rs/constants",
        "gold_lut.bin srs_wide.bin srs_narrow.bin")

    archive = out / "synthetic-fixtures.tar.gz"
    index = {}
    with archive.open("wb") as target:
        with gzip.GzipFile(fileobj=target, filename="", mode="wb", mtime=0, compresslevel=9) as compressed:
            with tarfile.open(fileobj=compressed, mode="w", format=tarfile.USTAR_FORMAT) as tar:
                for name, path in sorted(files.items()):
                    index[name] = hashlib.sha256(path.read_bytes()).hexdigest()
                    info = tarfile.TarInfo(name)
                    info.size = path.stat().st_size
                    info.mode = 0o644
                    with path.open("rb") as source:
                        tar.addfile(info, source)
    (out / "fixture-manifest.json").write_text(json.dumps(index, indent=2) + "\n")
    checksum = hashlib.sha256(archive.read_bytes()).hexdigest()
    (out / "SHA256SUMS").write_text(f"{checksum}  {archive.name}\n")
    print(f"{len(files)} fixtures in {archive.name} ({archive.stat().st_size:,} bytes)")


if __name__ == "__main__":
    main()
