#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
source "$here/../../scripts/env.sh"
stage=msg3
case "${1:-}" in
    --native-auth) stage=auth; shift ;;
    --native-security) stage=security-ul; shift ;;
    --native-as-security) stage=as-security-ul; shift ;;
    --native-capability) stage=capability-ul; shift ;;
    --native-registration) stage=registration-ul; shift ;;
    --native-session) stage=session-ul; shift ;;
    --native-reconfiguration) stage=reconfiguration-ul; shift ;;
    --native-data) stage=data-ul; shift ;;
esac
if (( $# != 12 && $# != 13 )); then
    printf 'Expected SFN SLOT RNTI RB MCS FIRST SYMBOLS DMRS_MASK TB_BYTES DATA_ID DMRS_ID SCID [MSG4_HEX]\n' >&2
    exit 2
fi
sfn=$1 slot=$2 rnti=$3
data_id=${10} dmrs_id=${11} scid=${12}
if (( $# == 13 )); then
    case "$stage" in
        auth) marker=SCF_AUTH_PHY_TB mode=--xsai-offline-native-auth-response ;;
        security-ul) marker=SCF_SECURITY_UL_PHY_TB mode=--xsai-offline-native-security-complete ;;
        as-security-ul) marker=SCF_AS_SECURITY_UL_PHY_TB mode=--xsai-offline-native-as-security-complete ;;
        capability-ul) marker=SCF_CAPABILITY_UL_PHY_TB mode=--xsai-offline-native-capability-response ;;
        registration-ul) marker=SCF_REGISTRATION_UL_PHY_TB mode=--xsai-offline-native-registration-response ;;
        session-ul) marker=SCF_SESSION_UL_PHY_TB mode=--xsai-offline-native-session-request ;;
        reconfiguration-ul) marker=SCF_RECONFIGURATION_UL_PHY_TB mode=--xsai-offline-native-reconfiguration-response ;;
        data-ul) marker=SCF_DATA_UL_PHY_TB mode=--xsai-offline-native-data ;;
        *) stage=srb1 marker=SCF_SRB1_PHY_TB mode=--xsai-offline-native-setup ;;
    esac
    guest=$(realpath -- "${XSAI_NATIVE_SRB1_GUEST:?Set the RV64 CPU PHY for the SRB1 grant}")
    assets=$(realpath -- "${XSAI_NATIVE_SRB1_ASSETS:?Set the SRB1 PUSCH profile}")
else
    stage=msg3 marker=SCF_MSG3_PHY_TB mode=--xsai-offline-msg3-grant
    guest=$(realpath -- "${XSAI_MSG3_GUEST:?Set XSAI_MSG3_GUEST to the RV64 CPU PHY}")
    assets=$(realpath -- "${XSAI_MSG3_ASSETS:?Set XSAI_MSG3_ASSETS to the matching PUSCH profile}")
fi
tables=$(realpath -- "${XSAI_MSG3_TABLES:?Set XSAI_MSG3_TABLES to the PDSCH tables}")
out=${XSAI_MSG3_RUN_DIR:?Set XSAI_MSG3_RUN_DIR to the native test output directory}/${stage}-${sfn}-${slot}
mkdir -- "$out"

python3 - "$assets/profile.h" "$4" "$5" "$6" "$7" "$8" "$9" <<'PY'
from pathlib import Path
import re
import sys

profile = Path(sys.argv[1]).read_text()
names = ("RB", "MCS", "AERIAL_PUSCH_FIRST_SYMBOL", "AERIAL_PUSCH_SYMBOL_COUNT", "AERIAL_PUSCH_DMRS_MASK", "A")
for key, text in zip(names, sys.argv[2:]):
    pattern = r"\b" + key + r"\s*(?:=\s*)?(0[xX][0-9a-fA-F]+|\d+)\b"
    match = re.search(pattern, profile)
    expected = int(text) * (8 if key == "A" else 1)
    if match is None or int(match[1], 0) != expected:
        raise ValueError(f"Native PUSCH grant does not match the compiled CPU profile for {key}")
PY

args=("$mode" "$assets" "$tables" "$slot" "$rnti" "$data_id" "$dmrs_id" "$scid" "$sfn")
if (( $# == 13 )); then args+=("${13}"); fi
case ${XSAI_MSG3_BACKEND:-gem5} in
    qemu)
        qemu-riscv64 "$guest" "${args[@]}" >"$out/program.out"
        ;;
    gem5)
        require_gem5
        for path in "$out" "$guest" "$assets" "$tables"; do
            [[ "$path" != *[[:space:]]* ]] || { printf 'gem5 SE path contains spaces %s\n' "$path" >&2; exit 2; }
        done
        cmd=("$gem5" --listener-mode=off --outdir="$out" configs/example/se.py -c "$guest"
             "--options=${args[*]}" --output=program.out --num-cpus=1 --mem-type=SimpleMemory
             --mem-size=512MB --no-pf --no-l3cache --warmup-insts-no-switch=0 --maxinsts=50000000)
        printf '%q ' "${cmd[@]}" >"$out/command.txt"
        (cd -- "$gem5_repo" && timeout "${AERIAL_GEM5_TIMEOUT:-150}" "${cmd[@]}") >"$out/simulator.log" 2>&1
        grep -Fq 'exiting with last active thread context' "$out/simulator.log"
        ;;
    *)
        printf 'XSAI_MSG3_BACKEND must be gem5 or qemu\n' >&2
        exit 2
        ;;
esac
grep "^$marker " "$out/program.out"
