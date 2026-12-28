#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Extract the format, root, cyclic-shift and threshold tables from Aerial."""
import argparse
from pathlib import Path
import re


def read_tables(aerial_sdk):
    source = (aerial_sdk / 'cuPHY/src/cuphy_channels/prach_rx.cpp').read_text()

    def initializer(name):
        return re.search(r'\b' + name + r'\s*(?:\[[^\]]*\])+\s*=\s*\{(.*?)\};', source, re.S)[1]

    tables = {}
    for name in ('FR1FDD', 'FR1TDD', 'FR2'):
        formats = re.findall(r'\w+', initializer(f'table_prachCfg_{name}'))
        if len(formats) != 256:
            raise ValueError(f'Unexpected PRACH {name} table length')
        tables[name] = [{'ZERO': 1, 'B4': 2}.get(item, 0) for item in formats]
    for name, size in (('logIdx2u_139', 138), ('logIdx2u_839', 838), ('NCS_1p25k', 16), ('NCS_15kplus', 16)):
        tables[name] = [int(item) for item in re.findall(r'\d+', initializer('table_' + name))]
        if len(tables[name]) != size:
            raise ValueError(f'Unexpected PRACH {name} table length')
    tables['threshold'] = [float(item) for item in re.findall(r'\d+\.\d+', initializer('thr0'))]
    if len(tables['threshold']) != 24:
        raise ValueError('Unexpected PRACH threshold table length')
    return tables


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('aerial_sdk', type=Path)
    parser.add_argument('header', type=Path)
    args = parser.parse_args()
    with args.header.open('w') as header:
        print('#pragma once\nnamespace prach_tables {', file=header)
        for name, values in read_tables(args.aerial_sdk).items():
            datatype = 'float' if name == 'threshold' else 'unsigned'
            print(f'inline constexpr {datatype} {name}[] = {{' + ','.join(map(str, values)) + '};', file=header)
        print('}', file=header)


if __name__ == '__main__':
    main()
