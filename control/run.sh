#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

here=$(cd -- "$(dirname -- "$0")" && pwd)
source "$here/../scripts/env.sh"
mode=${1:-all}
case "$mode" in all|preflight|gem5|gem5-smoke) ;; *) exit 2 ;; esac
export AERIAL_XSAI_CONTROL_ROOT=${AERIAL_XSAI_CONTROL_ROOT:-"$root/control"}
out=$AERIAL_XSAI_CONTROL_ROOT
kernels="$project_dir/kernels/control"
sdk=${AERIAL_SDK:-"$HOME/aerial-cuda-accelerated-ran"}
tests=(control polar downlink uci f3)
(($# < 2)) || tests=("${@:2}")
for test_id in "${tests[@]}"; do
    case "$test_id" in control|polar|downlink|uci|f3|access) ;; *) exit 2 ;; esac
done
mkdir -p "$out"

build() {
    local target=$1 compiler=$2
    shift 2
    local -a flags=(-O3 -std=c++20 -ffp-contract=off -fno-strict-aliasing
                    -DAERIAL_CPU_STAGE_CONTEXT=aerial_control_stage_context
                    -I"$project_dir/notebook" -I"$kernels" "$@")
    local -a objects=()
    local stage object
    for stage in {0..31}; do
        object="$out/$target-stage$stage.o"
        "$compiler" "${flags[@]}" -DAERIAL_STAGE_ARG=Arg -DAERIAL_STAGE_PREFIX=control_stage_ -DSTAGE="$stage" \
            -c "$project_dir/notebook/stage.cpp" -o "$object"
        objects+=("$object")
    done
    if [[ "$target" == x86 ]]; then
        "$compiler" "${flags[@]}" -shared "$here/dispatch.cpp" "${objects[@]}" -o "$out/libcontrol_xsai.so"
    else
        "$compiler" "${flags[@]}" -static "$here/dispatch.cpp" "$here/replay.cpp" "${objects[@]}" -o "$out/control-rv64"
    fi
}

if [[ "$mode" == all || "$mode" == preflight ]]; then
    python3 "$here/prepare.py" "$sdk" "$out/assets"
    build x86 g++ -fPIC
    build rv64 riscv64-linux-gnu-g++ -march=rv64gc -mabi=lp64d
    for test_id in "${tests[@]}"; do
        AERIAL_SDK="$sdk" AERIAL_XSAI_CONTROL_TRACE="$out/$test_id.bin" python3 "$here/test_$test_id.py" | tee "$out/$test_id-x86.log"
        qemu-riscv64 "$out/control-rv64" "$out/$test_id.bin" | tee "$out/$test_id-qemu.log"
        grep -q '^XSAI_CONTROL_REPLAY_PASS ' "$out/$test_id-qemu.log"
    done
fi

if [[ "$mode" != preflight ]]; then
    require_gem5
    for test_id in "${tests[@]}"; do
        dir="$out/gem5-$test_id"
        trace="$out/$test_id.bin"
        if [[ "$mode" == gem5-smoke ]]; then
            dir="$out/gem5-smoke-$test_id"
            trace="$out/$test_id-smoke.bin"
            python3 "$here/select_smoke.py" "$out/$test_id.bin" "$trace"
        fi
        mkdir -p "$dir"
        (cd "$gem5_repo" && ulimit -c 0 && timeout "${AERIAL_GEM5_TIMEOUT:-1200}" \
            "$gem5" --listener-mode=off --outdir="$dir" configs/example/se.py -c "$out/control-rv64" \
            --options="$trace" --output=program.out --num-cpus=1 --mem-type=SimpleMemory \
            --mem-size=512MB --no-pf --no-l3cache --warmup-insts-no-switch=0) >"$dir/sim.log" 2>&1 || {
            tail -n 20 "$dir/sim.log" >&2
            exit 1
        }
        cat "$dir/program.out"
        grep -q '^XSAI_CONTROL_REPLAY_PASS ' "$dir/program.out"
        grep -Fq 'exiting with last active thread context' "$dir/sim.log"
    done
fi
