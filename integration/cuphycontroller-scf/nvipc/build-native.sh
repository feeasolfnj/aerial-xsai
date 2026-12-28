#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
if (( $# != 5 )); then
    printf 'Usage: %s NVIDIA_AERIAL OAI_GIT_CHECKOUT SIMDE_INCLUDE ASN1C NEW_OUT\n' "$0" >&2
    exit 2
fi
sdk=$(realpath -- "$1") oai=$(realpath -- "$2") simde=$(realpath -- "$3")
asn1c=$(realpath -- "$4") out=$(realpath -m -- "$5")
test -f "$simde/simde/simde-common.h"
test -x "$asn1c"
mkdir -- "$out"

oai_commit=$(git -C "$oai" rev-parse HEAD)
git -C "$sdk" rev-parse HEAD | tee "$out/aerial-source.commit"
printf '%s\n' "$oai_commit" >"$out/oai-source.commit"
mkdir "$out/oai-source"
git -C "$oai" archive "$oai_commit" | tar -x -C "$out/oai-source"

pcap=()
if [[ -n "${XSAI_PCAP_INCLUDE_DIR:-}" ]]; then
    pcap+=("-DPCAP_INCLUDE_DIR=$(realpath -- "$XSAI_PCAP_INCLUDE_DIR")")
fi
jobs=${XSAI_BUILD_JOBS:-8}
cmake -S "$here" -B "$out/nvipc" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    "-DAERIAL_SDK=$sdk" -DXSAI_NATIVE_NVIPC=ON "${pcap[@]}"
cmake --build "$out/nvipc" --target nvipc nvlog scf-nvipc-native-probe -j "$jobs"

cmake -S "$out/oai-source" -B "$out/oai" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DOAI_AERIAL=ON -DENABLE_CUDA=OFF "-DASN1C_EXEC=$asn1c" \
    "-DNVIPC_LIB=$out/nvipc/nvipc/libnvipc.so" "-DNVLOG_LIB=$out/nvipc/nvlog/libnvlog.so" \
    "-DCMAKE_CXX_FLAGS=-I$simde" \
    "-DCMAKE_C_FLAGS=-I$simde -I$sdk/cuPHY-CP/gt_common_libs/nvIPC/include -I$sdk/cuPHY/nvlog/include"
cmake --build "$out/oai" --target nr-softmodem params_libconfig -j "$jobs"
