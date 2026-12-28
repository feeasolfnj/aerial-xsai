#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
if (( $# < 3 )) || [[ "$1" != qemu && "$1" != gem5 ]]; then
    printf 'Usage: %s {qemu|gem5} NEW_OUTPUT_DIR TEST_VECTOR.h5 [...]\n' "$0" >&2
    exit 2
fi
export XSAI_FAPI_BACKEND=$1
out=$(realpath -m -- "$2")
shift 2
mkdir -- "$out"
bash "$here/run.sh" build "$out/cuphy" >"$out/build.log" 2>&1 || { tail -n 40 "$out/build.log" >&2; exit 1; }
export XSAI_FAPI_CUPHY_GUEST="$out/cuphy/build/cuphy_ex_pusch_rx_multi_pipe"
python3 "$here/replay_hdf5.py" "$out" "$@" | tee "$out/replay.log"
grep -q '^XSAI_CUPHY_PUSCH_HDF5_PASS ' "$out/replay.log"
