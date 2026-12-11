#!/usr/bin/env bash
set -euo pipefail

source_dir=$(cd -- "$(dirname -- "$0")" && pwd)
source "$source_dir/scripts/env.sh"
matrix_data="$root/fixtures/encoder/ldpc"
dlsch_data="$root/fixtures/encoder/dlsch"
require_fixture "$matrix_data/table.bin"
mkdir -p "$root/build" "$root/results"

build() {
    local flags=(-std=c11 -O3 -Wall -Wextra -Werror)
    gcc "${flags[@]}" "$source_dir/encoder.c" "$source_dir/check_encoder.c" -o "$root/build/encoder-x86"
    riscv64-linux-gnu-gcc "${flags[@]}" -static -march=rv64gc -mabi=lp64d \
        "$source_dir/encoder.c" "$source_dir/check_encoder.c" -o "$root/build/encoder-rv64"
    riscv64-linux-gnu-readelf -h "$root/build/encoder-rv64" | grep -E 'Class:|Machine:'
}

validate() {
    local mode=$1 module=$2 name=$3 expected=$4 data=$5
    shift 5
    local dir="$root/results/$mode-$name"
    local rc=0
    mkdir -p "$dir"
    if [[ "$mode" == gem5 ]]; then
        require_gem5 || return
        (cd "$gem5_repo" && ulimit -c 0 && timeout 300 "$gem5" --listener-mode=off --outdir="$dir" \
            configs/example/se.py -c "$root/build/encoder-rv64" \
            --options="$module $matrix_data $data" --output=program.out \
            --mem-type=SimpleMemory --mem-size=512MB --no-pf --no-l3cache \
            --warmup-insts-no-switch=0) >"$dir/sim.log" 2>&1 || rc=$?
        if [[ ! -s "$dir/program.out" ]]; then tail -n 45 "$dir/sim.log"; return 2; fi
        if [[ "$rc" -gt 1 ]] || ! grep -Fq 'exiting with last active thread context' "$dir/sim.log"; then
            tail -n 45 "$dir/sim.log"
            return 2
        fi
    else
        "$@" "$module" "$matrix_data" "$data" >"$dir/program.out" 2>&1 || rc=$?
        if [[ "$expected" == PASSED && "$rc" -ne 0 || "$expected" == FAILED && "$rc" -ne 1 ]]; then
            cat "$dir/program.out"; return 2
        fi
    fi
    printf '%s %s\n' "$mode" "$name"
    cat "$dir/program.out"
    grep -Fxq "$expected" "$dir/program.out"
    if [[ "$expected" == FAILED ]]; then
        grep -Fq 'rate_errors=1 final_errors=1 syndrome_violations=0' "$dir/program.out"
    fi
}

run_suite() {
    local mode=$1
    shift
    validate "$mode" ldpc ldpc PASSED "$matrix_data" "$@"
    for seed in 20261022 42 0; do validate "$mode" dlsch "seed$seed" PASSED "$dlsch_data/seed$seed" "$@"; done
    validate "$mode" dlsch negative FAILED "$dlsch_data/negative" "$@"
}

case "${1:-all}" in
    preflight)
        build
        run_suite x86 "$root/build/encoder-x86"
        run_suite qemu qemu-riscv64 "$root/build/encoder-rv64"
        ;;
    gem5)
        run_suite gem5
        ;;
    gem5-remaining)
        validate gem5 dlsch seed0 PASSED "$dlsch_data/seed0"
        validate gem5 dlsch negative FAILED "$dlsch_data/negative"
        ;;
    5gmodel)
        if [[ $# -ne 2 ]]; then printf 'Usage: %s 5gmodel FIXTURE_DIR\n' "$0" >&2; exit 2; fi
        reference=$(realpath -- "$2")
        if [[ "$reference" =~ [[:space:]] ]]; then
            printf 'Use a reference directory without spaces for gem5 SE arguments.\n' >&2
            exit 2
        fi
        require_fixture "$reference/code.bin"
        build
        validate qemu dlsch-full 5gmodel-bg1-z224 PASSED "$reference" qemu-riscv64 "$root/build/encoder-rv64"
        validate gem5 dlsch-full 5gmodel-bg1-z224 PASSED "$reference"
        ;;
    all)
        build
        run_suite x86 "$root/build/encoder-x86"
        run_suite qemu qemu-riscv64 "$root/build/encoder-rv64"
        run_suite gem5
        ;;
    *) printf 'Usage: %s [all|preflight|gem5|gem5-remaining|5gmodel FIXTURE_DIR]\n' "$0"; exit 2 ;;
esac
