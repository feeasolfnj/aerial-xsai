"""Add a CPU replay mode to the upstream C++ example in the build directory."""
import hashlib
from pathlib import Path
import re
import sys


source, output = map(Path, sys.argv[1:])
raw = source.read_bytes()
original = raw.decode("utf-8")
matches = list(re.finditer(r"^int main\(int argc, char\* argv\[\]\)\s*\{", original, re.MULTILINE))
if len(matches) != 1:
    raise SystemExit(f"Unexpected official example entry point in {source}")

# Retain the original entry signature and CUDA branch in the generated TU.
entry = matches[0].group()
output.write_text(
    '#if defined(AERIAL_XSAI_CPU_REPLAY)\n'
    '#include "iq_replay_entry.h"\n'
    f'{entry}\n    return xsai_pusch_rx_replay_main(argc, argv);\n}}\n'
    '#else\n' + original + '\n#endif\n', encoding="utf-8"
)
print(f"UPSTREAM_EXAMPLE sha256={hashlib.sha256(raw).hexdigest()} {source}")
