#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

if [[ $# -ne 3 ]]; then
    printf 'Usage: %s CAPTURE_DIR SLOT RESULT_FILE\n' "$0" >&2
    exit 2
fi
project=$(cd -- "$(dirname -- "$0")/../.." && pwd)
source "$project/scripts/env.sh"
guest="$root/build/pusch-rb4-mcs2/pusch-rv64"
assets="$root/fixtures/pusch/rb4-mcs2"
capture=$(realpath -- "$1")
result=$(realpath -m -- "$3")
args=("$assets" --decode-iq "$capture" "$2" "$result")
marker='^XSAI_PUSCH '
if [[ -n "${XSAI_FAPI_CUPHY_GUEST:-}" ]]; then
    guest=$XSAI_FAPI_CUPHY_GUEST
    assets=${AERIAL_PUSCH_ASSETS:-$assets}
    args=(--xsai-decode-iq "$assets" "$capture" "$2" "$result")
    marker='^XSAI_CUPHY_FAPI_RX '
fi
require_fixture "$guest"

case "${XSAI_FAPI_BACKEND:-gem5}" in
    qemu) exec qemu-riscv64 "$guest" "${args[@]}" ;;
    gem5)
        require_gem5
        # se.py splits the guest argument string on spaces.
        for arg in "${args[@]}"; do
            [[ "$arg" != *[[:space:]]* ]] || { printf 'gem5 SE paths must be whitespace-free: %s\n' "$arg" >&2; exit 2; }
        done
        out=$(mktemp -d "${result}.gem5.XXXXXX")
        ( cd "$gem5_repo"; ulimit -c 0
          timeout "${AERIAL_GEM5_TIMEOUT:-600}" "$gem5" --listener-mode=off --outdir="$out" \
              configs/example/se.py -c "$guest" --options="${args[*]}" --output=program.out \
              --num-cpus=1 --mem-type=SimpleMemory --mem-size=512MB --no-pf --no-l3cache \
              --warmup-insts-no-switch=0 ) >"$out/sim.log" 2>&1 || { tail -n 30 "$out/sim.log" >&2; exit 1; }
        grep -Fq 'exiting with last active thread context' "$out/sim.log"
        grep "$marker" "$out/program.out"
        printf 'GEM5_OUT %s\n' "$out"
        ;;
    *) printf 'Unknown XSAI_FAPI_BACKEND %s\n' "$XSAI_FAPI_BACKEND" >&2; exit 2 ;;
esac
