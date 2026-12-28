#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
if (( $# != 10 )); then exit 2; fi
case ${10} in
    sib1) build=${XSAI_NATIVE_SIB1_BUILD:?Set the 16 RB SIB1 build} ;;
    rar) build=${XSAI_NATIVE_RAR_BUILD:?Set the 8 RB RAR build} ;;
    *) exit 2 ;;
esac
export XSAI_CONNECTED_DL_BUILD="$build"
export XSAI_CONNECTED_DL_BACKEND="${XSAI_NATIVE_BOOTSTRAP_DL_BACKEND:-$XSAI_MSG3_BACKEND}"
export XSAI_MSG3_RUN_DIR="$XSAI_MSG3_RUN_DIR/bootstrap-${10}"
mkdir -p -- "$XSAI_MSG3_RUN_DIR"
exec bash "$here/run-msg4-pdsch.sh" "${@:1:9}" --dedicated
