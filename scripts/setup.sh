#!/usr/bin/env bash
set -euo pipefail
source "$(dirname -- "$0")/env.sh"

mode=${1:-all}
if [[ "$mode" != all && "$mode" != --fixtures-only ]]; then
    printf 'Usage: %s [--fixtures-only]\n' "$0" >&2
    exit 2
fi
mkdir -p "$root/fixtures"
(cd "$project_dir/data" && sha256sum -c SHA256SUMS)
tar -xzf "$project_dir/data/synthetic-fixtures.tar.gz" -C "$root/fixtures"
printf 'Synthetic fixtures ready at %s\n' "$root/fixtures"

if [[ "$mode" == all ]]; then
    revision=c9b4dad05cf4a3874dd9533807f3ad390caa4661
    if [[ ! -d "$vortex_root/.git" && ! -f "$vortex_root/.git" ]]; then
        mkdir -p "$(dirname -- "$vortex_root")"
        git init -q "$vortex_root"
        git -C "$vortex_root" remote add origin https://github.com/feeasolfnj/aerial-vortex.git
    fi
    head=$(git -C "$vortex_root" rev-parse --verify HEAD 2>/dev/null || true)
    if [[ -z "$head" ]]; then
        git -C "$vortex_root" fetch --depth=1 origin "$revision"
        git -C "$vortex_root" checkout --detach "$revision"
    else
        if [[ "$head" != "$revision" ]]; then
            printf 'Aerial-Vortex has revision %s. Point AERIAL_VORTEX_ROOT to revision %s.\n' "$head" "$revision" >&2
            exit 1
        fi
    fi
    printf 'Aerial-Vortex source ready at %s (%s)\n' "$vortex_root" "$revision"
fi
