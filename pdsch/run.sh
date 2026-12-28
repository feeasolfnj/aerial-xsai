#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

here=$(cd -- "$(dirname -- "$0")" && pwd)
source "$here/../scripts/env.sh"
if (( $# != 4 )) || [[ "$1" != all && "$1" != preflight && "$1" != gem5 ]]; then
    printf 'Usage: %s {all|preflight|gem5} TABLE_DIR FIXTURE_DIR OUTPUT_DIR\n' "$0" >&2
    exit 2
fi
mode=$1
tables=$(realpath -- "$2")
fixtures=$(realpath -- "$3")
out=$(realpath -m -- "$4")
kernels="$project_dir/kernels/pdsch"
sdk=${AERIAL_SDK:-"$HOME/aerial-cuda-accelerated-ran"}
cuda_headers=${AERIAL_CUDA_HEADERS:-/usr/local/cuda/include}
mkdir -p "$out"

build() {
    local target=$1 compiler=$2
    shift 2
    local -a flags=(-O3 -std=c++20 -ffp-contract=off -fno-strict-aliasing
                    -DAERIAL_CPU_STAGE_CONTEXT=aerial_pdsch_stage_context
                    -I"$project_dir/notebook" -I"$kernels" "$@")
    local -a objects=()
    local family stage macro arg object
    for family in encoder mapper; do
        if [[ "$family" == encoder ]]; then
            cp "$kernels/encode.cpp" "$out/kernel.cpp"
            macro=TXENC; arg=txenc_args_t; stages=(0 1 2 3)
        else
            cp "$kernels/mapper.cpp" "$out/kernel.cpp"
            macro=PDSCH; arg=pdsch_vortex_args_t; stages=(0 1 2)
        fi
        for stage in "${stages[@]}"; do
            object="$out/$target-$family-$stage.o"
            "$compiler" "${flags[@]}" -I"$out" -DAERIAL_STAGE_ARG="$arg" -DAERIAL_STAGE_PREFIX="pdsch_${family}_" \
                -DSTAGE="$stage" -D"${macro}_STAGE=$stage" -c "$project_dir/notebook/stage.cpp" -o "$object"
            objects+=("$object")
        done
    done
    "$compiler" "${flags[@]}" -I"$sdk/cuPHY/src/cuphy" -isystem "$cuda_headers" \
        "$here/tx.cpp" "$here/cuphy_tx.cpp" "$here/check.cpp" "$here/../integration/cuphy-cpu/tensor.cpp" \
        "${objects[@]}" -o "$out/pdsch-$target"
}

if [[ "$mode" != gem5 ]]; then
    build x86 g++
    build rv64 riscv64-linux-gnu-g++ -static -march=rv64gc -mabi=lp64d
    "$out/pdsch-x86" "$tables" "$fixtures" | tee "$out/x86.log"
    qemu-riscv64 "$out/pdsch-rv64" "$tables" "$fixtures" | tee "$out/qemu.log"
fi

if [[ "$mode" != preflight ]]; then
    require_gem5
    dir="$out/gem5"
    mkdir -p "$dir"
    (cd "$gem5_repo" && ulimit -c 0 && timeout "${AERIAL_GEM5_TIMEOUT:-900}" \
        "$gem5" --listener-mode=off --outdir="$dir" configs/example/se.py -c "$out/pdsch-rv64" \
        --options="$tables $fixtures" --output=program.out --num-cpus=1 --mem-type=SimpleMemory \
        --mem-size=512MB --no-pf --no-l3cache --warmup-insts-no-switch=0) >"$dir/sim.log" 2>&1 || {
        tail -n 20 "$dir/sim.log" >&2
        exit 1
    }
    cat "$dir/program.out"
    grep -q '^XSAI_PDSCH_TX_PASS ' "$dir/program.out"
    grep -Fq 'exiting with last active thread context' "$dir/sim.log"
fi
