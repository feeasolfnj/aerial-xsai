#!/usr/bin/env bash
set -euo pipefail
source "$(dirname -- "$0")/env.sh"

mode=${1:-all}
if [[ "$mode" != all && "$mode" != --fixtures-only ]]; then
    printf 'Usage: %s [--fixtures-only]\n' "$0" >&2
    exit 2
fi
mkdir -p "$root/fixtures/aligned"
(cd "$project_dir/data" && sha256sum -c SHA256SUMS && sha256sum -c ALIGNED_SHA256SUMS)
tar -xzf "$project_dir/data/synthetic-fixtures.tar.gz" -C "$root/fixtures"
tar -xzf "$project_dir/data/aligned-fixtures.tar.gz" -C "$root/fixtures/aligned"
printf 'Synthetic fixtures ready at %s\n' "$root/fixtures"
