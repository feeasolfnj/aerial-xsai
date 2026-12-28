# SPDX-License-Identifier: Apache-2.0
"""Generate packed NR Gold sequence lookup words for the Aerial kernels."""
import struct


def gold_lut(words):
    # Aerial 26-2 gen_crc_LUTs.cpp uses a 1600-bit skip for both sequences.
    # For the second LFSR its table stores powers of x modulo x^31+x^3+x^2+x+1.
    x1, power = 1, 1
    mask = (1 << 31) - 1

    def advance():
        nonlocal x1, power
        bit = x1 & 1
        x1 = (x1 >> 1) | (((x1 ^ (x1 >> 3)) & 1) << 30)
        power = ((power << 1) & mask) ^ (15 if power & (1 << 30) else 0)
        return bit

    for _ in range(1600):
        advance()
    table = bytearray()
    for _ in range(words):
        word_power = power
        word = sum(advance() << bit for bit in range(32))
        table.extend(struct.pack("<II", word, word_power))
    return table
