#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
response=$(python3 "$here/native-data.py" "$XSAI_MSG3_RUN_DIR" "${13}" "$9")
export XSAI_MSG3_BACKEND="${XSAI_NATIVE_DATA_UL_BACKEND:-$XSAI_MSG3_BACKEND}"
exec bash "$here/run-msg3-phy.sh" --native-data "${@:1:12}" "$response"
