#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
if (( $# != 7 )) || [[ "$1" != gem5 && "$1" != qemu ]]; then
    printf 'Usage: unshare -Urn %s {qemu|gem5} NEW_OUT ADAPTER OPEN5GS_YAML RV64_DU PUSCH_ASSETS PDSCH_TABLES\n' "$0" >&2
    exit 2
fi
mode=$1 out=$(realpath -m -- "$2") adapter=$(realpath -- "$3") profile=$(realpath -- "$4")
guest=$(realpath -- "$5") assets=$(realpath -- "$6") tables=$(realpath -- "$7")
duration=${XSAI_LAB_TIMEOUT:-1800}
source "$here/core-services.sh"
mkdir -- "$out/mailbox"

python3 "$here/capture.py" "$out/core.pcap" >"$out/capture.log" 2>&1 &
capture=$!
pids+=("$capture")
wait_for grep -q '^CAPTURE_READY' "$out/capture.log"
if [[ -n "${XSAI_OAI_MAC:-}" ]]; then
    : "${XSAI_OAI_BUILD:?Set XSAI_OAI_BUILD to the OAI runtime build directory}"
    export XSAI_OAI_SOCKET="$out/oai.sock"
    (
        cd -- "$XSAI_OAI_BUILD"
        export LD_LIBRARY_PATH="$PWD${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
        # Namespace CAP_SYS_NICE does not permit host real-time scheduling.
        exec setpriv --bounding-set=-sys_nice timeout "$duration" "$XSAI_OAI_MAC" -H 10 -z 2
    ) >"$out/oai.log" 2>&1 &
    oai=$!
    pids+=("$oai")
    wait_for test -S "$XSAI_OAI_SOCKET"
fi
export AERIAL_CORE_SOCKET="$out/radio.sock"
timeout "$duration" "$adapter" "$out/core.yaml" "$AERIAL_CORE_SOCKET" >"$out/adapter.log" 2>&1 &
core=$!
pids+=("$core")
wait_for test -S "$AERIAL_CORE_SOCKET"
timeout "$duration" qemu-riscv64 "$guest" --xsai-offline-peer "$assets" "$tables" "$out/mailbox" >"$out/peer.log" 2>&1 &
peer=$!
pids+=("$peer")
if [[ "$mode" == gem5 ]]; then
    : "${XSAI_GEM5:?Set XSAI_GEM5 to gem5.opt}"
    mkdir -- "$out/gem5"
    cmd=("$XSAI_GEM5" --listener-mode=off --outdir="$out/gem5" configs/example/se.py -c "$guest"
         "--options=--xsai-offline-du $assets $tables $out/mailbox" --output=program.out --num-cpus=1
         --mem-type=SimpleMemory --mem-size=512MB --no-pf --no-l3cache --warmup-insts-no-switch=0
         --maxinsts=150000000)
    printf '%q ' "${cmd[@]}" >"$out/gem5-command.txt"
    timeout "$duration" "${cmd[@]}" >"$out/simulator.log" 2>&1
    grep -Fq 'exiting with last active thread context' "$out/simulator.log"
    cp -- "$out/gem5/program.out" "$out/radio.log"
else
    timeout "$duration" qemu-riscv64 "$guest" --xsai-offline-du "$assets" "$tables" "$out/mailbox" >"$out/radio.log" 2>&1
fi
wait "$peer"
wait "$core"
if [[ -n "${XSAI_OAI_MAC:-}" ]]; then
    wait "$oai"
    grep -q '^XSAI_SCF_OAI_CORE_PASS ' "$out/radio.log"
    grep -q '^OPEN5GS_DL_PROBE_DELIVERED$' "$out/adapter.log"
    grep -q '^OAI_LIVE_HARQ .*feedback=NACK .*released=0$' "$out/oai.log"
    grep -q '^OAI_LIVE_HARQ .*feedback=ACK previous_round=1 .*released=1$' "$out/oai.log"
    grep -q '^OAI_LIVE_SLOT_COMPLETE .*clean=1$' "$out/oai.log"
else
    grep -q '^XSAI_SCF_OPEN5GS_RADIO_PASS' "$out/radio.log"
fi
grep -q '^XSAI_OPEN5GS_END_TO_END_PASS' "$out/adapter.log"
grep -q '^DATA_NETWORK_UDP_PASS' "$out/dn.log"
kill -INT "$capture"
wait "$capture"
read -r ue ul_teid dl_teid < <(sed -nE 's/^OPEN5GS_SESSION_PASS ue=([^ ]+).* ul_teid=([0-9]+) dl_teid=([0-9]+)$/\1 \2 \3/p' "$out/adapter.log")
python3 "$here/verify-capture.py" "$out/core.pcap" --ue "$ue" --ul-teid "$ul_teid" --dl-teid "$dl_teid" | tee "$out/capture-check.log"
cat "$out/radio.log" "$out/adapter.log" "$out/dn.log"
