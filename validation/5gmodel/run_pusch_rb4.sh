#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

if [[ $# -ne 3 ]]; then
    printf 'Usage: %s NR_MATLAB_DIR CAPTURE_DIR NEW_OUTPUT_DIR\n' "$0" >&2
    exit 2
fi
here=$(cd -- "$(dirname -- "$0")" && pwd)
project=$(cd -- "$here/../.." && pwd)
source "$project/scripts/env.sh"
model=$(realpath -- "$1")
capture=$(realpath -- "$2")
out=$(realpath -m -- "$3")
for path in "$capture" "$out"; do
    if [[ "$path" =~ [[:space:]] ]]; then
        printf 'Use capture and output paths without spaces for gem5 SE.\n' >&2
        exit 2
    fi
done
assets="$root/fixtures/pusch/rb4-mcs2"
require_fixture "$assets/profile.h"
require_gem5
require_fixture "$capture/iq.bin"
require_fixture "$capture/payload.bin"
mkdir -- "$out"
mkdir -- "$out/official" "$out/xsai"

slot=$(python3 -c 'import struct,sys; print(struct.unpack("<I", open(sys.argv[1], "rb").read())[0])' "$capture/slot.bin")
export PUSCH_5GMODEL="$model" PUSCH_ASSETS="$assets" PUSCH_CAPTURE="$capture" PUSCH_REFERENCE="$out/official"
export PUSCH_REFERENCE_SCRIPT="$here" AERIAL_PUSCH_RESULT_DIR="$out"
export AERIAL_PUSCH_ASSETS="$assets" AERIAL_PUSCH_TIME_DOMAIN=0
octave-cli --quiet --no-init-file --no-site-file \
    --eval 'addpath(getenv("PUSCH_REFERENCE_SCRIPT")); reference_pusch_rb4(getenv("PUSCH_5GMODEL"), getenv("PUSCH_ASSETS"), getenv("PUSCH_CAPTURE"), getenv("PUSCH_REFERENCE"))' \
    | tee "$out/official.log"
bash "$project/notebook/run_pusch.sh" preflight rb4-mcs2 --rv0-only > "$out/preflight.log"
bash "$project/notebook/run_pusch.sh" gem5 rb4-mcs2 --decode-iq "$capture" "$slot" \
    "$out/xsai/result.bin" "$out/xsai"
python3 "$here/compare_pusch_rb4.py" "$capture" "$out/official" "$out/xsai" | tee "$out/comparison.json"
