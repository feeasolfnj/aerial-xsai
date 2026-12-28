#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Prepare a single-code-block, single-layer CPU slot profile from the Aerial SDK."""
import argparse
import ast
import math
from pathlib import Path
import re
import sys
from typing import List, Tuple

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from prepare_gold import gold_lut


def coding_parameters(sdk, rb, mcs, first, symbols, pilots, size):
    utilities = sdk / "pyaerial/src/aerial/phy5g/ldpc/util.py"
    names = {
        "get_mcs", "get_tb_size", "get_base_graph", "max_code_block_size",
        "get_num_info_nodes", "find_lifting_size", "get_code_block_num_info_bits",
        "get_num_code_blocks", "get_crc_len", "add_crc_len",
    }
    tree = ast.parse(utilities.read_text())
    functions = [node for node in tree.body if isinstance(node, ast.FunctionDef) and node.name in names]
    scope = dict(np=np, math=math, List=List, Tuple=Tuple)
    exec(compile(ast.Module(body=functions, type_ignores=[]), str(utilities), "exec"), scope)
    qm, rate = scope["get_mcs"](mcs, 1)
    if qm != 2:
        raise ValueError("This profile generator supports QPSK")
    bits = scope["get_tb_size"](
        mod_order=qm, code_rate=rate, dmrs_syms=pilots, num_prbs=rb,
        start_sym=first, num_symbols=symbols, num_layers=1,
    )
    if bits != 8 * size:
        raise ValueError(f"SDK computed TBS {bits // 8} bytes, scheduler requested {size}")
    bg = scope["get_base_graph"](bits, rate / 1024)
    z = scope["find_lifting_size"](bg, bits)
    crc = scope["get_crc_len"](bits)
    payload_with_crc = bits + crc
    kb, rows, nodes, edges = (22, 46, 68, 316) if bg == 1 else (10, 42, 52, 197)
    if not 2 * z <= payload_with_crc <= min(kb * z, scope["max_code_block_size"](bg)):
        raise ValueError("This profile generator needs a single code block")
    re_count = 12 * rb * (symbols - sum(pilots))
    return dict(RB=rb, MCS=mcs, QM=qm, RATE10=int(rate * 10), FILTER_IN=8 if rb >= 8 and rb % 4 == 0 else 4,
                BG=bg, F=12 * rb, CARRIER=3276, NS=14, NR=2, NP=6 * rb, A=bits, B=payload_with_crc,
                TBCRC=crc, CB=1, DATA=payload_with_crc, KP=payload_with_crc, K=kb * z, Z=z,
                W=(z + 31) // 32, KB=kb, M=rows, N=nodes, NNZ=edges, G=qm * re_count, RE=re_count)


def graph(sdk, profile):
    source = (sdk / "cuPHY/src/cuphy/error_correction/nrLDPC.cuh").read_text()
    bg, z = profile["BG"], profile["Z"]

    def integers(text):
        return [int(value) for value in re.findall(r"\b\d+\b", re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S))]

    def array(name):
        return integers(re.search(r"\b" + name + r"\[[^\]]+\]\s*=\s*\{(.*?)\};", source, re.S)[1])

    rows = array(f"bg{bg}_csr_row_array")
    cols = array(f"bg{bg}_csr_col_array")
    shifts_source = source[source.index(f"bg{bg}_shift_Z[NUM_Z_TABLES]"):]
    shifts = integers(re.search(r"\{\s*/\*\s*iLS = \d+, Z = " + str(z) + r"\s*\*/(.*?)\}", shifts_source, re.S)[1])
    if len(rows) != profile["M"] + 1 or not rows[-1] == len(cols) == len(shifts) == profile["NNZ"]:
        raise ValueError("Unexpected Aerial LDPC graph")
    edges = [list(zip(cols[lo:hi], shifts[lo:hi])) for lo, hi in zip(rows, rows[1:])]
    return np.asarray(rows + cols + shifts, dtype="<u4"), edges


def parity_expressions(edges, kb, lifting):
    odd = set()
    for row in edges[:4]:
        odd.symmetric_difference_update((col, shift) for col, shift in row if col >= kb)
    if len(odd) != 1 or next(iter(odd))[0] != kb:
        raise ValueError("Unexpected first Aerial parity column")
    _, first_shift = odd.pop()
    parity = {kb: {(row, -first_shift % lifting) for row in range(4)}}
    while len(parity) < 4:
        for row, edge in enumerate(edges[:4]):
            unresolved = [(col, shift) for col, shift in edge if col >= kb and col not in parity]
            if len(unresolved) != 1:
                continue
            col, shift = unresolved[0]
            expression = {(row, -shift % lifting)}
            for other, rotation in edge:
                if other in parity:
                    expression.symmetric_difference_update(
                        (source, (offset + rotation - shift) % lifting) for source, offset in parity[other]
                    )
            parity[col] = expression
            break
        else:
            raise ValueError("Cannot solve Aerial parity columns")
    for row, edges_in_row in enumerate(edges[4:], start=4):
        if (kb + row, 0) not in edges_in_row or any(col >= kb + 4 and col != kb + row for col, _ in edges_in_row):
            raise ValueError("Unexpected Aerial parity diagonal")
    return [sorted(parity[kb + i]) for i in range(4)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sdk", type=Path)
    parser.add_argument("output", type=Path)
    for name in ("rb", "mcs", "first", "symbols", "tb-bytes"):
        parser.add_argument("--" + name, type=int, required=True)
    parser.add_argument("--dmrs-mask", type=lambda value: int(value, 0), required=True)
    parser.add_argument("--coding-only", action="store_true", help="Skip PUSCH channel-estimator tables")
    args = parser.parse_args()
    if not (4 <= args.rb <= 273 and 0 <= args.mcs <= 28 and 0 <= args.first < 14
            and 0 < args.symbols <= 14 - args.first and args.tb_bytes > 0):
        parser.error("Invalid PUSCH allocation")
    active = ((1 << args.symbols) - 1) << args.first
    if not 0 < args.dmrs_mask < active or args.dmrs_mask & ~active:
        parser.error("DMRS mask must cover some of the allocated symbols")

    pilots = [(args.dmrs_mask >> symbol) & 1 for symbol in range(14)]
    p = coding_parameters(args.sdk, args.rb, args.mcs, args.first, args.symbols, pilots, args.tb_bytes)
    table, edges = graph(args.sdk, p)
    parity = parity_expressions(edges, p["KB"], p["Z"])
    width = max(map(len, parity))
    terms = [row + [(0, 0)] * (width - len(row)) for row in parity]
    p["P_WIDTH"] = width
    lines = ["#pragma once", f"#define AERIAL_PUSCH_FIRST_SYMBOL {args.first}",
             f"#define AERIAL_PUSCH_SYMBOL_COUNT {args.symbols}", f"#define AERIAL_PUSCH_DMRS_MASK {args.dmrs_mask}"]
    lines += [f"constexpr unsigned {key}={value};" for key, value in p.items()]
    lines += ["constexpr unsigned P_COUNT[4]={" + ",".join(str(len(row)) for row in parity) + "};"]
    for column, name in enumerate(("P_ROWS", "P_SHIFTS")):
        rows = ["{" + ",".join(str(term[column]) for term in row) + "}" for row in terms]
        lines.append(f"constexpr unsigned {name}[4][P_WIDTH]={{" + ",".join(rows) + "};")
    lines += ["constexpr float AMP_RX[2]={.707106781186547f,-.707106781186547f};",
              "constexpr float AMP_TX[2]={.70703125f,-.70703125f};"]
    args.output.mkdir()
    (args.output / "profile.h").write_text("\n".join(lines) + "\n")
    table.tofile(args.output / "table.bin")
    (args.output / "gold_lut.bin").write_bytes(gold_lut((p["G"] + 31) // 32))
    if not args.coding_only:
        import h5py

        with h5py.File(args.sdk / "testVectors/cuPhyChEstCoeffs.h5", "r") as coefficients:
            suffix = "" if p["FILTER_IN"] == 8 else "4"
            for key, file in (("WFreq", "wfreq"), ("ShiftSeq", "shift"), ("UnShiftSeq", "unshift")):
                values = coefficients[key + suffix][:]
                if values.dtype.fields:
                    values = np.stack((values["re"], values["im"]), axis=-1)[0]
                values.astype("<f4").tofile(args.output / (file + ".bin"))
    tag = "CODING_PROFILE" if args.coding_only else "PUSCH_PROFILE"
    print(f"{tag} rb={p['RB']} mcs={p['MCS']} tb_bytes={args.tb_bytes} bg={p['BG']} z={p['Z']} coded_bits={p['G']}")


if __name__ == "__main__":
    main()
