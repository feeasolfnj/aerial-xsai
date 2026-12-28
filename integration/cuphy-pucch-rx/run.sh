#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

here=$(cd -- "$(dirname -- "$0")" && pwd)
source "$here/../../scripts/env.sh"
if (( $# != 3 )) || [[ "$1" != all && "$1" != preflight && "$1" != gem5 ]]; then
    printf 'Usage: %s {all|preflight|gem5} CONTROL_WORK OUTPUT_DIR\n' "$0" >&2
    exit 2
fi
mode=$1
control=$(realpath -- "$2")
out=$(realpath -m -- "$3")
sdk=${AERIAL_SDK:-"$HOME/aerial-cuda-accelerated-ran"}
cuda_headers=${AERIAL_CUDA_HEADERS:-/usr/local/cuda/include}
assets="$control/assets"
fixture="$out/slots.bin"
long_fixture="$out/long-slots.bin"
kernels="$project_dir/kernels/control"
sources=("$here/cpu_backend.cpp" "$here/long_uci.cpp" "$here/../cuphy-cpu/uci_decoder.cpp" "$here/check.cpp" "$here/check_long.cpp" "$here/../cuphy-cpu/tensor.cpp")
flags=(-O3 -std=c++20 -ffp-contract=off -fno-strict-aliasing -I"$kernels" -I"$out"
       -I"$sdk/cuPHY/src/cuphy" -isystem "$cuda_headers")
require_fixture "$assets/f1_rBase.bin"
if [[ "$mode" != preflight ]]; then
    require_gem5
    for path in "$out" "$assets" "$fixture"; do
        [[ "$path" != *[[:space:]]* ]] || { printf 'gem5 SE paths must be whitespace-free: %s\n' "$path" >&2; exit 2; }
    done
fi
mkdir -p -- "$out"
if [[ "$mode" != gem5 ]]; then
    require_fixture "$control/libcontrol_xsai.so"
    require_fixture "$control/rv64-stage0.o"
    python3 "$here/gen_tables.py" "$assets" "$out/pucch_tables.hpp"
    python3 "$here/prepare.py" "$control" "$fixture"
    python3 "$here/prepare_long.py" "$control" "$long_fixture"
    g++ "${flags[@]}" "${sources[@]}" -L"$control" -Wl,-rpath,"$control" -lcontrol_xsai -o "$out/pucch-x86"
    "${AERIAL_RV64_CXX:-riscv64-linux-gnu-g++}" "${flags[@]}" -static -march=rv64gc -mabi=lp64d \
        "${sources[@]}" -I"$project_dir/notebook" -DAERIAL_CPU_STAGE_CONTEXT=aerial_control_stage_context \
        "$project_dir/control/dispatch.cpp" "$control/"rv64-stage*.o -o "$out/pucch-rv64"
    "$out/pucch-x86" "$assets" "$fixture" "$long_fixture" | tee "$out/x86.log"
    qemu-riscv64 "$out/pucch-rv64" "$assets" "$fixture" "$long_fixture" | tee "$out/qemu.log"
    grep -q '^XSAI_CUPHY_PUCCH_PASS ' "$out/x86.log"
    grep -q '^XSAI_CUPHY_PUCCH_PASS ' "$out/qemu.log"
    grep -q '^XSAI_CUPHY_PUCCH_LONG_PASS ' "$out/x86.log"
    grep -q '^XSAI_CUPHY_PUCCH_LONG_PASS ' "$out/qemu.log"
fi

if [[ "$mode" != preflight ]]; then
    require_fixture "$fixture"
    require_fixture "$long_fixture"
    require_fixture "$out/pucch-rv64"
    dir="$out/gem5"
    mkdir -p -- "$dir"
    cmd=("$gem5" --listener-mode=off --outdir="$dir" configs/example/se.py -c "$out/pucch-rv64"
         "--options=$assets $fixture $long_fixture" --output=program.out --num-cpus=1 --mem-type=SimpleMemory
         --mem-size=512MB --no-pf --no-l3cache --warmup-insts-no-switch=0)
    printf '%q ' "${cmd[@]}" >"$dir/command.txt"
    (cd "$gem5_repo" && ulimit -c 0 && timeout "${AERIAL_GEM5_TIMEOUT:-900}" "${cmd[@]}") >"$dir/sim.log" 2>&1 || {
        tail -n 30 "$dir/sim.log" >&2
        exit 1
    }
    cat "$dir/program.out"
    grep -q '^XSAI_CUPHY_PUCCH_PASS ' "$dir/program.out"
    grep -q '^XSAI_CUPHY_PUCCH_LONG_PASS ' "$dir/program.out"
    grep -Fq 'exiting with last active thread context' "$dir/sim.log"
fi
