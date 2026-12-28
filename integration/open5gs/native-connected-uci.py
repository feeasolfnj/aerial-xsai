#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Generate and receive the native test cell's connected PUCCH IQ."""
import argparse
import re
import struct
from pathlib import Path

import numpy as np

from backend import Device, f0_reference_params, f0_table, pucch0
from control_reference import gold_reference
from polar import encode_segment
from uci import f2_params, f2_receive, short_reference_encode


def harq_bits(directory, sfn, slot, count, rnti):
    schedule = re.compile(
        rf"DL\s+(\d+)\.\s*(\d+), UL_ACK\s+{sfn}\.\s*{slot}\s+Scheduling ACK/NACK "
        r"in PUCCH \d+ with timing indicator \d+ DAI (\d+)"
    )
    gnb = (directory / "gnb.log").read_text(errors="replace")
    occasions = {int(dai): (int(frame), int(dl_slot)) for frame, dl_slot, dai in schedule.findall(gnb)}
    if set(occasions) != set(range(1, count + 1)):
        raise ValueError("Native NR MAC did not assign every HARQ position")
    bits = []
    for dai in range(1, count + 1):
        frame, dl_slot = occasions[dai]
        results = sorted(directory.glob(f"*-dl-{frame}-{dl_slot}/program.out"))
        if len(results) != 1:
            raise ValueError(f"Expected one simulated UE result for HARQ DAI {dai} at {frame}.{dl_slot}")
        dl = results[0].read_text()
        if not re.search(rf"^SCF_CONNECTED_DL_IQ sfn={frame} slot={dl_slot} rnti={rnti} ", dl, re.M):
            raise ValueError("Missing simulated UE result for a scheduled HARQ bit")
        decision = re.search(r"^SCF_CONNECTED_DL_UE_HARQ ([01])$", dl, re.M)
        if not decision:
            raise ValueError("Missing simulated UE HARQ decision")
        bits.append(1 - int(decision[1]))  # Format 2 carries ACK as one.
    return bits


def transmit(device, payload, grant):
    sfn, slot, start, rb, symbol, dmrs_id, rnti, data_id = grant
    starts, seeds, _ = f2_params(1, rb, slot, symbol, start, None, dmrs_id, rnti, data_id)
    symbols_per_rb = 8
    coded_bits = rb * symbols_per_rb * 2
    coded = (short_reference_encode(payload[0], coded_bits) if payload.shape[1] <= 11
             else encode_segment(device, payload, coded_bits)[1][0])
    scrambled = coded ^ np.array(gold_reference(seeds[0], coded.size), np.uint8)
    grid = np.empty((1, rb * 12), np.complex64)

    def qpsk(bits):
        pairs = np.asarray(bits, np.float32).reshape(-1, 2)
        return np.complex64(0.70703125) * ((1 - 2 * pairs[:, 0]) + 1j * (1 - 2 * pairs[:, 1]))

    dmrs = gold_reference(seeds[1], 8 * (starts[0] + rb))[8 * starts[0]:]
    grid[0, 1::3] = qpsk(dmrs)
    grid[0, np.arange(grid.shape[1]) % 3 != 1] = qpsk(scrambled)

    return fronthaul(grid, sfn, slot, start, rb, symbol)


def fronthaul(grid, sfn, slot, start, rb, symbol):
    # One uncompressed uplink IQ section in the same wire format as FronthaulIq.
    samples = np.column_stack((grid.real.ravel(), grid.imag.ravel()))
    iq = np.rint(samples * 16384).astype(">i2").tobytes()
    radio_time = (slot // 2 << 12) | (slot % 2 << 6) | symbol
    allocation = (start << 8) | rb
    header = struct.pack("!BBHHBBBBHI", 0x10, 0, 12 + len(iq), 0, 0, 0x80,
                         0x10, sfn & 255, radio_time, allocation)
    wire = header + iq
    received_header = struct.unpack_from("!BBHHBBBBHI", wire)
    if received_header != (0x10, 0, len(wire) - 4, 0, 0, 0x80, 0x10, sfn & 255, radio_time, allocation):
        raise ValueError("Invalid simulated PUCCH IQ packet")
    received = np.frombuffer(wire, ">i2", offset=len(header)).astype(np.float32) / 16384
    return (received[::2] + 1j * received[1::2]).reshape((1, 1, -1))


def report_format2(p):
    if not 1 <= p.rb <= 16 or not 1 <= p.harq <= 4 or p.sr not in (0, 1) or p.csi not in (0, 7, 10):
        raise ValueError("Unsupported connected Format 2 PUCCH allocation")
    ack = harq_bits(p.run, p.sfn, p.slot, p.harq, p.rnti)
    # This lab run exercises HARQ. SR is negative and CSI space is reserved
    # for the scheduled codeword length, with no CSI report sent to MAC.
    payload = np.array([ack + [0] * (p.sr + p.csi)], np.uint8)
    device = Device()
    try:
        iq = transmit(device, payload, (p.sfn, p.slot, p.start, p.rb, p.symbol, p.dmrs_id, p.rnti, p.data_id))
        result = f2_receive(device, iq, payload.shape[1], slot=p.slot, start_sym=p.symbol,
                            start_rb=p.start, dmrs_id=p.dmrs_id, rnti=p.rnti, data_id=p.data_id)
        if result["dtx"] or (payload.shape[1] > 11 and not result["status"][0, 0]):
            raise ValueError("Format 2 UCI failed its IQ detection or Polar CRC")
        np.testing.assert_array_equal(result["payload"], payload)
        value = sum(int(bit) << pos for pos, bit in enumerate(result["payload"][0, :p.harq]))
    finally:
        device.close()
    print(f"SCF_FH_IQ sfn={p.sfn} slot={p.slot} direction=ul packets=1")
    print(f"SCF_NATIVE_FORMAT2_HARQ {value}")


def report_format0(p):
    if p.harq not in (1, 2) or p.sr not in (0, 1) or p.rb != 1:
        raise ValueError("Unsupported connected Format 0 HARQ allocation")
    ack = harq_bits(p.run, p.sfn, p.slot, p.harq, p.rnti)
    bits = sum(int(bit) << pos for pos, bit in enumerate(ack))
    if p.harq == 1:
        offset = (0, 6)[bits]
    else:
        offset = (0, 9, 3, 6)[bits]
    base, phase = f0_table()
    groups, common = f0_reference_params(p.hopping_id, p.slot, p.symbol, 1)
    shift = (common[0] + p.cyclic_shift + offset) % 12
    iq = fronthaul((base[groups[0]] * phase[shift]).reshape(1, 12), p.sfn, p.slot, p.start, p.rb, p.symbol)
    device = Device()
    try:
        detected = pucch0(device, iq, p.hopping_id, p.slot, p.symbol, p.cyclic_shift, p.harq, bool(p.sr))
        if not detected["detected"] or detected["bad_confidence"] or detected["sr"] or detected["harq"] != ack:
            raise ValueError("Format 0 decoded HARQ differs from the PDSCH CRC decisions")
        value = sum(int(bit) << pos for pos, bit in enumerate(detected["harq"]))
    finally:
        device.close()
    print(f"SCF_FH_IQ sfn={p.sfn} slot={p.slot} direction=ul packets=1")
    print(f"SCF_NATIVE_FORMAT0_HARQ {value}")


def scheduling_request(p):
    if p.rb != 1:
        raise ValueError("The SR profile requires one PRB")
    base, phase = f0_table()
    groups, common = f0_reference_params(p.hopping_id, p.slot, p.symbol, 1, False, False)
    shift = (common[0] + p.cyclic_shift) % 12
    spectrum = (base[groups[0]] * phase[shift]).reshape((1, 12))
    iq = fronthaul(spectrum, p.sfn, p.slot, p.start, p.rb, p.symbol)
    device = Device()
    try:
        detected = pucch0(device, iq, p.hopping_id, p.slot, p.symbol, p.cyclic_shift, 0, True)
        quiet = pucch0(device, np.zeros_like(iq), p.hopping_id, p.slot, p.symbol, p.cyclic_shift, 0, True)
        if not detected["detected"] or not detected["sr"] or detected["bad_confidence"] or quiet["sr"]:
            raise ValueError("Format 0 SR detection or DTX control failed")
        peak = detected["peak"]
        noise = (float(detected["correlation"].sum()) - peak) / 11
        snr_db = 10 * np.log10(peak / max(noise, 1.e-10))
        cqi = min(254, max(0, round(128 + 2 * snr_db)))
    finally:
        device.close()
    print(f"SCF_FH_IQ sfn={p.sfn} slot={p.slot} direction=ul packets=1")
    print(f"SCF_NATIVE_FORMAT0_SR 1 {cqi}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="format", required=True)
    format2 = commands.add_parser("f2")
    format0 = commands.add_parser("f0")
    sr = commands.add_parser("sr")
    format2.add_argument("run", type=Path)
    format0.add_argument("run", type=Path)
    for item in (format2, format0, sr):
        for name in ("sfn", "slot", "rnti", "start", "rb", "symbol"):
            item.add_argument(name, type=int)
    for name in ("dmrs_id", "data_id", "harq", "sr", "csi"):
        format2.add_argument(name, type=int)
    for name in ("hopping_id", "cyclic_shift"):
        sr.add_argument(name, type=int)
        format0.add_argument(name, type=int)
    for name in ("harq", "sr"):
        format0.add_argument(name, type=int)
    p = parser.parse_args()
    if p.format == "f2":
        report_format2(p)
    elif p.format == "f0":
        report_format0(p)
    else:
        scheduling_request(p)


if __name__ == "__main__":
    main()
