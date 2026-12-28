#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
ulimit -c 0

if [[ $# -ne 4 ]]; then
    printf 'Usage: %s OAI_SOURCE CAPTURE_DIR EXPECTED_CRC OUTPUT_DIR\n' "$0" >&2
    exit 2
fi
tools=$(cd -- "$(dirname -- "$0")" && pwd)
project=$(cd -- "$tools/../.." && pwd)
source "$project/scripts/env.sh"
oai=$(realpath -- "$1")
capture=$(realpath -- "$2")
out=$(realpath -m -- "$4")
[[ "$3" == 0 || "$3" == 1 ]] || { printf 'CRC expectation must be 0 or 1\n' >&2; exit 2; }
mkdir -p -- "$(dirname -- "$out")"
mkdir -- "$out"
require_fixture "$capture/iq.bin"
require_fixture "$capture/slot.bin"
require_fixture "$oai/build/nr_ulsim"

case "${XSAI_FAPI_PHY:-notebook}" in
    cuphy)
        export AERIAL_PUSCH_ASSETS=${AERIAL_PUSCH_ASSETS:-"$root/fixtures/pusch/rb4-mcs2"}
        if [[ ! -r "$AERIAL_PUSCH_ASSETS/profile.h" ]]; then
            bash "$project/scripts/setup.sh"
        fi
        bash "$project/integration/cuphy-pusch-rx/run.sh" build "$out/cuphy" >"$out/pusch-build.log" 2>&1
        export XSAI_FAPI_CUPHY_GUEST="$out/cuphy/build/cuphy_ex_pusch_rx_multi_pipe"
        ;;
    notebook)
        if [[ ! -x "$root/build/pusch-rb4-mcs2/pusch-rv64" ]]; then
            bash "$project/scripts/setup.sh"
        fi
        bash "$project/notebook/run_pusch.sh" preflight rb4-mcs2 --capture-only "$capture" >"$out/pusch-build.log" 2>&1
        ;;
    *) printf 'Unknown XSAI_FAPI_PHY %s\n' "$XSAI_FAPI_PHY" >&2; exit 2 ;;
esac
python3 "$tools/build-oai-replay.py" "$oai" "$out/oai" >"$out/oai-build.log" 2>&1

slot=$(python3 -c 'import struct,sys; print(struct.unpack("<I",open(sys.argv[1],"rb").read())[0])' "$capture/slot.bin")
export LD_LIBRARY_PATH="$oai/build${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export XSAI_FAPI_RUNNER="$tools/run-phy.sh" XSAI_FAPI_CAPTURE="$capture" XSAI_FAPI_EXPECT_CRC="$3"
export XSAI_FAPI_RESULT="$out/result.bin"
(
    cd "$oai/build"
    "$out/oai/oai-xsai-fapi-replay" -H "$slot" -z 2
) | tee "$out/mac.log"
grep -Fxq 'OAI_XSAI_FAPI_REPLAY_PASS' "$out/mac.log"
