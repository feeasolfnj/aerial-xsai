#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Add the RV64 offline entry to the upstream cuphycontroller_scf source."""
import hashlib
from pathlib import Path
import re
import sys

source, output = map(Path, sys.argv[1:])
raw = source.read_bytes()
original = raw.decode("utf-8")
entries = re.findall(r"^int main\(int argc\s*,\s*char\s*\*\s*argv\[\]\)\s*\{", original, re.MULTILINE)
if len(entries) != 1:
    raise SystemExit(f"Unexpected upstream controller entry in {source}")
output.write_text(
    "#ifdef AERIAL_XSAI_CPU_OFFLINE\n"
    "int xsai_scf_cpu_main(int argc, char **argv);\n"
    + entries[0] + "\n    return xsai_scf_cpu_main(argc, argv);\n}\n"
    "#else\n" + original + "\n#endif\n",
    encoding="utf-8",
)
print(f"UPSTREAM_CONTROLLER sha256={hashlib.sha256(raw).hexdigest()} {source}")
