#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
if (( $# != 3 )); then
    printf 'Usage: %s OPEN5GS_BUILD_ROOT NATIVE_OAI_RRC_ASN1 NEW_BINARY\n' "$0" >&2
    exit 2
fi
lab=$(realpath -- "$1")
asn=$(realpath -- "$2")
out=$(realpath -m -- "$3")
gcc -O2 -DAERIAL_SCF_NAS -DAERIAL_SCF_IP -I"$lab/src/lib" -I"$lab/build/lib" -I"$lab/src/lib/core" \
    -I"$lab/build/lib/core" -I"$lab/src/lib/crypt" -I"$lab/src/lib/proto" -I"$lab/src/lib/nas/5gs" -I"$lab/src/lib/nas/common" \
    -I"$asn" "$here/native-auth.c" "$here/../cuphycontroller-scf/rrc_wire.c" "$asn/libasn1_nr_rrc.a" \
    -logsnas-5gs -logsnas-common -logscrypt -logscore -lm -o "$out"
