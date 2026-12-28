#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

here=$(cd -- "$(dirname -- "$0")" && pwd)
source "$here/../../scripts/env.sh"
if (( $# != 3 )); then
    printf 'Usage: %s OAI_SOURCE CONTROL_WORK PUCCH_WORK\n' "$0" >&2
    exit 2
fi
oai=$(realpath -- "$1")
control=$(realpath -- "$2")
out=$(realpath -- "$3")
sdk=${AERIAL_SDK:-"$HOME/aerial-cuda-accelerated-ran"}
cuda_headers=${AERIAL_CUDA_HEADERS:-/usr/local/cuda/include}
nfapi="$oai/nfapi/open-nFAPI"
build="$oai/build/nfapi/open-nFAPI"
pucch="$here/../cuphy-pucch-rx"
fapi_includes=(-DMAX_NUM_CCs=1 -I"$oai" -I"$nfapi/fapi/inc" -I"$nfapi/nfapi/public_inc" -I"$nfapi/common/public_inc")
require_fixture "$build/common/libnfapi_common.a"
require_fixture "$out/pucch_tables.hpp"
require_fixture "$out/long-slots.bin"

# Use the same OAI P7 codec as the production integration, keeping only the linked UCI code.
gcc -O2 -ffunction-sections -fdata-sections "${fapi_includes[@]}" \
    -I"$oai/common/utils" -c "$nfapi/fapi/src/nr_fapi_p7.c" -o "$out/oai-p7-uci.o"
g++ -O3 -std=c++20 -ffp-contract=off -fno-strict-aliasing -Wl,--gc-sections -DAERIAL_XSAI_OAI_UCI_CHECK \
    "${fapi_includes[@]}" -I"$project_dir/kernels/control" -I"$out" \
    -I"$sdk/cuPHY/src/cuphy" -isystem "$cuda_headers" \
    "$pucch/cpu_backend.cpp" "$pucch/long_uci.cpp" "$pucch/../cuphy-cpu/uci_decoder.cpp" "$pucch/check.cpp" "$pucch/check_long.cpp" \
    "$pucch/../cuphy-cpu/tensor.cpp" "$here/pucch_uci.cpp" "$here/check_pucch_uci.cpp" "$out/oai-p7-uci.o" \
    "$build/common/libnfapi_common.a" -L"$control" -Wl,-rpath,"$control" -lcontrol_xsai -o "$out/pucch-oai-x86"
mkdir -p "$out/fapi-uci"
XSAI_OAI_UCI_WIRE="$out/fapi-uci" "$out/pucch-oai-x86" "$control/assets" "$out/slots.bin" "$out/long-slots.bin" | tee "$out/oai-fapi-uci.log"
grep -q '^XSAI_OAI_PUCCH_UCI_PASS ' "$out/oai-fapi-uci.log"
grep -q '^XSAI_CUPHY_PUCCH_LONG_PASS ' "$out/oai-fapi-uci.log"

if [[ "${XSAI_OAI_PUCCH_MAC:-0}" == 1 ]]; then
    python3 "$here/build-oai-replay.py" "$oai" "$out/pucch-mac" --p7-object "$out/oai-p7-uci.o" >"$out/oai-mac-build.log" 2>&1 || {
        tail -n 30 "$out/oai-mac-build.log" >&2
        exit 1
    }
    slots=(2 6 7 8)
    for slot in {16..19}; do
        if [[ -r "$out/fapi-uci/slot-$slot.p7" ]]; then
            slots+=("$slot")
        fi
    done
    (
        cd "$oai/build"
        export LD_LIBRARY_PATH="$oai/build${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
        for slot in "${slots[@]}"; do
            XSAI_FAPI_PUCCH_WIRE="$out/fapi-uci/slot-$slot.p7" "$out/pucch-mac/oai-xsai-fapi-replay" -H 10 -z 2
        done
    ) | tee "$out/oai-fapi-mac.log"
    grep -Eq '^XSAI_OAI_PUCCH_MAC_PASS .*slot=2 .*acked=[1-8]' "$out/oai-fapi-mac.log"
    grep -Eq '^XSAI_OAI_PUCCH_MAC_PASS .*slot=6 crc=1 .*acked=0 retried=8' "$out/oai-fapi-mac.log"
    grep -Eq '^XSAI_OAI_PUCCH_MAC_PASS .*slot=7 crc=1 .*acked=0 retried=7' "$out/oai-fapi-mac.log"
    grep -Eq '^XSAI_OAI_PUCCH_MAC_PASS .*slot=8 crc=2 harq_bits=2 ' "$out/oai-fapi-mac.log"
    if [[ -r "$out/fapi-uci/slot-19.p7" ]]; then
        grep -Eq '^XSAI_OAI_PUCCH_MAC_PASS .*slot=17 crc=0 harq_bits=6 ' "$out/oai-fapi-mac.log"
        grep -Eq '^XSAI_OAI_PUCCH_MAC_PASS .*slot=19 crc=1 harq_bits=2 acked=0 retried=2' "$out/oai-fapi-mac.log"
    fi
fi
