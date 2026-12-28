#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

here=$(cd -- "$(dirname -- "$0")" && pwd)
source "$here/../../scripts/env.sh"
usage() {
    printf 'Usage: %s {all|qemu|gem5} NEW_OUTPUT_DIR CRC_STATUS CAPTURE_DIR [...]\n' "$0" >&2
    printf '       %s {harq-all|harq-qemu|harq-gem5} NEW_OUTPUT_DIR BAD_CAPTURE\n' "$0" >&2
    printf '       %s {uci-all|uci-qemu|uci-gem5} NEW_OUTPUT_DIR UCI_CAPTURE_DIR [...]\n' "$0" >&2
    printf '       %s {fapi-uci-all|fapi-uci-qemu|fapi-uci-gem5} NEW_OUTPUT_DIR UCI_CAPTURE_DIR [...]\n' "$0" >&2
    printf '       %s {build|uci-build} NEW_OUTPUT_DIR\n' "$0" >&2
    exit 2
}
(( $# >= 2 )) || usage
mode=$1
replay=--xsai-replay
pass_marker=XSAI_CUPHY_PUSCH_RX_PASS
uci=0
case "$mode" in
    build|uci-build)
        (( $# == 2 )) || usage
        if [[ "$mode" == uci-build ]]; then uci=1; mode=build; fi
        ;;
    fapi-uci-*)
        (( $# >= 3 )) || usage
        mode=${mode#fapi-uci-}
        uci=1
        replay=--xsai-fapi-uci
        pass_marker=XSAI_CUPHY_FAPI_UCI_EXPORT_PASS
        ;;
    uci-*)
        (( $# >= 3 )) || usage
        mode=${mode#uci-}
        uci=1
        replay=--xsai-uci-replay
        pass_marker=XSAI_CUPHY_PUSCH_UCI_PASS
        ;;
    harq-*)
        (( $# == 3 )) || usage
        mode=${mode#harq-}
        replay=--xsai-harq-replay
        pass_marker=XSAI_CUPHY_HARQ_PASS
        ;;
    *) (( $# >= 6 && ($# - 2) % 2 == 0 )) || usage ;;
esac
case "$mode" in all|qemu|gem5|build) ;; *) usage ;; esac
out=$(realpath -m -- "$2")
shift 2
assets=$(realpath -- "${AERIAL_PUSCH_ASSETS:-$root/fixtures/pusch/rb4-mcs2}")
sdk=${AERIAL_SDK:-"$HOME/aerial-cuda-accelerated-ran"}
cuda_headers=${AERIAL_CUDA_HEADERS:-/usr/local/cuda/include}
example="$sdk/cuPHY/examples/pusch_rx_multi_pipe/cuphy_ex_pusch_rx_multi_pipe.cpp"
notebook="$project_dir/notebook"
kernels="$project_dir/kernels/pusch"
cc=${AERIAL_RV64_CXX:-riscv64-linux-gnu-g++}
require_fixture "$assets/profile.h"
test -r "$example" && test -r "$cuda_headers/cuda_runtime.h" || {
    printf 'Set AERIAL_SDK and AERIAL_CUDA_HEADERS to the upstream example and SDK headers.\n' >&2
    exit 2
}
cases=()
if (( uci )); then
    for capture in "$@"; do
        cases+=("$(realpath -- "$capture")")
    done
elif [[ "$replay" == --xsai-harq-replay ]]; then
    cases+=("$(realpath -- "$1")")
else
    while (( $# )); do
        cases+=("$1" "$(realpath -- "$2")")
        shift 2
    done
fi
if [[ "$mode" == all || "$mode" == gem5 ]]; then
    require_gem5
    for arg in "$assets" "$out" "${cases[@]}"; do
        [[ "$arg" != *[[:space:]]* ]] || { printf 'gem5 SE paths must be whitespace-free: %s\n' "$arg" >&2; exit 2; }
    done
fi
mkdir -- "$out"
mkdir -- "$out/build"
build="$out/build"
python3 "$here/adapt_example.py" "$example" "$build/cuphy_ex_pusch_rx_multi_pipe.cpp" | tee "$out/source.log"
flags=(-std=c++20 -O3 -static -march=rv64gc -mabi=lp64d -fno-strict-aliasing -ffp-contract=off
       -I"$assets" -I"$notebook" -I"$kernels" -I"$here"
       -I"$sdk/cuPHY/src/cuphy" -isystem "$cuda_headers")
objects=()
# pusch.cpp also declares the transmit and measurement stages used by its normal entry.
for stage in {0..16}; do
    obj="$build/stage-$stage.o"
    "$cc" "${flags[@]}" -DSTAGE="$stage" -c "$notebook/stage.cpp" -o "$obj"
    objects+=("$obj")
done
sources=()
if (( uci )); then
    control="$project_dir/kernels/control"
    python3 "$project_dir/control/prepare.py" "$sdk" "$build/control-assets"
    python3 "$here/../cuphy-pucch-rx/gen_tables.py" "$build/control-assets" "$build/pucch_tables.hpp"
    python3 "$here/gen_rm.py" "$build/control-assets/rm_codebook.bin" "$build/pusch_rm.hpp"
    control_flags=(-std=c++20 -O3 -march=rv64gc -mabi=lp64d -fno-strict-aliasing -ffp-contract=off
                   -DAERIAL_CPU_STAGE_CONTEXT=aerial_control_stage_context -I"$control" -I"$notebook")
    for stage in {0..31}; do
        obj="$build/control-stage-$stage.o"
        "$cc" "${control_flags[@]}" -DAERIAL_STAGE_ARG=Arg -DAERIAL_STAGE_PREFIX=control_stage_ -DSTAGE="$stage" \
            -c "$notebook/stage.cpp" -o "$obj"
        objects+=("$obj")
    done
    "$cc" "${control_flags[@]}" -c "$project_dir/control/dispatch.cpp" -o "$build/control-dispatch.o"
    objects+=("$build/control-dispatch.o")
    flags+=(-DAERIAL_PUSCH_CPU_UCI -I"$build")
    sources+=("$here/uci_backend.cpp" "$here/../cuphy-cpu/uci_decoder.cpp")
fi
guest="$build/cuphy_ex_pusch_rx_multi_pipe"
"$cc" "${flags[@]}" -DAERIAL_XSAI_CPU_REPLAY -DAERIAL_PUSCH_RX_ONLY \
    "$build/cuphy_ex_pusch_rx_multi_pipe.cpp" "$here/iq_replay.cpp" "$here/cpu_backend.cpp" \
    "$here/../cuphy-cpu/tensor.cpp" "$notebook/pusch.cpp" "${sources[@]}" "${objects[@]}" -o "$guest"

[[ "$mode" != build ]] || exit 0

if [[ "$mode" != gem5 ]]; then
    mkdir "$out/qemu"
    qemu-riscv64 "$guest" "$replay" "$assets" "$out/qemu" "${cases[@]}" | tee "$out/qemu/program.out"
    grep -q "^$pass_marker " "$out/qemu/program.out"
fi
if [[ "$mode" != qemu ]]; then
    mkdir "$out/gem5"
    args=("$replay" "$assets" "$out/gem5" "${cases[@]}")
    cmd=("$gem5" --listener-mode=off --outdir="$out/gem5" configs/example/se.py -c "$guest"
         "--options=${args[*]}" --output=program.out --num-cpus=1 --mem-type=SimpleMemory --mem-size=512MB
         --no-pf --no-l3cache --warmup-insts-no-switch=0)
    printf '%q ' "${cmd[@]}" > "$out/gem5/command.txt"
    (cd "$gem5_repo" && ulimit -c 0 && timeout "${AERIAL_GEM5_TIMEOUT:-900}" "${cmd[@]}") > "$out/gem5/sim.log" 2>&1 || {
        tail -n 30 "$out/gem5/sim.log" >&2
        [[ ! -s "$out/gem5/program.out" ]] || cat "$out/gem5/program.out"
        exit 1
    }
    cat "$out/gem5/program.out"
    grep -q "^$pass_marker " "$out/gem5/program.out"
    grep -Fq 'exiting with last active thread context' "$out/gem5/sim.log"
fi
