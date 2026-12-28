#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Extract SCF message and external TB buffers from the closed-loop mailbox."""
import struct
import sys
from pathlib import Path


def records(payload, direction):
    count, = struct.unpack_from('<I', payload)
    offset = 4
    for _ in range(count):
        control, data = struct.unpack_from('<II', payload, offset)
        start = offset + 8
        offset = start + control + data
        if offset > len(payload) or control < 8:
            raise ValueError('Invalid SCF message extent')
        yield struct.pack('<BII', direction, control, data) + payload[start:offset]
    if offset != len(payload):
        raise ValueError('Trailing bytes in SCF message batch')


def main():
    mailbox, destination = map(Path, sys.argv[1:])
    count = len(list(mailbox.glob('du-*.bin')))
    if not count:
        raise ValueError('No closed-loop messages found')
    with destination.open('xb') as stream:
        for i in range(count):
            du = (mailbox / f'du-{i}.bin').read_bytes()
            ue = (mailbox / f'ue-{i}.bin').read_bytes()
            kind, _, _ = struct.unpack_from('<III', du)
            if kind in (0, 3):
                stream.writelines(records(du[12:], 1))
            if kind == 0:
                stream.writelines(records(ue, 0))


if __name__ == '__main__':
    main()
