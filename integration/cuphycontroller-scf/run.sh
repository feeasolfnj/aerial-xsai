#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
source "$here/../../scripts/env.sh"
if (( $# != 4 )) || [[ "$1" != all && "$1" != qemu && "$1" != gem5 && "$1" != build ]]; then
    printf 'Usage: %s {all|qemu|gem5|build} NEW_OUTPUT_DIR PDSCH_TABLES PDSCH_BUILD\n' "$0" >&2
    exit 2
fi
mode=$1
out=$(realpath -m -- "$2")
tables=$(realpath -- "$3")
pdsch_build=$(realpath -- "$4")
assets=$(realpath -- "${AERIAL_PUSCH_ASSETS:-$root/fixtures/pusch/rb4-mcs2}")
sdk=${AERIAL_SDK:-"$HOME/aerial-cuda-accelerated-ran"}
cuda_headers=${AERIAL_CUDA_HEADERS:-/usr/local/cuda/include}
upstream="$sdk/cuPHY-CP/cuphycontroller/examples/cuphycontroller_scf.cpp"
scf="$sdk/cuPHY-CP/scfl2adapter/lib/scf_5g_fapi"
require_fixture "$assets/profile.h"
require_fixture "$tables/table.bin"
require_fixture "$upstream"
require_fixture "$scf/scf_5g_fapi.h"
if [[ "$mode" == all || "$mode" == gem5 ]]; then
    require_gem5
    for path in "$out" "$tables" "$assets"; do
        [[ "$path" != *[[:space:]]* ]] || { printf 'gem5 SE paths must be whitespace-free: %s\n' "$path" >&2; exit 2; }
    done
fi
mkdir -- "$out"
mkdir "$out/build" "$out/build/ue-profile"
build="$out/build"
python3 "$here/adapt_controller.py" "$upstream" "$build/cuphycontroller_scf.cpp" | tee "$out/source.log"
sha256sum "$scf/scf_5g_fapi.h" | tee -a "$out/source.log"
AERIAL_XSAI_CONTROL_ROOT="$build" python3 "$project_dir/control/prepare_dci.py" "$sdk" \
    "$build/dci-tables.hpp" | tee -a "$out/source.log"
cp "$here/dl-decode-profile.h" "$build/ue-profile/profile.h"
notebook="$project_dir/notebook"
pusch="$project_dir/kernels/pusch"
pdsch="$project_dir/kernels/pdsch"
fft="$project_dir/kernels/fft"
cc=("${AERIAL_RV64_CXX:-riscv64-linux-gnu-g++}" -std=c++20 -O3 -static -march=rv64gc
    -mabi=lp64d -fno-strict-aliasing -ffp-contract=off)
api=(-I"$sdk/cuPHY/src/cuphy" -isystem "$cuda_headers" -isystem "$scf")
flags=(-I"$assets" -I"$notebook" -I"$pusch" -DAERIAL_PUSCH_RX_ONLY -DAERIAL_PUSCH_OFDM)
objects=()
access_sources=()
nas_flags=()
ip_mode=${AERIAL_SCF_IP_MODE:-0}
core_mode=${AERIAL_SCF_CORE_MODE:-0}
oai_mode=${AERIAL_SCF_OAI_MODE:-0}
if [[ "$oai_mode" != 0 && ( "$oai_mode" != 1 || "$core_mode" != 1 ) ]]; then
    printf 'AERIAL_SCF_OAI_MODE=1 requires AERIAL_SCF_CORE_MODE=1.\n' >&2
    exit 2
fi
if [[ "$core_mode" == 1 ]]; then
    ip_mode=1
    if [[ "$mode" != build ]]; then
        printf 'Open5GS mode uses build followed by the isolated core lab runner.\n' >&2
        exit 2
    fi
fi
if [[ "$ip_mode" != 0 && "$ip_mode" != 1 ]]; then
    printf 'AERIAL_SCF_IP_MODE must be 0 or 1.\n' >&2
    exit 2
fi
if [[ -n "${AERIAL_RV64_NETTLE_ROOT:-}" ]]; then
    if [[ -z "${AERIAL_OAI_ASN1_DIR:-}" ]]; then
        printf 'NAS registration requires AERIAL_OAI_ASN1_DIR.\n' >&2
        exit 2
    fi
    nettle=$(realpath -- "$AERIAL_RV64_NETTLE_ROOT")
    crypto="$nettle/usr/lib/riscv64-linux-gnu/libnettle.a"
    require_fixture "$crypto"
    require_fixture "$nettle/usr/include/nettle/aes.h"
    nas_flags=(-DAERIAL_SCF_NAS)
fi
if [[ "$ip_mode" == 1 ]]; then
    if (( ! ${#nas_flags[@]} )); then
        printf 'IP mode requires AERIAL_RV64_NETTLE_ROOT and AERIAL_OAI_ASN1_DIR.\n' >&2
        exit 2
    fi
    nas_flags+=(-DAERIAL_SCF_IP)
fi
if [[ "$core_mode" == 1 ]]; then
    nas_flags+=(-DAERIAL_SCF_CORE)
fi
if [[ "$oai_mode" == 1 ]]; then
    nas_flags+=(-DAERIAL_SCF_OAI)
fi
control_stages=(0 1 8 14 16)
if [[ -n "${AERIAL_OAI_ASN1_DIR:-}" ]]; then
    asn_dir=$(realpath -- "$AERIAL_OAI_ASN1_DIR")
    if [[ -n "${AERIAL_RV64_ASN1:-}" ]]; then
        asn_lib=$(realpath -- "$AERIAL_RV64_ASN1")
    else
        bash "$here/build-asn1.sh" "$asn_dir" "$build/asn1"
        asn_lib="$build/asn1/libasn1_nr_rrc.a"
    fi
    require_fixture "$asn_lib"
    python3 "$here/../cuphy-prach-rx/gen_tables.py" "$sdk" "$build/prach_tables.hpp"
    "${AERIAL_RV64_CC:-riscv64-linux-gnu-gcc}" -std=gnu11 -O2 -DASN_DISABLE_OER_SUPPORT "${nas_flags[@]}" \
        -I"$asn_dir" -c "$here/rrc_wire.c" -o "$build/rrc_wire.o"
    access_sources=(-DAERIAL_SCF_ACCESS "$here/access.cpp" "$build/rrc_wire.o" "$asn_lib")
    control_stages+=(2 3 4 5 6)
    if (( ${#nas_flags[@]} )); then
        access_sources+=("${nas_flags[@]}" -isystem "$nettle/usr/include" \
            "$here/registration.cpp" "$here/nas.cpp" "$crypto")
        if [[ "$ip_mode" == 1 ]]; then
            access_sources+=("$here/userplane.cpp")
        fi
        if [[ "$core_mode" == 1 ]]; then
            access_sources+=("$here/core-radio.cpp")
        fi
        sha256sum "$crypto" | tee -a "$out/source.log"
    fi
fi
for stage in {0..16}; do
    object="$build/ul-stage-$stage.o"
    "${cc[@]}" "${flags[@]}" -DSTAGE="$stage" -c "$notebook/stage.cpp" -o "$object"
    objects+=("$object")
done
for stage in 10 11 12; do
    object="$build/dl-stage-$stage.o"
    "${cc[@]}" -I"$build/ue-profile" -I"$notebook" -I"$pusch" \
        -DAERIAL_CPU_STAGE_CONTEXT=aerial_link_ue_stage_context -DAERIAL_STAGE_PREFIX=dl_decode_ \
        -DSTAGE="$stage" -c "$notebook/stage.cpp" -o "$object"
    objects+=("$object")
done
for stage in {3..12}; do
    object="$build/fft-stage-$stage.o"
    "${cc[@]}" -I"$notebook" -I"$fft" -DAERIAL_CPU_STAGE_CONTEXT=aerial_link_fft_context \
        -DAERIAL_STAGE_ARG=FftArg -DAERIAL_STAGE_PREFIX=fft_stage_ -DSTAGE="$stage" \
        -c "$notebook/stage.cpp" -o "$object"
    objects+=("$object")
done
for stage in "${control_stages[@]}"; do
    object="$build/pdcch-stage-$stage.o"
    "${cc[@]}" -I"$notebook" -I"$project_dir/kernels/control" -DAERIAL_CPU_STAGE_CONTEXT=aerial_link_dci_context \
        -DAERIAL_STAGE_ARG=Arg -DAERIAL_STAGE_PREFIX=pdcch_stage_ -DSTAGE="$stage" \
        -c "$notebook/stage.cpp" -o "$object"
    objects+=("$object")
done
"${cc[@]}" -I"$fft" -c "$project_dir/transforms/fft.cpp" -o "$build/fft.o"
objects+=("$build/fft.o")
for stage in encoder-{0..3} mapper-{0..2}; do
    object="$pdsch_build/rv64-$stage.o"
    require_fixture "$object"
    objects+=("$object")
done
"${cc[@]}" -I"$notebook" -I"$pdsch" -DAERIAL_CPU_STAGE_CONTEXT=aerial_pdsch_stage_context \
    -c "$project_dir/pdsch/tx.cpp" -o "$build/pdsch.o"
guest="$build/cuphycontroller_scf"
"${cc[@]}" "${flags[@]}" "${api[@]}" -I"$build" -DAERIAL_XSAI_CPU_OFFLINE \
    "$build/cuphycontroller_scf.cpp" "$here/controller.cpp" "$here/fapi.cpp" "$here/dci.cpp" "$here/harq.cpp" "$here/ue.cpp" "$here/radio.cpp" \
    "$project_dir/pdsch/cuphy_tx.cpp" "$build/pdsch.o" "$here/../cuphy-cpu/tensor.cpp" \
    "$here/../cuphy-pusch-rx/cpu_backend.cpp" "$notebook/pusch.cpp" \
    "${objects[@]}" "${access_sources[@]}" -o "$guest"
if [[ "$mode" == build ]]; then
    printf '%s\n' "$guest"
    exit 0
fi
args=(--xsai-offline "$assets" "$tables")
verify_log()
{
    local log=$1
    if [[ "$ip_mode" == 1 ]]; then
        grep -q '^SCF_NAS_REGISTERED ' "$log"
        grep -q '^SCF_SESSION_ACTIVE ' "$log"
        grep -q '^SCF_UPF_NEGATIVE_PASS ' "$log"
        grep -q '^XSAI_SCF_IP_SESSION_PASS ' "$log"
        return
    fi
    grep -q '^XSAI_SCF_FAPI_DCI_LINK_PASS ' "$log"
    grep -q '^XSAI_SCF_PUCCH_HARQ_PASS ' "$log"
    if (( ${#access_sources[@]} )); then
        grep -q '^XSAI_SCF_COLD_ACCESS_DATA_PASS ' "$log"
    fi
    if (( ${#nas_flags[@]} )); then
        grep -q '^XSAI_SCF_NAS_TO_DATA_PASS ' "$log"
    fi
}
if [[ "$mode" != gem5 ]]; then
    qemu-riscv64 "$guest" "${args[@]}" | tee "$out/qemu.log"
    verify_log "$out/qemu.log"
fi
if [[ "$mode" != qemu ]]; then
    dir="$out/gem5"
    mkdir "$dir"
    mailbox="$dir/iq-mailbox"
    mkdir "$mailbox"
    timeout "${AERIAL_GEM5_TIMEOUT:-1200}" qemu-riscv64 "$guest" --xsai-offline-peer "$assets" "$tables" "$mailbox" \
        >"$dir/peer.log" 2>&1 &
    peer=$!
    trap 'kill "$peer" 2>/dev/null || true; wait "$peer" 2>/dev/null || true' EXIT
    du_args=(--xsai-offline-du "$assets" "$tables" "$mailbox")
    cmd=("$gem5" --listener-mode=off --outdir="$dir" configs/example/se.py -c "$guest"
         "--options=${du_args[*]}" --output=program.out --num-cpus=1 --mem-type=SimpleMemory --mem-size=512MB
         --no-pf --no-l3cache --warmup-insts-no-switch=0)
    if (( ${#nas_flags[@]} )); then
        cmd+=(--maxinsts="${AERIAL_GEM5_MAX_INSTS:-80000000}")
    fi
    printf '%q ' "${cmd[@]}" >"$dir/command.txt"
    (cd "$gem5_repo" && ulimit -c 0 && timeout "${AERIAL_GEM5_TIMEOUT:-1200}" "${cmd[@]}") >"$dir/sim.log" 2>&1 || {
        tail -n 30 "$dir/sim.log" >&2
        if [[ -s "$dir/program.out" ]]; then cat "$dir/program.out"; fi
        if [[ -s "$dir/peer.log" ]]; then cat "$dir/peer.log"; fi
        exit 1
    }
    if ! grep -Fq 'exiting with last active thread context' "$dir/sim.log"; then
        tail -n 30 "$dir/sim.log" >&2
        if [[ -s "$dir/program.out" ]]; then cat "$dir/program.out"; fi
        exit 1
    fi
    wait "$peer" || { cat "$dir/peer.log" >&2; exit 1; }
    trap - EXIT
    cat "$dir/program.out"
    verify_log "$dir/program.out"
    if [[ "$mode" == all ]]; then
        cmp "$out/qemu.log" "$dir/program.out"
    fi
fi
