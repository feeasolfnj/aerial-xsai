#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
: "${XSAI_NATIVE_AUTH_TOOL:?Set the native authentication response helper}"
out=$(realpath -- "$XSAI_MSG3_RUN_DIR")
for decoded in "$out"/connected-dl-*/program.out; do
    if response=$(awk '/^SCF_CONNECTED_DL_PHY_TB /{print $2}' "$decoded" | "$XSAI_NATIVE_AUTH_TOOL" 2>/dev/null); then
        export XSAI_MSG3_BACKEND="${XSAI_NATIVE_AUTH_BACKEND:-$XSAI_MSG3_BACKEND}"
        exec bash "$here/run-msg3-phy.sh" --native-auth "$@" "$response"
    fi
done
printf 'No valid Open5GS authentication challenge in the live decoded dedicated downlink.\n' >&2
exit 1
