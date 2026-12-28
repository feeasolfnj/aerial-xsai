# SPDX-License-Identifier: Apache-2.0
"""Generate independent 4 RB UCI plus UL-SCH replay inputs from a known LDPC codeword."""
import argparse
import os
from pathlib import Path
import struct
import sys

import numpy as np

F, NS, Z, RE, QM = 48, 14, 26, 528, 2


def take(pools, count):
    positions = []
    for i, pool in enumerate(pools):
        n = min(count, len(pool))
        if n:
            positions.extend(i * F + pool[j] for j in range(0, n * (len(pool) // n), len(pool) // n))
        count -= n
    assert count == 0
    return np.array(positions, dtype=np.int64)


def place(ack, reserved, csi1, csi2):
    tones = [list(range(F)) for _ in range(RE // F)]
    r = take(tones, reserved)
    def pools_without(*groups):
        avoid = set(np.concatenate(groups))
        return [[t for t in row if f * F + t not in avoid] for f, row in enumerate(tones)]
    reserved_positions = set(r)
    h = take([[t for t in row if f * F + t in reserved_positions] for f, row in enumerate(tones)], ack)
    a = take(pools_without(r), csi1)
    b = take(pools_without(a), csi2)
    consumed = set(a) | set(b)
    d = np.asarray([x for x in range(RE) if x not in consumed])
    return h, a, b, d


def rate_match(code, length):
    # BG2/Zc26 RV0. Remove the first two columns and the 52 filler bits.
    unpadded = np.unpackbits(code.view(np.uint8), bitorder="little").reshape(52, 32)[:, :Z].flatten()
    circular = np.concatenate((unpadded[2 * Z:208], unpadded[260:]))
    return np.resize(circular, length).reshape(2, -1).T.copy().flatten()


def pack(bits):
    return sum(int(bit) << i for i, bit in enumerate(bits))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("pusch_assets", type=Path)
    ap.add_argument("control_assets", type=Path)
    ap.add_argument("output", type=Path)
    args = ap.parse_args()
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "control"))
    os.environ["AERIAL_XSAI_CONTROL_ROOT"] = str(args.control_assets.resolve().parent)
    from control_reference import gold_reference
    from polar import encode_reference, polar_config
    from uci import short_reference_encode

    code = np.fromfile(args.pusch_assets / "reference-code.bin", "<u4")
    tb = (args.pusch_assets / "reference-payload.bin").read_bytes()
    code_check = np.fromfile(args.pusch_assets / "reference-rm.bin", np.uint8)
    np.testing.assert_array_equal(rate_match(code, RE * QM), code_check)
    scrambling = np.asarray(gold_reference(1234 << 15, RE * QM), np.uint8)
    payload_csi1 = [1, 0, 1, 1, 0, 1, 0, 0, 1, 1, 0, 1]
    payload_csi2 = [1, 0, 1, 1, 0, 1, 0, 0, 1, 0, 0, 1, 1, 1, 0, 0]
    more_csi2 = payload_csi2 + [0, 1, 1, 0, 1, 0, 0, 1]
    # RE counts follow the independent MATLAB allocation equations for this grid.
    cases = (
        ("simplex-rm", 10, [1], [0, 1, 0, 1, 1], [], (5, 9, 12, 0), False, True, 0),
        ("dynamic", 11, [1, 0], payload_csi1, payload_csi2, (9, 9, 42, 51), False, True, 1),
        ("bad-csi1", 12, [0, 1], payload_csi1, payload_csi2, (9, 9, 42, 51), True, True, 1),
        ("uci-only", 13, [1, 0], payload_csi1, [], (11, 11, 517, 0), False, False, 0),
        ("multi-csi2", 14, [1, 0], payload_csi1, more_csi2, (9, 9, 42, 80), False, True, 2),
        ("uci-only-multi", 15, [0, 1], payload_csi1, more_csi2, (11, 11, 54, 474), False, False, 2),
    )
    for name, slot, ack, csi1, csi2, lengths, corrupt, has_data, reports in cases:
        h, a, b, d = place(*lengths)
        bits = np.zeros((RE, QM), dtype=np.uint8)
        if has_data:
            bits[d] = rate_match(code, len(d) * QM).reshape(-1, QM)
        for payload, rows, bad in ((csi1, a, corrupt), (csi2, b, False), (ack, h, False)):
            if not payload:
                continue
            n = len(rows) * QM
            if len(payload) <= 11:
                coded = short_reference_encode(payload, n)
            else:
                _, coded = encode_reference(polar_config(len(payload), n), payload, corrupt_crc=bad)
            bits[rows] = coded.reshape(-1, QM)
        bits ^= scrambling.reshape(-1, QM)
        if len(ack) == 1:
            bits[h, 1] = bits[h, 0]  # y repeats the scrambled first bit
        pilots = np.asarray(gold_reference(((1 << 17) * (14 * slot + 3) * 83 + 82) % (1 << 31), F))
        pilot_qam = 1 - 2 * pilots.astype(float)
        qam = (1 - 2 * bits.astype(float)) / np.sqrt(2)
        grid = np.zeros((NS, F), np.complex64)
        grid[2, ::2] = pilot_qam[::2] + 1j * pilot_qam[1::2]
        grid[3:] = (qam[:, 0] + 1j * qam[:, 1]).reshape(-1, F)
        iq = np.empty((2, NS, F, 2), "<f2")
        for rx, gain in enumerate((.82 + .13j, .70 - .23j)):
            iq[rx, ..., 0] = (grid * gain).real
            iq[rx, ..., 1] = (grid * gain).imag
        case = args.output / name
        case.mkdir(parents=True, exist_ok=False)
        iq.tofile(case / "iq.bin")
        (case / "payload.bin").write_bytes(tb)
        (case / "schedule.bin").write_bytes(struct.pack("<9I", slot, len(ack), len(csi1), len(csi2), 3, 1, 0, 0, corrupt))
        (case / "uci-config.bin").write_bytes(struct.pack("<8I", slot, len(ack), len(csi1), bool(csi2), 3, 1, 0, 0))
        (case / "uci-options.bin").write_bytes(struct.pack("<2I", has_data, reports))
        (case / "uci.bin").write_bytes(struct.pack("<3I", pack(ack), pack(csi1), pack(csi2)))
        print(f"{name} slot={slot} ack={len(ack)} csi1={len(csi1)} csi2={len(csi2)} sch_bits={len(d) * QM if has_data else 0} reports={reports}")


if __name__ == "__main__":
    main()
