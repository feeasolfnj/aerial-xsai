# SPDX-License-Identifier: Apache-2.0
"""Write the extracted cuPHY short-block codebook as a C++ constant."""
from pathlib import Path
import struct
import sys

source, output = map(Path, sys.argv[1:])
words = struct.unpack("<2048I", source.read_bytes())
with output.open("w", encoding="ascii") as stream:
    print("#pragma once\n#include <cstdint>\ninline constexpr uint32_t PuschRmCodebook[] = {", file=stream)
    for start in range(0, len(words), 8):
        print("    " + ", ".join(f"0x{word:08x}u" for word in words[start:start + 8]) + ",", file=stream)
    print("};", file=stream)
