#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
source "$here/../../scripts/env.sh"
if (( $# != 13 )); then
    printf 'Expected SFN SLOT BWP_START BWP_SIZE PRB SECOND_PRB SYMBOL SYMBOLS HOP GROUP_HOP HOPPING_ID SHIFT FEEDBACK\n' >&2
    exit 2
fi
guest=$(realpath -- "${XSAI_MSG3_GUEST:?Set XSAI_MSG3_GUEST to the RV64 CPU PHY}")
out=${XSAI_MSG3_RUN_DIR:?Set XSAI_MSG3_RUN_DIR to the native test output directory}/pucch-$1-$2
mkdir -- "$out"
args=(--xsai-offline-pucch-f0 "$@")
case ${XSAI_MSG3_BACKEND:-gem5} in
    qemu)
        qemu-riscv64 "$guest" "${args[@]}" >"$out/program.out"
        ;;
    gem5)
        require_gem5
        cmd=("$gem5" --listener-mode=off --outdir="$out" configs/example/se.py -c "$guest"
             "--options=${args[*]}" --output=program.out --num-cpus=1 --mem-type=SimpleMemory
             --mem-size=512MB --no-pf --no-l3cache --warmup-insts-no-switch=0 --maxinsts=50000000)
        printf '%q ' "${cmd[@]}" >"$out/command.txt"
        (cd -- "$gem5_repo" && timeout "${AERIAL_GEM5_TIMEOUT:-150}" "${cmd[@]}") >"$out/simulator.log" 2>&1
        grep -Fq 'exiting with last active thread context' "$out/simulator.log"
        ;;
    *)
        printf 'XSAI_MSG3_BACKEND must be gem5 or qemu\n' >&2
        exit 2
        ;;
esac
grep '^SCF_PUCCH_PHY_HARQ ' "$out/program.out"
