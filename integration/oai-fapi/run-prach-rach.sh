#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

here=$(cd -- "$(dirname -- "$0")" && pwd)
source "$here/../../scripts/env.sh"
if (( $# != 3 )); then
    printf 'Usage: %s OAI_SOURCE CONTROL_WORK PRACH_WORK\n' "$0" >&2
    exit 2
fi
oai=$(realpath -- "$1")
control=$(realpath -- "$2")
out=$(realpath -- "$3")
sdk=${AERIAL_SDK:-"$HOME/aerial-cuda-accelerated-ran"}
cuda_headers=${AERIAL_CUDA_HEADERS:-/usr/local/cuda/include}
nfapi="$oai/nfapi/open-nFAPI"
build="$oai/build/nfapi/open-nFAPI"
prach="$here/../cuphy-prach-rx"
fapi_includes=(-DMAX_NUM_CCs=1 -I"$oai" -I"$nfapi/fapi/inc" -I"$nfapi/nfapi/public_inc" -I"$nfapi/common/public_inc")
require_fixture "$build/common/libnfapi_common.a"
require_fixture "$out/prach_tables.hpp"
require_fixture "$out/occasions.bin"

gcc -O2 -ffunction-sections -fdata-sections "${fapi_includes[@]}" \
    -I"$oai/common/utils" -c "$nfapi/fapi/src/nr_fapi_p7.c" -o "$out/oai-p7-rach.o"
g++ -O3 -std=c++20 -ffp-contract=off -fno-strict-aliasing -Wl,--gc-sections -DAERIAL_XSAI_OAI_RACH_CHECK \
    "${fapi_includes[@]}" -I"$project_dir/kernels/control" -I"$out" \
    -I"$sdk/cuPHY/src/cuphy" -isystem "$cuda_headers" \
    "$prach/cpu_backend.cpp" "$prach/check.cpp" "$prach/../cuphy-cpu/tensor.cpp" \
    "$here/prach_rach.cpp" "$here/check_prach_rach.cpp" "$out/oai-p7-rach.o" \
    "$build/common/libnfapi_common.a" -L"$control" -Wl,-rpath,"$control" -lcontrol_xsai -o "$out/prach-oai-x86"
mkdir -p "$out/fapi-rach"
XSAI_OAI_RACH_WIRE="$out/fapi-rach" "$out/prach-oai-x86" "$out/occasions.bin" | tee "$out/oai-fapi-rach.log"
grep -q '^XSAI_OAI_PRACH_RACH_PASS batch=0 occasions=2 preambles=4 ' "$out/oai-fapi-rach.log"
grep -q '^XSAI_OAI_PRACH_RACH_PASS batch=1 occasions=1 preambles=0 ' "$out/oai-fapi-rach.log"

if [[ "${XSAI_OAI_PRACH_MAC:-0}" == 1 ]]; then
    python3 "$here/build-oai-replay.py" "$oai" "$out/prach-mac" --p7-object "$out/oai-p7-rach.o" >"$out/oai-mac-build.log" 2>&1 || {
        tail -n 30 "$out/oai-mac-build.log" >&2
        exit 1
    }
    (
        cd "$oai/build"
        export LD_LIBRARY_PATH="$oai/build${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
        for batch in 0 1; do
            XSAI_FAPI_PRACH_WIRE="$out/fapi-rach/batch-$batch-cell-41.p7" "$out/prach-mac/oai-xsai-fapi-replay" -H 10 -z 2
        done
    ) | tee "$out/oai-fapi-rach-ingress.log"
    grep -Fxq 'XSAI_OAI_PRACH_MAC_INGRESS_PASS sfn=9 slot=5 callbacks=2' "$out/oai-fapi-rach-ingress.log"
    grep -Fxq 'XSAI_OAI_PRACH_MAC_INGRESS_PASS sfn=9 slot=6 callbacks=0' "$out/oai-fapi-rach-ingress.log"
fi
