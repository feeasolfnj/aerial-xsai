#!/usr/bin/env bash
set -euo pipefail

source_dir=$(cd -- "$(dirname -- "$0")" && pwd)
source "$source_dir/scripts/env.sh"
module=${1:-fft}
mode=${2:-all}
build_dir="$root/build/$module"
fixture_dir="$root/fixtures/$module"
results_dir="$root/results/$module"
mkdir -p "$build_dir" "$fixture_dir" "$results_dir"

case "$module" in
    fft)
        kernels="$vortex_root/aerial-vortex-fft"
        arg=FftArg
        stages=(3 4 5 6 7 8 9 10 11 12)
        files=("$source_dir/transforms/fft.cpp" "$source_dir/transforms/check_fft.cpp")
        fixtures=(fft-dft ofdm)
        prepare=("$source_dir/transforms/prepare_fft.py" "$AERIAL_SDK" "$fixture_dir")
        summary=FFT_SUMMARY
        ;;
    mimo)
        kernels="$vortex_root/aerial-vortex-mimo"
        arg=MimoArg
        stages=(0 1 2 3 4 5 6 7)
        files=("$source_dir/mimo/check_mimo.cpp")
        fixtures=(two-layer four-layer multiuser)
        prepare=("$source_dir/mimo/prepare_mimo.py" "$kernels" "$fixture_dir")
        summary=MIMO_SUMMARY
        ;;
    rs)
        kernels="$vortex_root/aerial-vortex-reference-signals"
        arg=arg_t
        stages=(0 1 2 3 4 5 6 7 8 9)
        files=("$source_dir/reference-signals/check_rs.cpp")
        fixtures=(csi-rs srs)
        rs_assets=${AERIAL_RS_ASSETS:-"$root/fixtures/rs/constants"}
        prepare=("$source_dir/reference-signals/prepare_rs.py" "$kernels" "$rs_assets" "$fixture_dir")
        summary=RS_SUMMARY
        ;;
    *) printf 'Usage: %s {fft|mimo|rs} [all|preflight|gem5]\n' "$0"; exit 2 ;;
esac

build() {
    require_vortex_source "$kernels"
    local target=$1 compiler=$2
    shift 2
    local -a flags=(-std=c++20 -O3 -fno-strict-aliasing -ffp-contract=off
                    -I "$source_dir/notebook" -I "$kernels" "$@")
    local -a objects=()
    for stage in "${stages[@]}"; do
        local object="$build_dir/$target-stage$stage.o"
        "$compiler" "${flags[@]}" -DAERIAL_STAGE_ARG="$arg" -DAERIAL_STAGE_PREFIX="${module}_stage_" \
            -DSTAGE="$stage" -c "$source_dir/notebook/stage.cpp" -o "$object"
        objects+=("$object")
    done
    "$compiler" "${flags[@]}" "${files[@]}" "$source_dir/phy_serial.cpp" \
        "${objects[@]}" -o "$build_dir/test-$target"
}

preflight() {
    if [[ "${AERIAL_REGENERATE_FIXTURES:-0}" == 1 ]]; then
        python3 "${prepare[@]}"
    fi
    require_fixture "$fixture_dir/full.bin"
    build x86 g++
    build rv64 riscv64-linux-gnu-g++ -static -march=rv64gc -mabi=lp64d
    "$build_dir/test-x86" "$fixture_dir/full.bin" >"$results_dir/x86.log"
    qemu-riscv64 "$build_dir/test-rv64" "$fixture_dir/full.bin" >"$results_dir/qemu.log"
    grep "^$summary" "$results_dir/x86.log" "$results_dir/qemu.log"
}

simulate_case() {
    local case_name=$1 dir="$results_dir/gem5-$1"
    mkdir -p "$dir"
    (cd "$gem5_repo" && ulimit -c 0 && timeout "${AERIAL_GEM5_TIMEOUT:-360}" "$gem5" \
        --listener-mode=off --outdir="$dir" configs/example/se.py -c "$build_dir/test-rv64" \
        --options="$fixture_dir/$case_name.bin" --output=program.out --mem-type=SimpleMemory \
        --mem-size=512MB --no-pf --no-l3cache --warmup-insts-no-switch=0) >"$dir/sim.log" 2>&1 || {
        tail -n 20 "$dir/sim.log"
        test ! -s "$dir/program.out" || cat "$dir/program.out"
        return 1
    }
    cat "$dir/program.out"
    grep -Fq 'exiting with last active thread context' "$dir/sim.log"
    awk -v summary="$summary" '$1 == summary { split($2,p,"="); split($3,c,"="); ok = (p[2] > 0 && p[2] == c[2]); } END { exit !ok }' "$dir/program.out"
}

simulate() {
    require_gem5
    local -a jobs=()
    local status=0
    for name in "${fixtures[@]}"; do
        simulate_case "$name" &
        jobs+=("$!")
    done
    for job in "${jobs[@]}"; do
        if ! wait "$job"; then status=1; fi
    done
    return "$status"
}

case "$mode" in
    preflight) preflight ;;
    gem5) simulate ;;
    all) preflight; simulate ;;
    *) printf 'Usage: %s {fft|mimo|rs} [all|preflight|gem5]\n' "$0"; exit 2 ;;
esac
