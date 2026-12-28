#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
ulimit -c 0

here=$(cd -- "$(dirname -- "$0")" && pwd)
source "$here/../../scripts/env.sh"
if (( $# < 4 )); then
    printf 'Usage: %s OAI_SOURCE PHY_RESULT_DIR NEW_MAC_OUTPUT_DIR UCI_CAPTURE_DIR [...]\n' "$0" >&2
    exit 2
fi
oai=$(realpath -- "$1")
phy=$(realpath -- "$2")
out=$(realpath -m -- "$3")
shift 3
captures=()
for capture in "$@"; do
    captures+=("$(realpath -- "$capture")")
done
nfapi="$oai/nfapi/open-nFAPI"
require_fixture "$oai/build/nr_ulsim"
for i in "${!captures[@]}"; do
    require_fixture "$phy/uci-$i.bin"
    require_fixture "${captures[$i]}/schedule.bin"
    require_fixture "${captures[$i]}/uci.bin"
done
mkdir -- "$out"
gcc -O2 -ffunction-sections -fdata-sections -DMAX_NUM_CCs=1 -I"$oai" -I"$nfapi/fapi/inc" \
    -I"$nfapi/nfapi/public_inc" -I"$nfapi/common/public_inc" -I"$oai/common/utils" \
    -c "$nfapi/fapi/src/nr_fapi_p7.c" -o "$out/oai-p7.o"
python3 "$here/build-oai-replay.py" "$oai" "$out/oai" --p7-object "$out/oai-p7.o" --pusch-uci \
    >"$out/oai-build.log" 2>&1 || { tail -n 35 "$out/oai-build.log" >&2; exit 1; }
mkdir "$out/p7"
(
    cd "$oai/build"
    export LD_LIBRARY_PATH="$oai/build${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    for i in "${!captures[@]}"; do
        slot=$(python3 -c 'import struct,sys; print(struct.unpack_from("<I",open(sys.argv[1],"rb").read())[0])' "${captures[$i]}/schedule.bin")
        XSAI_FAPI_PUSCH_RESULT="$phy/uci-$i.bin" XSAI_FAPI_PUSCH_EXPECT="${captures[$i]}" \
            XSAI_FAPI_PUSCH_WIRE_OUT="$out/p7/slot-$slot.p7" "$out/oai/oai-xsai-fapi-replay" -H "$slot" -z 2
    done
) >"$out/mac.log" 2>&1 || { tail -n 30 "$out/mac.log" >&2; exit 1; }
grep '^XSAI_OAI_PUSCH_UCI_MAC_' "$out/mac.log"
[[ $(grep -c '^XSAI_OAI_PUSCH_UCI_MAC_PASS ' "$out/mac.log") == "${#captures[@]}" ]]
