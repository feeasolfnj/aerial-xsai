#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
source "$here/../../scripts/env.sh"
mode=${!#}
set -- "${@:1:$#-1}"
run=$(realpath -- "$XSAI_MSG3_RUN_DIR")
control=$(realpath -- "$AERIAL_XSAI_CONTROL_ROOT")
out="$run/pucch-$mode-$1-$2"
mkdir -- "$out"
export PYTHONPATH="$project_dir/control"
export AERIAL_XSAI_CONTROL_TRACE="$out/uci.bin"
case "$mode" in
    f2) args=("$run" "$@"); marker=SCF_NATIVE_FORMAT2_HARQ ;;
    f0) args=("$run" "$@"); marker=SCF_NATIVE_FORMAT0_HARQ ;;
    sr) args=("$@"); marker=SCF_NATIVE_FORMAT0_SR ;;
    *) exit 2 ;;
esac
python3 "$here/native-connected-uci.py" "$mode" "${args[@]}" >"$out/host.out"
case ${XSAI_CONNECTED_UCI_BACKEND:-gem5} in
    qemu)
        qemu-riscv64 "$control/control-rv64" "$AERIAL_XSAI_CONTROL_TRACE" >"$out/program.out"
        ;;
    gem5)
        require_gem5
        if [[ "$out" =~ [[:space:]] ]]; then
            printf 'Use a whitespace-free path for the Format 2 gem5 output.\n' >&2
            exit 2
        fi
        cmd=("$gem5" --listener-mode=off --outdir="$out" configs/example/se.py
             -c "$control/control-rv64" "--options=$AERIAL_XSAI_CONTROL_TRACE" --output=program.out
             --num-cpus=1 --mem-type=SimpleMemory --mem-size=512MB --no-pf --no-l3cache
             --warmup-insts-no-switch=0 --maxinsts=20000000)
        printf '%q ' "${cmd[@]}" >"$out/command.txt"
        (cd -- "$gem5_repo" && timeout "${AERIAL_GEM5_TIMEOUT:-480}" "${cmd[@]}") >"$out/simulator.log" 2>&1
        grep -Fq 'exiting with last active thread context' "$out/simulator.log"
        ;;
    *) exit 2 ;;
esac
grep -q '^XSAI_CONTROL_REPLAY_PASS ' "$out/program.out"
grep "^$marker " "$out/host.out"
