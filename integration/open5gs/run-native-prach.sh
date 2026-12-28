#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
source "$here/../../scripts/env.sh"
if [[ ${!#} == --ssb ]]; then
    set -- "${@:1:$#-1}"
    if (( $# != 5 )); then exit 2; fi
    stage=ssb mode=--xsai-offline-native-ssb marker=SCF_NATIVE_SSB_RESULT
else
    if (( $# != 3 )); then exit 2; fi
    stage=prach mode=--xsai-offline-native-prach marker=SCF_PRACH_REPORT
fi
guest=$(realpath -- "${XSAI_MSG3_GUEST:?Set XSAI_MSG3_GUEST to the RV64 CPU PHY}")
if [[ "$stage" == ssb ]]; then guest=$(realpath -- "${XSAI_NATIVE_SRB1_GUEST:-$guest}"); fi
out=${XSAI_MSG3_RUN_DIR:?Set XSAI_MSG3_RUN_DIR to the native test output directory}/$stage-$1-$2
mkdir -- "$out"
args=("$mode" "$@")
backend=${XSAI_MSG3_BACKEND:-gem5}
if [[ "$stage" == ssb ]]; then backend=${XSAI_NATIVE_SSB_BACKEND:-$backend}; fi
case $backend in
    qemu)
        qemu-riscv64 "$guest" "${args[@]}" >"$out/program.out"
        ;;
    gem5)
        require_gem5
        cmd=("$gem5" --listener-mode=off --outdir="$out" configs/example/se.py -c "$guest"
             "--options=${args[*]}" --output=program.out --num-cpus=1 --mem-type=SimpleMemory
             --mem-size=512MB --no-pf --no-l3cache --warmup-insts-no-switch=0 --maxinsts=50000000)
        printf '%q ' "${cmd[@]}" >"$out/command.txt"
        (cd -- "$gem5_repo" && timeout "${AERIAL_GEM5_TIMEOUT:-240}" "${cmd[@]}") >"$out/simulator.log" 2>&1
        grep -Fq 'exiting with last active thread context' "$out/simulator.log"
        ;;
    *)
        printf 'XSAI_MSG3_BACKEND must be gem5 or qemu\n' >&2
        exit 2
        ;;
esac
grep "^$marker " "$out/program.out"
