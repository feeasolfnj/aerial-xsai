#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
if (( $# != 14 )); then exit 2; fi
rb=$9 mcs=${10} tb=${11} dmrs=${12} symbols=${13}
build="$XSAI_MSG3_RUN_DIR/data-build/$rb-$mcs-$tb-$dmrs-$symbols"
if [[ ! -x "$build/msg4-pdsch" ]]; then
    mkdir -p -- "$(dirname -- "$build")"
    bash "$here/run-msg4-pdsch.sh" build "$build" "$rb" "$mcs" "$tb" "$dmrs" "$symbols" >"$XSAI_MSG3_RUN_DIR/data-build-$rb-$mcs-$tb-$dmrs-$symbols.log" 2>&1
fi
export XSAI_NATIVE_DATA_DL_BUILD="$build"
exec bash "$here/run-msg4-pdsch.sh" "${@:1:8}" "${14}" --data-dedicated
