#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
if (( $# != 2 )); then
    printf 'Usage: %s OAI_GENERATED_NR_RRC NEW_OUTPUT_DIR\n' "$0" >&2
    exit 2
fi
generated=$(realpath -- "$1")
out=$(realpath -m -- "$2")
cc=${AERIAL_RV64_CC:-riscv64-linux-gnu-gcc}
ar=${AERIAL_RV64_AR:-riscv64-linux-gnu-ar}
mkdir -- "$out"
cd "$out"
export generated cc
ar t "$generated/libasn1_nr_rrc.a" > members.txt
test -s members.txt
# Use the precise source list that the OAI x86 CMake target compiled.
xargs -P "${AERIAL_BUILD_JOBS:-8}" -n 1 sh -c '
    member=$1
    "$cc" -O2 -std=gnu11 -DASN_DISABLE_OER_SUPPORT -I"$generated" \
        -c "$generated/${member%.o}" -o "$member"
' build-one < members.txt
"$ar" rcs libasn1_nr_rrc.a @members.txt
printf 'XSAI_RV64_ASN1_READY objects=%s path=%s/libasn1_nr_rrc.a\n' "$(wc -l < members.txt)" "$out"
