#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Generate C++ arrays from the Aerial tables extracted by control/prepare.py."""
import json
from pathlib import Path
import sys


def main():
    assets, header = map(Path, sys.argv[1:])
    polar = json.loads((assets / 'polar_tables.json').read_text())
    patterns = json.loads((assets / 'f3_patterns.json').read_text())
    with header.open('w') as out:
        print('#pragma once\nnamespace pucch_tables {', file=out)
        for width, values in polar['rel'].items():
            print(f'inline constexpr unsigned rel{width}[] = {{' + ','.join(map(str, values)) + '};', file=out)
        print('inline constexpr const unsigned *reliability[] = {rel32,rel64,rel128,rel256,rel512,rel1024};', file=out)
        for name, columns in (('forward', 4), ('backward', 4)):
            rows = polar[name]
            if len(rows) != columns or any(len(row) < 32 for row in rows):
                raise ValueError(f'Bad {name} Polar shortening/puncturing table')
            print(f'inline constexpr int {name}[{columns}][32] = {{', file=out)
            for row in rows:
                print('{' + ','.join(map(str, row[:32])) + '},', file=out)
            print('};', file=out)
        for extra in (False, True):
            name = 'f3_extra' if extra else 'f3_default'
            masks = []
            for symbols in range(4, 15):
                key = str(symbols) + ('_add' if extra else '')
                masks.append(sum(1 << k for k in patterns.get(key, {'dmrs': []})['dmrs']))
            print(f'inline constexpr unsigned {name}[] = {{' + ','.join(map(str, masks)) + '};', file=out)
        print('}', file=out)


if __name__ == '__main__':
    main()
