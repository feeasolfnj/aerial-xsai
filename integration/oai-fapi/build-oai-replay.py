#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Relink an installed OAI nr_ulsim build with an isolated replay entry point."""
import argparse
import json
from pathlib import Path
import shlex
import subprocess


def replace_once(text, original, replacement):
    if text.count(original) != 1:
        raise ValueError(f'OAI nr_ulsim entry point changed: {original}')
    return text.replace(original, replacement, 1)


def build(oai, out, p7_object=None, pusch_uci=False, live_mac=False):
    out.mkdir(parents=True, exist_ok=True)
    build_dir = oai / 'build'
    database = json.loads((build_dir / 'compile_commands.json').read_text())
    source = oai / 'openair1/SIMULATION/NR_PHY/ulsim.c'
    cmd = next(entry for entry in database if Path(entry['file']).resolve() == source)
    root = Path(__file__).resolve().parent
    hooked = out / 'ulsim-replay.c'
    code = source.read_text()
    code = replace_once(code, 'int main(int argc, char *argv[])', '#include "mac-replay.inc"\n\nint main(int argc, char *argv[])')
    code = replace_once(code, '  fix_scc(scc,ssb_bitmap);', '  fix_scc(scc,ssb_bitmap);\n  replay_cell(scc);')
    code = replace_once(code, '  rnti_t rnti = 0x1234;', '  rnti_t rnti = REPLAY_RNTI;')
    line = '  nr_mac_add_test_ue(RC.nrmac[0], rnti, secondaryCellGroup);'
    code = replace_once(code, line, '  replay_ue(secondaryCellGroup);\n' + line
                        + '\n  if (getenv("XSAI_FAPI_CAPTURE"))\n    return xsai_fapi_replay(gNB->if_inst, frame, slot);')
    if live_mac:
        code = replace_once(code, 'int main(int argc, char *argv[])',
                            '#include "live-mac.inc"\n\nint main(int argc, char *argv[])')
        code = replace_once(code, '  replay_cell(scc);', '  replay_cell(scc);\n  live_cell(scc);')
        code = replace_once(code, line, '  live_ue(secondaryCellGroup);\n' + line
                            + '\n  return xsai_live_mac(gNB->if_inst, getenv("XSAI_OAI_SOCKET"));')
    if p7_object:
        code = replace_once(code, 'int main(int argc, char *argv[])',
                            '#include "pucch-mac-replay.inc"\n#include "prach-mac-replay.inc"\n\nint main(int argc, char *argv[])')
        code = replace_once(code, line, line + '\n  if (getenv("XSAI_FAPI_PUCCH_WIRE"))\n'
                            '    return xsai_pucch_mac_replay(gNB->if_inst, getenv("XSAI_FAPI_PUCCH_WIRE"));\n'
                            '  if (getenv("XSAI_FAPI_PRACH_WIRE"))\n'
                            '    return xsai_prach_mac_replay(gNB->if_inst, getenv("XSAI_FAPI_PRACH_WIRE"));')
    if pusch_uci:
        code = replace_once(code, 'int main(int argc, char *argv[])',
                            '#include "pusch-mac-replay.inc"\n\nint main(int argc, char *argv[])')
        code = replace_once(code, line, line + '\n  if (getenv("XSAI_FAPI_PUSCH_RESULT"))\n'
                            '    return xsai_pusch_mac_replay(gNB->if_inst);')
    hooked.write_text(code)

    obj = out / 'ulsim-replay.o'
    compile_args = shlex.split(cmd['command'])
    output = compile_args.index('-o') + 1
    old_obj = compile_args[output]
    compile_args[output] = str(obj)
    compile_args[compile_args.index(str(source))] = str(hooked)
    compile_args.extend(['-I', str(root)])
    if p7_object:
        compile_args.extend(['-I', str(oai / 'nfapi/open-nFAPI/fapi/inc')])
    subprocess.run(compile_args, cwd=cmd['directory'], check=True)

    link_args = shlex.split((build_dir/'CMakeFiles/nr_ulsim.dir/link.txt').read_text())
    link_args[link_args.index(old_obj)] = str(obj)
    if pusch_uci:
        overrides = build_pusch_uci(oai, out, root, database)
        at = link_args.index(str(obj)) + 1
        link_args[at:at] = list(map(str, overrides))
    if p7_object:
        link_args.insert(link_args.index(str(obj)) + 1, str(p7_object))
        link_args.append('-Wl,--gc-sections,--wrap=nr_initiate_ra_proc')
    binary = out/'oai-xsai-fapi-replay'
    link_args[link_args.index('-o')+1] = str(binary)
    link_args.append('-Wl,--wrap=nr_rx_sdu')
    if live_mac:
        link_args.append('-Wl,--wrap=nr_mac_rlc_status_ind,--wrap=nr_mac_rlc_data_req,--wrap=nr_mac_rlc_data_ind')
    subprocess.run(link_args, cwd=build_dir, check=True)
    (out/'build-commands.txt').write_text(shlex.join(compile_args)+'\n'+shlex.join(link_args)+'\n')


def build_pusch_uci(oai, out, root, database):
    interface = oai / 'openair2/NR_PHY_INTERFACE/NR_IF_Module.c'
    scheduler = oai / 'openair2/LAYER2/NR_MAC_gNB/gNB_scheduler_uci.c'
    declaration = ('void xsai_handle_nr_uci_pusch(module_id_t, frame_t, slot_t, '
                   'const nfapi_nr_uci_pusch_pdu_t *);')
    interface_code = replace_once(interface.read_text(),
                                  'static void handle_nr_uci(NR_UL_IND_t *UL_info)',
                                  declaration + '\n\nstatic void handle_nr_uci(NR_UL_IND_t *UL_info)')
    interface_code = replace_once(
        interface_code,
        '        LOG_E(MAC, "%s(): unhandled NFAPI_NR_UCI_PUSCH_PDU_TYPE\\n", __func__);',
        '        xsai_handle_nr_uci_pusch(mod_id, frame, slot, &uci_list[i].pusch_pdu);')
    sources = ((interface, interface_code),
               (scheduler, scheduler.read_text() + '\n#include "pusch-mac-handler.inc"\n'))
    objects = []
    for source, code in sources:
        entry = next(item for item in database if Path(item['file']).resolve() == source)
        generated = out / source.name
        generated.write_text(code)
        obj = out / (source.stem + '.o')
        args = shlex.split(entry['command'])
        args[args.index('-o') + 1] = str(obj)
        args[args.index(str(source))] = str(generated)
        args.extend(['-I', str(source.parent), '-I', str(root)])
        subprocess.run(args, cwd=entry['directory'], check=True)
        objects.append(obj)
    return objects


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('oai', type=Path, help='OAI source and existing build/ configured for nr_ulsim')
    parser.add_argument('out', type=Path)
    parser.add_argument('--p7-object', type=Path, help='OAI P7 codec object for optional PUCCH and PRACH replay')
    parser.add_argument('--pusch-uci', action='store_true', help='enable the PUSCH UCI MAC handler in this replay')
    parser.add_argument('--live-mac', action='store_true')
    args = parser.parse_args()
    if args.pusch_uci and not args.p7_object:
        parser.error('--pusch-uci requires --p7-object')
    build(args.oai.resolve(), args.out.resolve(), args.p7_object.resolve() if args.p7_object else None,
          args.pusch_uci, args.live_mac)
