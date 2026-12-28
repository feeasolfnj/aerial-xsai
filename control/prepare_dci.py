#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Generate the fixed SCF offline link DL-Polar tables from the Aerial SDK."""
from pathlib import Path
import hashlib
import sys

from downlink import dl_params, pdcch_plan
from prepare import initializer, table


def main():
    sdk, output = map(Path, sys.argv[1:])
    cuphy = sdk / 'cuPHY/src/cuphy'
    types = cuphy / 'comp_cwTreeTypes/comp_cwTreeTypes.cu'
    encoder = cuphy / 'polar_encoder/polar_encoder.cu'
    src = types.read_text()
    tables = {
        'rel': {'512': initializer(src, 'POLAR_REL_SEQ_IDXS_512')},
        'forward': initializer(src, 'POLAR_REL_SEQ_FORBID_IDXS_FWD'),
        'dl_interleave': initializer(encoder.read_text(), 'POLAR_ENC_INFO_BIT_INTERLEAVER_IDX'),
    }
    config, place = dl_params(41, 432, tables)
    broadcast, broadcast_place = dl_params(32, 864, tables)
    assert config.N == 512 and config.K == 65
    assert sorted(int(x) for x in place if x != 0xffffffff) == list(range(65))

    def array(name, values):
        rows = []
        for line in range(0, len(values), 12):
            rows.append('    ' + ', '.join(
                'UINT32_MAX' if x == 0xffffffff else str(int(x)) for x in values[line:line + 12]))
        return f'inline constexpr std::array<uint32_t, {len(values)}> {name}{{\n' + ',\n'.join(rows) + '\n};\n'

    candidates = [
        array(f'candidate{cce}', [v for entry in pdcch_plan(50, list(range(8)), 0, 0, 1, 4, cce) for v in entry])
        for cce in (0, 4)
    ]
    f0 = cuphy / 'pucch_F0_receiver/pucch_F0_receiver.cu'
    source = f0.read_text()
    base = table(source, 'rBase').astype('<c8').view('<u4').ravel()
    phase = table(source, 'csPhaseRamp').astype('<c8').view('<u4').ravel()
    output.write_text('#pragma once\n#include <array>\n#include <cstdint>\n'
                      'namespace aerial::offline::dci_tables {\n'
                      + array('place', place) + array('mapping', config.mapping) + ''.join(candidates)
                      + array('pbch_place', broadcast_place) + array('pbch_mapping', broadcast.mapping)
                      + array('pucch_base', base) + array('pucch_phase', phase) + '}\n')
    for source in (types, encoder, f0):
        print(f'{hashlib.sha256(source.read_bytes()).hexdigest()}  {source}')


if __name__ == '__main__':
    main()
