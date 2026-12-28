#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
run=$(realpath -- "$XSAI_MSG3_RUN_DIR")
challenge=("$run"/connected-dl-*/program.out)
query=("$run"/capability-dl-*/program.out)
response=$({
    sed -n 's/^SCF_CONNECTED_DL_PHY_TB //p' "${challenge[0]}"
    sed -n 's/^SCF_CONNECTED_DL_PHY_TB //p' "${query[0]}"
} | "$XSAI_NATIVE_AUTH_TOOL" --capability-response)
test -n "$response"
export XSAI_MSG3_BACKEND="${XSAI_NATIVE_CAPABILITY_UL_BACKEND:-$XSAI_MSG3_BACKEND}"
exec bash "$here/run-msg3-phy.sh" --native-capability "$@" "$response"
