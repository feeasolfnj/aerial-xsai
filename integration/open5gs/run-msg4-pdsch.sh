#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
source "$here/../../scripts/env.sh"

if [[ ${1:-} == build && ( $# == 2 || ( $# -ge 5 && $# -le 8 ) ) ]]; then
    build=$(realpath -m -- "$2")
    sdk=${AERIAL_SDK:-"$HOME/aerial-cuda-accelerated-ran"}
    mkdir -- "$build"
    rb=${3:-48} mcs=${4:-1} tb=${5:-225} dmrs=${6:-0x0884} symbols=${7:-13} first=${8:-1}
    python3 "$project_dir/notebook/prepare_pusch_profile.py" "$sdk" "$build/profile" --coding-only \
        --rb "$rb" --mcs "$mcs" --first "$first" --symbols "$symbols" --dmrs-mask "$dmrs" --tb-bytes "$tb"
    nb="$project_dir/notebook"
    fft="$project_dir/kernels/fft"
    cc=("${AERIAL_RV64_CXX:-riscv64-linux-gnu-g++}" -std=c++20 -O3 -static -march=rv64gc
        -mabi=lp64d -fno-strict-aliasing -ffp-contract=off)
    objects=()
    for stage in 0 1 2 9 10 11 12 13 14; do
        object="$build/coding-$stage.o"
        "${cc[@]}" -I"$build/profile" -I"$nb" -I"$project_dir/kernels/pusch" -DSTAGE="$stage" \
            -DAERIAL_CPU_STAGE_CONTEXT=aerial_msg4_coding -DAERIAL_STAGE_PREFIX=msg4_coding_ \
            -c "$nb/stage.cpp" -o "$object"
        objects+=("$object")
    done
    for stage in {3..12}; do
        object="$build/fft-$stage.o"
        "${cc[@]}" -I"$nb" -I"$fft" -DSTAGE="$stage" -DAERIAL_CPU_STAGE_CONTEXT=aerial_link_fft_context \
            -DAERIAL_STAGE_ARG=FftArg -DAERIAL_STAGE_PREFIX=fft_stage_ -c "$nb/stage.cpp" -o "$object"
        objects+=("$object")
    done
    "${cc[@]}" -I"$build/profile" -I"$fft" "$here/../cuphycontroller-scf/msg4-pdsch.cpp" \
        "$project_dir/transforms/fft.cpp" "${objects[@]}" -o "$build/msg4-pdsch"
    printf '%s\n' "$build/msg4-pdsch"
    exit 0
fi
if (( $# != 10 )); then
    printf 'Expected SFN SLOT RNTI BWP_START RB_START DATA_ID DMRS_ID SCID TX_HEX ID_HEX\n' >&2
    exit 2
fi
build=$(realpath -- "${XSAI_MSG4_BUILD:?Set XSAI_MSG4_BUILD to the standalone Msg4 PHY build}")
stage=msg4
if [[ ${10} == --dedicated ]]; then
    stage=connected-dl
    build=$(realpath -- "${XSAI_CONNECTED_DL_BUILD:?Set XSAI_CONNECTED_DL_BUILD to the dedicated PDSCH PHY build}")
elif [[ ${10} == --security ]]; then
    stage=security-dl
    build=$(realpath -- "${XSAI_NATIVE_SECURITY_BUILD:?Set the dedicated security PDSCH build}")
    set -- "${@:1:9}" --dedicated
elif [[ ${10} == --access-security ]]; then
    stage=as-security-dl
    build=$(realpath -- "${XSAI_NATIVE_AS_SECURITY_BUILD:?Set the access security PDSCH build}")
    set -- "${@:1:9}" --dedicated
elif [[ ${10} == --capability ]]; then
    stage=capability-dl
    build=$(realpath -- "${XSAI_NATIVE_CAPABILITY_BUILD:?Set the UE Capability Enquiry PDSCH build}")
    set -- "${@:1:9}" --dedicated
elif [[ ${10} == --registration ]]; then
    stage=registration-dl
    build=$(realpath -- "${XSAI_NATIVE_REGISTRATION_BUILD:?Set the Registration Accept PDSCH build}")
    set -- "${@:1:9}" --dedicated
elif [[ ${10} == --configuration ]]; then
    stage=configuration-dl
    build=$(realpath -- "${XSAI_NATIVE_CONFIGURATION_BUILD:?Set the Configuration Update Command PDSCH build}")
    set -- "${@:1:9}" --dedicated
elif [[ ${10} == --reconfiguration-head || ${10} == --reconfiguration-tail ]]; then
    stage=reconfiguration-dl
    if [[ ${10} == --reconfiguration-head ]]; then
        build=$(realpath -- "${XSAI_NATIVE_RECONFIGURATION_HEAD_BUILD:?Set the 48 RB reconfiguration PDSCH build}")
    else
        build=$(realpath -- "${XSAI_NATIVE_RECONFIGURATION_TAIL_BUILD:?Set the 6 RB reconfiguration PDSCH build}")
    fi
    set -- "${@:1:9}" --dedicated
elif [[ ${10} == --data-dedicated ]]; then
    stage=data-dl
    build=$(realpath -- "${XSAI_NATIVE_DATA_DL_BUILD:?Set the matching DRB PDSCH build}")
    set -- "${@:1:9}" --dedicated
fi
out=${XSAI_MSG3_RUN_DIR:?Set XSAI_MSG3_RUN_DIR to the native test output directory}/$stage-$1-$2
mkdir -- "$out"
guest="$build/msg4-pdsch"
args=("$build/profile" "$@")
backend=${XSAI_MSG3_BACKEND:-gem5}
if [[ "$stage" == connected-dl ]]; then backend=${XSAI_CONNECTED_DL_BACKEND:-$backend}; fi
if [[ "$stage" == security-dl ]]; then backend=${XSAI_NATIVE_SECURITY_BACKEND:-$backend}; fi
if [[ "$stage" == as-security-dl ]]; then backend=${XSAI_NATIVE_AS_SECURITY_BACKEND:-$backend}; fi
if [[ "$stage" == capability-dl ]]; then backend=${XSAI_NATIVE_CAPABILITY_DL_BACKEND:-$backend}; fi
if [[ "$stage" == registration-dl ]]; then backend=${XSAI_NATIVE_REGISTRATION_DL_BACKEND:-$backend}; fi
if [[ "$stage" == configuration-dl ]]; then backend=${XSAI_NATIVE_CONFIGURATION_DL_BACKEND:-$backend}; fi
if [[ "$stage" == reconfiguration-dl ]]; then backend=${XSAI_NATIVE_RECONFIGURATION_DL_BACKEND:-$backend}; fi
if [[ "$stage" == data-dl ]]; then backend=${XSAI_NATIVE_DATA_DL_BACKEND:-$backend}; fi
case $backend in
    qemu)
        qemu-riscv64 "$guest" "${args[@]}" >"$out/program.out"
        ;;
    gem5)
        require_gem5
        if [[ "$build" =~ [[:space:]] || "$out" =~ [[:space:]] ]]; then
            printf 'Use whitespace-free paths for the Msg4 gem5 build and output.\n' >&2
            exit 2
        fi
        cmd=("$gem5" --listener-mode=off --outdir="$out" configs/example/se.py -c "$guest"
             "--options=${args[*]}" --output=program.out --num-cpus=1 --mem-type=SimpleMemory
             --mem-size=512MB --no-pf --no-l3cache --warmup-insts-no-switch=0 --maxinsts=50000000)
        printf '%q ' "${cmd[@]}" >"$out/command.txt"
        (cd -- "$gem5_repo" && timeout "${AERIAL_GEM5_TIMEOUT:-360}" "${cmd[@]}") >"$out/simulator.log" 2>&1
        grep -Fq 'exiting with last active thread context' "$out/simulator.log"
        ;;
    *)
        printf 'XSAI_MSG3_BACKEND must be gem5 or qemu\n' >&2
        exit 2
        ;;
esac
if [[ "$stage" != msg4 ]]; then
    grep -E '^SCF_CONNECTED_DL_UE_HARQ [012]$' "$out/program.out"
    grep '^SCF_CONNECTED_DL_PHY_TB ' "$out/program.out"
else
    grep -E '^SCF_MSG4_UE_HARQ [012]$' "$out/program.out"
    if [[ -n "${XSAI_NATIVE_SRB1_RUNNER:-}" ]]; then grep '^SCF_MSG4_PHY_TB ' "$out/program.out"; fi
fi
