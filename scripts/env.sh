#!/usr/bin/env bash

project_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
root=${AERIAL_XSAI_WORK:-"$HOME/.cache/aerial-xsai"}
vortex_root=${AERIAL_VORTEX_ROOT:-"$root/deps/aerial-vortex"}
gem5_repo=${AERIAL_GEM5_REPO:-"$HOME/gem5-xsai/source"}
gem5=${AERIAL_GEM5_BINARY:-"$gem5_repo/build/RISCV_MATRIX/gem5.opt"}
export AERIAL_SDK=${AERIAL_SDK:-"$HOME/aerial-cuda-accelerated-ran"}

require_fixture() {
    if [[ ! -r "$1" ]]; then
        printf 'Missing fixture %s. Run bash %s/scripts/setup.sh --fixtures-only.\n' "$1" "$project_dir" >&2
        return 1
    fi
}

require_vortex_source() {
    if [[ ! -r "$1/kernel.cpp" ]]; then
        printf 'Missing Aerial-Vortex source in %s. Run bash %s/scripts/setup.sh.\n' "$1" "$project_dir" >&2
        return 1
    fi
}

require_gem5() {
    if [[ ! -x "$gem5" || ! -r "$gem5_repo/configs/example/se.py" ]]; then
        printf 'Set AERIAL_GEM5_REPO and AERIAL_GEM5_BINARY to a built gem5-xsai checkout.\n' >&2
        return 1
    fi
    if [[ "$root" =~ [[:space:]] ]]; then
        printf 'Use a Linux work directory without spaces in AERIAL_XSAI_WORK for gem5 SE arguments.\n' >&2
        return 1
    fi
}
