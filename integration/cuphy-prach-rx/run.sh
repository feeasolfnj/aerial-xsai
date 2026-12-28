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
fixture="$out/occasions.bin"
guest="$out/prach-rv64"
sources=("$here/cpu_backend.cpp" "$here/check.cpp" "$here/../cuphy-cpu/tensor.cpp")
flags=(-O3 -std=c++20 -ffp-contract=off -fno-strict-aliasing -I"$project_dir/kernels/control" -I"$out"
       -I"$sdk/cuPHY/src/cuphy" -isystem "$cuda_headers")
if [[ "$mode" != preflight ]]; then
    require_gem5
    [[ "$out" != *[[:space:]]* ]] || { printf 'gem5 SE paths must be whitespace-free: %s\n' "$out" >&2; exit 2; }
fi
mkdir -p -- "$out"
if [[ "$mode" != gem5 ]]; then
    require_fixture "$control/libcontrol_xsai.so"
    require_fixture "$control/rv64-stage0.o"
    python3 "$here/gen_tables.py" "$sdk" "$out/prach_tables.hpp"
    python3 "$here/prepare.py" "$sdk" "$fixture"
    g++ "${flags[@]}" "${sources[@]}" -L"$control" -Wl,-rpath,"$control" -lcontrol_xsai -o "$out/prach-x86"
    "${AERIAL_RV64_CXX:-riscv64-linux-gnu-g++}" "${flags[@]}" -static -march=rv64gc -mabi=lp64d \
        "${sources[@]}" -I"$project_dir/notebook" -DAERIAL_CPU_STAGE_CONTEXT=aerial_control_stage_context \
        "$project_dir/control/dispatch.cpp" "$control/"rv64-stage*.o -o "$guest"
    "$out/prach-x86" "$fixture" | tee "$out/x86.log"
    qemu-riscv64 "$guest" "$fixture" | tee "$out/qemu.log"
    grep -q '^XSAI_CUPHY_PRACH_PASS ' "$out/x86.log"
    grep -q '^XSAI_CUPHY_PRACH_PASS ' "$out/qemu.log"
fi

if [[ "$mode" != preflight ]]; then
    require_fixture "$fixture"
    require_fixture "$guest"
    dir="$out/gem5"
    mkdir -p -- "$dir"
    cmd=("$gem5" --listener-mode=off --outdir="$dir" configs/example/se.py -c "$guest"
         "--options=$fixture" --output=program.out --num-cpus=1 --mem-type=SimpleMemory
         --mem-size=512MB --no-pf --no-l3cache --warmup-insts-no-switch=0)
    printf '%q ' "${cmd[@]}" >"$dir/command.txt"
    (cd "$gem5_repo" && ulimit -c 0 && timeout "${AERIAL_GEM5_TIMEOUT:-900}" "${cmd[@]}") >"$dir/sim.log" 2>&1 || {
        tail -n 30 "$dir/sim.log" >&2
        exit 1
    }
    cat "$dir/program.out"
    grep -q '^XSAI_CUPHY_PRACH_PASS ' "$dir/program.out"
    grep -Fq 'exiting with last active thread context' "$dir/sim.log"
fi
