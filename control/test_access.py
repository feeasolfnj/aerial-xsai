#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Offline single-cell SSB acquisition followed by a short PRACH occasion."""
import sys
import struct
from pathlib import Path

import numpy as np

from backend import Device, prach
from control_reference import gold_reference
from downlink import PBCH_MAP, dl_params, ssb, ssb_plan
from test_downlink import seq127

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'integration' / 'cuphy-prach-rx'))
from gen_tables import read_tables

PSS = seq127([0, 1, 1, 0, 1, 1, 1], 4)
SSS0 = seq127([1, 0, 0, 0, 0, 0, 0], 4)
SSS1 = seq127([1, 0, 0, 0, 0, 0, 0], 1)
TONES = np.arange(127)


def pss(nid2):
    return 1 - 2 * PSS[(TONES + 43 * nid2) % 127]


def sss(nid1, nid2):
    return ((1 - 2 * SSS0[(TONES + 15 * (nid1 // 112) + 5 * nid2) % 127])
            * (1 - 2 * SSS1[(TONES + nid1 % 112) % 127]))


def pack(bits):
    value = 0
    for bit in bits:
        value = (value << 1) | int(bit)
    return value


def decode_polar(llr):
    cfg, place = dl_params(32, 864)
    mother = np.zeros(cfg.N, dtype=np.float32)
    np.add.at(mother, cfg.mapping, llr)
    result = np.zeros(cfg.K, dtype=np.uint8)

    def visit(row, start):
        if len(row) == 1:
            index = int(place[start])
            bit = int(index != 0xffffffff and row[0] < 0)
            if index != 0xffffffff:
                result[index] = bit
            return np.array([bit], dtype=np.uint8)
        a, b = np.split(row, 2)
        left = visit(np.where((a < 0) != (b < 0), -1, 1) * np.minimum(abs(a), abs(b)), start)
        right = visit(b + np.where(left, -a, a), start + len(a))
        return np.concatenate((left ^ right, right))

    visit(mother, 0)
    word = pack(result)
    poly = 0x1b2b117
    while word.bit_length() > 24:
        word ^= poly << (word.bit_length() - 25)
    return None if word else result[:32]


def acquire(grid):
    windows = np.lib.stride_tricks.sliding_window_view(grid, 127, axis=1)
    corr = abs(windows[:11] @ np.array([pss(i) for i in range(3)]).T)
    t0, offset, nid2 = np.unravel_index(corr.argmax(), corr.shape)
    if corr[t0, offset, nid2] < 10 or offset < 56 or offset + 184 > grid.shape[1]:
        return None
    f0 = offset - 56
    nid1 = int(np.argmax(abs(np.array([sss(i, nid2) for i in range(336)])
                             @ grid[t0 + 2, offset:offset + 127])))
    nid = 3 * nid1 + nid2
    plan = ssb_plan(grid.shape[1], f0, t0, nid)
    flat = grid.ravel()
    pilots = np.array([flat[pos] for pos, row, *_ in plan if row])
    samples = np.array([flat[pos] for pos, row, *_ in plan if not row])

    def pilot(issb):
        seed = (1 << 11) * (issb + 1) * ((nid >> 2) + 1) + (1 << 6) * (issb + 1) + (nid & 3)
        chips = 1 - 2 * np.asarray(gold_reference(seed, 288), dtype=np.int16)
        return (chips[0::2] + 1j * chips[1::2]) / np.sqrt(2)

    channels = [np.vdot(pilot(i), pilots) / len(pilots) for i in range(8)]
    issb = int(np.argmax(np.abs(channels)))
    block, half = issb % 4, issb // 4
    points = samples * channels[issb].conjugate()
    llr = np.column_stack((points.real, points.imag)).ravel()
    sequence = np.asarray(gold_reference(nid, 864 * (block + 1)), dtype=np.int16)
    bits = decode_polar(llr * (1 - 2 * sequence[864 * block:]))
    if bits is None:
        return None
    mask = 0x01000041
    def undo_interleave(payload):
        return sum(int(bit) << (31 - PBCH_MAP[i]) for i, bit in enumerate(payload))
    scrambled = undo_interleave(bits)
    v = (scrambled >> 5) & 3
    sequence = gold_reference(nid, (v + 1) * 29)
    clear = bits.copy()
    cursor = v * 29
    for i in range(32):
        if not ((mask >> i) & 1):
            clear[i] ^= sequence[cursor]
            cursor += 1
    word = undo_interleave(clear)
    return nid, t0, f0, block, half, (word >> 4) & 15, word >> 8


def main():
    import os
    sdk = Path(os.environ['AERIAL_SDK'])
    device = Device()
    try:
        grid = np.zeros((14, 288), dtype=np.complex64)
        assert acquire(grid) is None
        mib = 0x431295
        tx = ssb(device, mib, grid, sfn=45, nhf=1, block=2, lmax=4, kssb=0,
                 nid=41, f0=24, t0=2)['grid']
        # Use a common flat channel and an actual OFDM IFFT/FFT roundtrip.
        wave = np.fft.ifft(tx, n=512, axis=1) * (.69 + .23j)
        rx = np.fft.fft(wave, axis=1)[:, :288].astype(np.complex64)
        acquired = acquire(rx)
        assert acquired == (41, 2, 24, 2, 1, 13, mib), acquired
        print(f'XSAI_SSB_ACQUIRED pci={acquired[0]} ssb={acquired[3]} half={acquired[4]} '
              f'sfn_lsb={acquired[5]} mib=0x{acquired[6]:06x}', flush=True)

        # PRACH occasion and root are preconfigured for this offline case.
        tables = read_tables(sdk)
        length, fft, preamble = 139, 256, 17
        ncs = tables['NCS_15kplus'][7]
        roots = tables['logIdx2u_139']
        zones = length // ncs
        tones = np.arange(length)
        refs = np.array([np.fft.fft(np.exp(-1j * np.pi * u * tones * (tones + 1) / length))
                         / np.sqrt(length) for u in roots[:(63 // zones + 1)]], np.complex64)
        seq = refs[preamble // zones] * np.exp(2j * np.pi * tones * ((preamble % zones) * ncs / length - 2 / fft))
        iq = np.zeros((2, 2, 144), dtype=np.complex64)
        iq[:, :, 2:141] = np.array([.72 + .11j, .58 - .14j])[:, None, None] * seq
        result = prach(device, iq, refs, ncs, 2, 30000)
        assert result['preambles'] == [preamble], result['preambles']
        assert prach(device, np.zeros_like(iq), refs, ncs, 2, 30000)['preambles'] == []
        if destination := os.getenv('AERIAL_XSAI_ACCESS_RACH_P7'):
            # OAI P7 represents one detected preamble as an entire PDU.
            delay = result['delays_seconds'][0]
            power = result['powers'][0]
            ta = round(delay / (16 * 64 / (480000 * 4096) / 2))
            rssi = max(0, min(254, round(128 + 20 * np.log10(result['rssi']))))
            encoded_power = round(140000 + 10000 * np.log10(power))
            start_symbol, slot, frequency = 2, 5, 0
            body = struct.pack('>HHBHBBBBBBBHI', 45, slot, 1, int(acquired[0]), start_symbol, slot,
                               frequency, rssi, 255, 1, result['preambles'][0], ta, encoded_power)
            Path(destination).write_bytes(body)
        print(f'XSAI_SSB_PRACH_PASS pci={acquired[0]} preamble={preamble} '
              f'delay_us={result["delays_seconds"][0] * 1e6:.4f}', flush=True)
    finally:
        device.close()


if __name__ == '__main__':
    main()
