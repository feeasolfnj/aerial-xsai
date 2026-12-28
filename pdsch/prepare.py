#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Generate the fixed PDSCH test vectors with a GF(2) and scalar Gold reference."""
import argparse
import re
import sys
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
sys.path.insert(0, str(ROOT / 'control'))
from control_reference import gold_reference
from prepare_gold import gold_lut

Z, KB, ROWS, N = 352, 22, 46, 68
K_PRIME, E = 7464, 13800
PAYLOAD_BYTES = 1857


def graph(source):
    text = re.sub(r'//[^\n]*', '', source.read_text())

    def integers(initializer):
        return [int(s) for s in re.findall(r'\b\d+\b', re.sub(r'/\*.*?\*/', '', initializer, flags=re.S))]

    def array(name):
        return integers(re.search(r'\b' + name + r'\[[^\]]+\]\s*=\s*\{(.*?)\};', text, re.S)[1])

    row = array('bg1_csr_row_array')
    col = array('bg1_csr_col_array')
    shift = integers(re.search(r'\{\s*/\*\s*iLS = \d+, Z = 352\s*\*/(.*?)\}', text, re.S)[1])
    if len(row) != ROWS + 1 or row[-1] != 316 or len(col) != 316 or len(shift) != 316:
        raise ValueError('Unexpected Aerial BG1/Z352 graph')
    edges = [list(zip(col[row[r]:row[r + 1]], shift[row[r]:row[r + 1]])) for r in range(ROWS)]
    return np.asarray(row + col + shift, dtype='<u4'), edges


def append_crc(bits, polynomial):
    reg = 0
    for bit in bits:
        feedback = (reg >> 23) ^ int(bit)
        reg = ((reg << 1) & 0xffffff) ^ (polynomial if feedback else 0)
    return np.concatenate((bits, np.array([(reg >> j) & 1 for j in range(23, -1, -1)], np.uint8)))


def encode(edges, blocks):
    cases = [[sum(int(bit) << i for i, bit in enumerate(node)) for node in block.reshape(KB, Z)] for block in blocks]
    size = 4 * Z
    matrix = []
    for row in edges[:4]:
        for t in range(Z):
            lhs, rhs = 0, 0
            for column, shift in row:
                position = (t + shift) % Z
                if column < KB:
                    for index, cb in enumerate(cases):
                        rhs ^= ((cb[column] >> position) & 1) << index
                else:
                    lhs ^= 1 << ((column - KB) * Z + position)
            matrix.append(lhs | (rhs << size))
    for column in range(size):
        pivot = next(i for i in range(column, size) if (matrix[i] >> column) & 1)
        matrix[pivot], matrix[column] = matrix[column], matrix[pivot]
        for i in range(size):
            if i != column and (matrix[i] >> column) & 1:
                matrix[i] ^= matrix[column]

    result = []
    for index, cb in enumerate(cases):
        code = cb + [0] * ROWS
        for i, row in enumerate(matrix):
            code[KB + i // Z] |= ((row >> (size + index)) & 1) << (i % Z)
        for r, row in enumerate(edges[4:], start=4):
            diagonal = KB + r
            if (diagonal, 0) not in row or any(c >= KB + 4 and c != diagonal for c, _ in row):
                raise ValueError('Unexpected BG1 parity diagonal')
            for t in range(Z):
                parity = sum((code[c] >> ((t + s) % Z)) & 1 for c, s in row if c != diagonal) % 2
                code[diagonal] |= parity << t
        if any(sum((code[c] >> ((t + s) % Z)) & 1 for c, s in row) % 2 for row in edges for t in range(Z)):
            raise ValueError('Generated PDSCH code violates its parity check')
        result.append([(value >> t) & 1 for value in code for t in range(Z)])
    return np.asarray(result, dtype=np.uint8).reshape(len(cases), N * Z)


def emit(directory, edges, profile):
    name, seed, slot, start, dmrs, dmrs_id, scid, rnti, data_id, beta_data, beta_dmrs, dtype = profile
    output = directory / name
    output.mkdir(parents=True, exist_ok=True)
    payload = np.random.default_rng(seed).integers(0, 256, PAYLOAD_BYTES, dtype=np.uint8)
    payload.tofile(output / 'payload.bin')
    tb = append_crc(np.unpackbits(payload, bitorder='big'), 0x864cfb)
    cb = [np.pad(append_crc(part, 0x800063), (0, KB * Z - K_PRIME)) for part in tb.reshape(2, -1)]
    code = encode(edges, cb)
    circular = np.concatenate((code[:, 2 * Z:K_PRIME], code[:, KB * Z:]), axis=1)
    selected = circular[:, np.arange(E) % circular.shape[1]].reshape(2, 4, E // 4).transpose(0, 2, 1).reshape(-1)
    scrambling = np.asarray(gold_reference((rnti << 15) + data_id, selected.size), dtype=np.uint8)
    qam = (selected ^ scrambling).reshape(-1, 4).astype(np.float32)
    levels = np.array([.316227766, .948683298], np.float32)
    symbols = np.column_stack(((1 - 2 * qam[:, 0]) * levels[qam[:, 2].astype(int)],
                               (1 - 2 * qam[:, 1]) * levels[qam[:, 3].astype(int)])) * np.float32(beta_data)
    grid = np.empty((14, 1272, 2), np.float32)
    grid[:] = [.25, -.125]
    data = np.zeros(grid.shape[:2], dtype=bool)
    data[start:start + 13, :600] = True
    data[list(dmrs), :600:2] = False
    grid[data] = symbols
    for symbol in dmrs:
        init = ((1 << 17) * (14 * slot + symbol + 1) * (2 * dmrs_id + 1) + 2 * dmrs_id + scid) & 0x7fffffff
        sequence = np.asarray(gold_reference(init, 600), dtype=np.float32).reshape(300, 2)
        grid[symbol, :600:2] = (1 - 2 * sequence) * (np.float32(.707106781186547) * np.float32(beta_dmrs))
    grid.astype(dtype).tofile(output / 'grid.bin')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('aerial_sdk', type=Path)
    parser.add_argument('destination', type=Path)
    args = parser.parse_args()
    table, edges = graph(args.aerial_sdk / 'cuPHY/src/cuphy/error_correction/nrLDPC.cuh')
    tables = args.destination / 'tables'
    tables.mkdir(parents=True, exist_ok=True)
    table.tofile(tables / 'table.bin')
    (tables / 'gold_lut.bin').write_bytes(gold_lut((2 * E + 31) // 32))
    profiles = [
        ('pdsch32', 2026112504, 0, 0, (2, 7, 11), 41, 0, 1234, 41, 1., 1., '<f4'),
        ('pdsch16', 2026112505, 5, 1, (3, 8, 12), 123, 1, 4321, 17, .8, 1.25, '<f2'),
    ]
    for profile in profiles:
        emit(args.destination / 'fixtures', edges, profile)


if __name__ == '__main__':
    main()
