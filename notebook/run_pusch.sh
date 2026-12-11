#!/usr/bin/env bash
set -euo pipefail

source_dir=$(cd -- "$(dirname -- "$0")" && pwd)
source "$source_dir/../scripts/env.sh"
kernels="$project_dir/kernels/pusch"
profile=${2:-rb4-mcs2}
captures=("${@:3}")
assets=${AERIAL_PUSCH_ASSETS:-"$root/fixtures/pusch/$profile"}
require_fixture "$assets/profile.h"
build_dir="$root/build/pusch-$profile"
results_dir=${AERIAL_PUSCH_RESULT_DIR:-"$root/results/pusch-$profile"}
if [[ "${AERIAL_PUSCH_TIME_DOMAIN:-0}" == 1 ]]; then
    build_dir="$build_dir-ofdm"
    results_dir="$results_dir-ofdm"
fi
mkdir -p "$build_dir" "$root/results"

build() {
    local target=$1 compiler=$2
    shift 2
    local -a flags=(-std=c++20 -O3 -fno-strict-aliasing -ffp-contract=off
                    -I "$source_dir" -I "$kernels" -I "$assets" "$@")
    local -a objects=()
    for stage in {0..16}; do
        local object="$build_dir/$target-stage$stage.o"
        "$compiler" "${flags[@]}" -DSTAGE="$stage" -c "$source_dir/stage.cpp" -o "$object"
        objects+=("$object")
    done
    if [[ "${AERIAL_PUSCH_TIME_DOMAIN:-0}" == 1 ]]; then
        local fft_sources="$project_dir/kernels/fft"
        local fft_port="$source_dir/../transforms"
        local fft_driver="$build_dir/$target-fft-dispatch.o"
        local -a fft_objects=()
        for stage in {3..12}; do
            local object="$root/build/fft/$target-stage$stage.o"
            test -r "$object" || { printf 'Build the FFT port with run_phy.sh fft preflight first\n' >&2; return 2; }
            fft_objects+=("$object")
        done
        "$compiler" -std=c++20 -O3 -fno-strict-aliasing -ffp-contract=off -I "$fft_sources" "$@" \
            -c "$fft_port/fft.cpp" -o "$fft_driver"
        flags+=(-DAERIAL_PUSCH_OFDM)
        objects+=("$fft_driver" "${fft_objects[@]}")
    fi
    "$compiler" "${flags[@]}" "$source_dir/pusch.cpp" "${objects[@]}" -o "$build_dir/pusch-$target"
}

preflight() {
    build x86 g++
    build rv64 riscv64-linux-gnu-g++ -static -march=rv64gc -mabi=lp64d
    local dir="$results_dir"
    mkdir -p "$dir"
    "$build_dir/pusch-x86" "$assets" "${captures[@]}" | tee "$dir/x86.log"
    qemu-riscv64 "$build_dir/pusch-rv64" "$assets" "${captures[@]}" | tee "$dir/qemu.log"
}

simulate() {
    require_gem5
    local dir="$results_dir/gem5"
    local guest_args=("$assets" "${captures[@]}")
    mkdir -p "$dir"
    (cd "$gem5_repo" && ulimit -c 0 && timeout "${AERIAL_GEM5_TIMEOUT:-300}" "$gem5" --listener-mode=off --outdir="$dir" \
        configs/example/se.py -c "$build_dir/pusch-rv64" --options="${guest_args[*]}" --output=program.out \
        --mem-type=SimpleMemory --mem-size=512MB --no-pf --no-l3cache \
        --warmup-insts-no-switch=0) >"$dir/sim.log" 2>&1 || {
        tail -n 30 "$dir/sim.log"
        test ! -s "$dir/program.out" || cat "$dir/program.out"
        return 1
    }
    cat "$dir/program.out"
    if [[ "${captures[0]:-}" == --decode-iq ]]; then
        grep -q '^XSAI_PUSCH ' "$dir/program.out"
    else
        grep -Fxq PASSED "$dir/program.out"
    fi
    grep -Fq 'exiting with last active thread context' "$dir/sim.log"
}

case "${1:-all}" in
    preflight) preflight ;;
    gem5) simulate ;;
    all) preflight; simulate ;;
    *) printf 'Usage: %s [all|preflight|gem5] [profile] [capture-dir ...]\n' "$0"; exit 2 ;;
esac
