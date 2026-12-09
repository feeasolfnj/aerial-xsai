#!/usr/bin/env bash
set -euo pipefail

here=$(cd -- "$(dirname -- "$0")" && pwd)
source "$here/../scripts/env.sh"
paired=${AERIAL_IQ_CORPUS:?Set AERIAL_IQ_CORPUS to your saved CUDA and Vortex capture directory}
output="$root/captures/official-tdla-rb4-mcs2"
captures=()
for snr_index in 000 003 005; do
    name="s${snr_index}_t00000"
    python3 "$here/prepare_capture.py" "$paired/rb4-mcs2-tdla/$name.npz" "$output/$name"
    captures+=("$output/$name")
done

export AERIAL_PUSCH_ASSETS="$root/fixtures/pusch/rb4-mcs2"
logs="$root/results/pusch-rb4-mcs2-paired"
export AERIAL_PUSCH_RESULT_DIR="$logs"
bash "$here/run_pusch.sh" preflight rb4-mcs2-paired --capture-only "${captures[@]}"
jobs=()
outputs=()
for capture in "${captures[@]}"; do
    dir="$logs/${capture##*/}"
    AERIAL_PUSCH_RESULT_DIR="$dir" AERIAL_GEM5_TIMEOUT="${AERIAL_GEM5_TIMEOUT:-480}" \
        bash "$here/run_pusch.sh" gem5 rb4-mcs2-paired --capture-only "$capture" &
    jobs+=("$!")
    outputs+=("$dir/gem5/program.out")
done
status=0
for job in "${jobs[@]}"; do
    if ! wait "$job"; then status=1; fi
done
if ((status)); then exit 1; fi
test "$(grep -c '^CAPTURE ' "$logs/qemu.log")" -eq "${#captures[@]}"
cat "${outputs[@]}" >"$logs/gem5-captures.out"
test "$(grep -c '^CAPTURE ' "$logs/gem5-captures.out")" -eq "${#captures[@]}"
diff -u <(sed -n 's/ rx_cycles=.*$//p' "$logs/qemu.log" | grep '^CAPTURE ') \
        <(sed -n 's/ rx_cycles=.*$//p' "$logs/gem5-captures.out" | grep '^CAPTURE ')
printf 'QEMU and gem5 returned identical CAPTURE results\n'
