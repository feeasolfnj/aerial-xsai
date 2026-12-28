#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

here=$(cd -- "$(dirname -- "$0")" && pwd)
source "$here/../../scripts/env.sh"
if (( $# != 5 )) || [[ "$1" != all && "$1" != qemu && "$1" != gem5 ]]; then
    printf 'Usage: %s {all|qemu|gem5} NEW_OUTPUT_DIR PDSCH_WORK CONTROL_WORK GOOD_CAPTURE\n' "$0" >&2
    exit 2
fi
mode=$1
out=$(realpath -m -- "$2")
pdsch=$(realpath -- "$3")
control=$(realpath -- "$4")
capture=$(realpath -- "$5")
rx_assets=$(realpath -- "${AERIAL_PUSCH_ASSETS:-$root/fixtures/pusch/rb4-mcs2}")
rx="$project_dir/integration/cuphy-pusch-rx"
sdk=${AERIAL_SDK:-"$HOME/aerial-cuda-accelerated-ran"}
cuda_headers=${AERIAL_CUDA_HEADERS:-/usr/local/cuda/include}
cc=("${AERIAL_RV64_CXX:-riscv64-linux-gnu-g++}" -std=c++20 -O3 -static -march=rv64gc
    -mabi=lp64d -fno-strict-aliasing -ffp-contract=off)
sdk_flags=(-I"$sdk/cuPHY/src/cuphy" -isystem "$cuda_headers")
rx_flags=(-I"$rx_assets" -I"$project_dir/notebook" -I"$project_dir/kernels/pusch" -DAERIAL_PUSCH_RX_ONLY)
require_fixture "$capture/payload.bin"
require_fixture "$pdsch/run/rv64-encoder-0.o"
require_fixture "$control/rv64-stage0.o"
require_fixture "$control/control.bin"
require_fixture "$control/polar.bin"
if [[ "$mode" != qemu ]]; then
    require_gem5
    for path in "$out" "$pdsch" "$control" "$capture" "$rx_assets"; do
        [[ "$path" != *[[:space:]]* ]] || { printf 'gem5 SE paths must be whitespace-free: %s\n' "$path" >&2; exit 2; }
    done
fi
mkdir -- "$out"
bash "$rx/run.sh" build "$out/rx" >"$out/rx-build.log" 2>&1

"${cc[@]}" "${rx_flags[@]}" -c "$project_dir/notebook/pusch.cpp" -o "$out/pusch.o"
"${cc[@]}" "${rx_flags[@]}" "${sdk_flags[@]}" -c "$rx/iq_replay.cpp" -o "$out/pusch-replay.o"
"${cc[@]}" "${rx_flags[@]}" "${sdk_flags[@]}" -c "$rx/cpu_backend.cpp" -o "$out/pusch-api.o"
"${cc[@]}" -DAERIAL_CPU_STAGE_CONTEXT=aerial_pdsch_stage_context -I"$project_dir/notebook" \
    -I"$project_dir/kernels/pdsch" -c "$project_dir/pdsch/tx.cpp" -o "$out/pdsch.o"
"${cc[@]}" "${sdk_flags[@]}" -c "$project_dir/pdsch/cuphy_tx.cpp" -o "$out/pdsch-api.o"
"${cc[@]}" "${sdk_flags[@]}" -Dmain=xsai_pdsch_check_main -c "$project_dir/pdsch/check.cpp" -o "$out/pdsch-check.o"
"${cc[@]}" -DAERIAL_CPU_STAGE_CONTEXT=aerial_control_stage_context -I"$project_dir/notebook" \
    -I"$project_dir/kernels/control" -c "$project_dir/control/dispatch.cpp" -o "$out/control.o"
"${cc[@]}" -Dmain=xsai_control_replay_main -I"$project_dir/kernels/control" \
    -c "$project_dir/control/replay.cpp" -o "$out/control-replay.o"
"${cc[@]}" "${sdk_flags[@]}" -c "$here/../cuphy-cpu/tensor.cpp" -o "$out/tensor.o"

guest="$out/l1-rv64"
"${cc[@]}" "$here/main.cpp" "$out/"*.o "$out/rx/build/"stage-*.o \
    "$pdsch/run/"rv64-*.o "$control/"rv64-stage*.o -o "$guest"
slot=$(python3 -c 'import struct, sys; print(struct.unpack("<I", open(sys.argv[1], "rb").read())[0])' "$capture/slot.bin")
args=("$rx_assets" "$capture" "$slot" "$pdsch/tables" "$pdsch/fixtures" "$control/control.bin" "$control/polar.bin")

check_output() {
    grep -Fxq XSAI_L1_LINKED_REPLAY_PASS "$1"
    python3 - "$2" "$capture/payload.bin" <<'PY'
from pathlib import Path
import sys

actual, expected = map(Path, sys.argv[1:])
if actual.read_bytes() != b'\0' + expected.read_bytes():
    raise SystemExit('PUSCH CRC or TB mismatch in combined replay')
PY
}

if [[ "$mode" != gem5 ]]; then
    qemu-riscv64 "$guest" "${args[@]}" "$out/qemu-tb.bin" | tee "$out/qemu.log"
    check_output "$out/qemu.log" "$out/qemu-tb.bin"
fi
if [[ "$mode" != qemu ]]; then
    mkdir "$out/gem5"
    cmd=("$gem5" --listener-mode=off --outdir="$out/gem5" configs/example/se.py -c "$guest"
         "--options=${args[*]} $out/gem5-tb.bin" --output=program.out --num-cpus=1 --mem-type=SimpleMemory
         --mem-size=512MB --no-pf --no-l3cache --warmup-insts-no-switch=0)
    printf '%q ' "${cmd[@]}" >"$out/gem5/command.txt"
    (cd "$gem5_repo" && ulimit -c 0 && timeout "${AERIAL_GEM5_TIMEOUT:-1200}" "${cmd[@]}") >"$out/gem5/sim.log" 2>&1 || {
        tail -n 30 "$out/gem5/sim.log" >&2
        exit 1
    }
    cat "$out/gem5/program.out"
    check_output "$out/gem5/program.out" "$out/gem5-tb.bin"
    grep -Fq 'exiting with last active thread context' "$out/gem5/sim.log"
fi
