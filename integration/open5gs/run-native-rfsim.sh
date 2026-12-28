#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Native OAI RFsim reference with the same isolated Open5GS lab used by the CPU PHY.
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
if (( $# != 5 )); then
    printf 'Usage: unshare -Urn %s NEW_OUT OPEN5GS_YAML OAI_BUILD GNB_24RB_CONF OPEN5GS_DBCTL\n' "$0" >&2
    exit 2
fi
out=$(realpath -m -- "$1")
profile=$(realpath -- "$2")
build=$(realpath -- "$3")
template=$(realpath -- "$4")
dbctl=$(realpath -- "$5")
source "$here/core-services.sh"
ue_bin=$(realpath -- "${XSAI_RFSIM_UE_BIN:-$build/nr-uesoftmodem}")
export LD_LIBRARY_PATH="$build${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

python3 - "$template" "$out/gnb.conf" <<'PY'
from pathlib import Path
import os
import re
import sys

source, target = map(Path, sys.argv[1:])
config = source.read_text()
for key, pattern, value in (
    ("PLMN", r"\bmcc\s*=\s*208;\s*mnc\s*=\s*99;", "mcc = 999; mnc = 70;"),
    ("N2 peer", r'(\bamf_ip_address\s*=\s*\(\{\s*ipv4\s*=\s*)"[^"]+"', r'\g<1>"127.0.0.5"'),
    ("N2 bind", r'(\bGNB_IPV4_ADDRESS_FOR_NG_AMF\s*=\s*)"[^"]+"', r'\g<1>"127.0.0.2"'),
    ("N3 bind", r'(\bGNB_IPV4_ADDRESS_FOR_NGU\s*=\s*)"[^"]+"', r'\g<1>"127.0.0.2"'),
):
    config, count = re.subn(pattern, value, config)
    if count != 1:
        raise SystemExit(f"Unexpected native RFsim config field {key}")
mcs = os.environ.get("XSAI_RFSIM_UL_MCS")
if mcs:
    if not mcs.isdecimal() or not 0 <= int(mcs) <= 28:
        raise SystemExit("Invalid RFsim uplink MCS")
    config, count = re.subn(r"(\bMACRLCs\s*=\s*\(\s*\{)", rf"\1\n  ul_min_mcs = {mcs};\n  ul_max_mcs = {mcs};", config)
    if count != 1:
        raise SystemExit("Missing RFsim MACRLCs section")
target.write_text(config)
PY

# Published Open5GS lab credentials, provisioned in the isolated test database.
imsi=999700000203190
key=465b5ce8b199b49faa5f0a2ee238a6bc
opc=e8ed289deba952e4283b54e88e6183ca
bash "$dbctl" --db_uri=mongodb://127.0.0.1/open5gs add "$imsi" "$key" "$opc" >"$out/subscriber.log" 2>&1
python3 "$here/capture.py" "$out/core.pcap" >"$out/capture.log" 2>&1 &
capture=$!
pids+=("$capture")
wait_for grep -q '^CAPTURE_READY' "$out/capture.log"

unshare -n bash -c 'printf "%s\n" "$$" > "$1/ue-net.pid"; exec sleep infinity' bash "$out" &
ue_net=$!
pids+=("$ue_net")
wait_for test -s "$out/ue-net.pid"
ue_net=$(cat "$out/ue-net.pid")
ue_cmd=(nsenter -t "$ue_net" -n --)
ip link add ue-core type veth peer name ue-rf
ip link set ue-rf netns "$ue_net"
ip addr add 192.0.2.1/30 dev ue-core
ip link set ue-core up
"${ue_cmd[@]}" ip link set lo up
"${ue_cmd[@]}" ip addr add 192.0.2.2/30 dev ue-rf
"${ue_cmd[@]}" ip link set ue-rf up

gnb_args=(--rfsim -O "$out/gnb.conf")
ue_args=(--rfsim -r 24 --ssb 24 --numerology 1 -C 3604800000 --band 78
         --rfsimulator.serveraddr 192.0.2.1 --uicc0.imsi "$imsi" --uicc0.key "$key"
         --uicc0.opc "$opc" --uicc0.dnn internet --uicc0.nssai_sst 1)
if [[ ${XSAI_RFSIM_CAPTURE_IQ:-0} == 1 ]]; then
    gnb_args+=(--rfsimulator.options saviq --rfsimulator.IQfile "$out/dl.iqs")
    ue_args+=(--rfsimulator.options saviq --rfsimulator.IQfile "$out/ul.iqs")
fi
(
    cd -- "$out"
    exec setpriv --bounding-set=-sys_nice stdbuf -oL -eL "$build/nr-softmodem" "${gnb_args[@]}"
) >"$out/gnb.log" 2>&1 &
gnb=$!
pids+=("$gnb")
wait_for grep -Fq 'Received NGSetupResponse from AMF' "$out/gnb.log"
start_iq_link() {
    python3 - "$1" <<'PY' >"$out/iq-link.log" 2>&1 &
import socket
import sys
import threading


def copy(source, target):
    while data := source.recv(65536):
        target.sendall(data)
    target.shutdown(socket.SHUT_WR)


with socket.create_server(("192.0.2.1", 4162)) as ue_listener, \
     socket.create_server(("127.0.0.1", int(sys.argv[1]))) as simulator_listener:
    print("XSAI_RFSIM_IQ_LINK_READY", flush=True)
    simulator, _ = simulator_listener.accept()
    ue, _ = ue_listener.accept()
    for peer in (simulator, ue):
        peer.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    with simulator, ue:
        receive = threading.Thread(target=copy, args=(simulator, ue))
        receive.start()
        copy(ue, simulator)
        receive.join()
PY
    pids+=("$!")
    wait_for grep -qs '^XSAI_RFSIM_IQ_LINK_READY$' "$out/iq-link.log"
}
if [[ -n "${XSAI_RFSIM_BRIDGE_GUEST:-}" ]]; then
    guest=$(realpath -- "$XSAI_RFSIM_BRIDGE_GUEST")
    bridge_port=4161
    case ${XSAI_RFSIM_BRIDGE_MODE:-gem5} in
        qemu)
            ue_args+=(--rfsimulator.serverport "$bridge_port")
            qemu-riscv64 "$guest" "$bridge_port" 4043 192.0.2.1 >"$out/iq-bridge.log" 2>&1 &
            ;;
        gem5)
            source "$here/../../scripts/env.sh"
            require_gem5
            # The shim accepts the UE and relays bytes across its namespace.
            ue_args+=(--rfsimulator.serverport 4162)
            start_iq_link "$bridge_port"
            mkdir -- "$out/gem5-iq"
            (
                cd -- "$gem5_repo"
                exec "$gem5" --listener-mode=off --outdir="$out/gem5-iq" configs/example/se.py \
                    -c "$guest" "--options=$bridge_port 4043 127.0.0.1 --gem5-se" --output=program.out --num-cpus=1 \
                    --mem-type=SimpleMemory --mem-size=512MB --no-pf --no-l3cache --warmup-insts-no-switch=0 \
                    --maxinsts="${XSAI_RFSIM_MAX_INSTRUCTIONS:-4000000000}"
            ) >"$out/iq-bridge.log" 2>&1 &
            ;;
        *)
            printf 'XSAI_RFSIM_BRIDGE_MODE must be gem5 or qemu\n' >&2
            exit 2
            ;;
    esac
    iq_bridge=$!
    pids+=("$iq_bridge")
    iq_log=$out/iq-bridge.log
    if [[ -d "$out/gem5-iq" ]]; then iq_log=$out/gem5-iq/program.out; fi
    wait_for grep -qs '^XSAI_RFSIM_IQ_BRIDGE_READY$' "$iq_log" || { tail -n 25 "$out/iq-bridge.log"; exit 1; }
fi
(
    cd -- "$out"
    exec "${ue_cmd[@]}" setpriv --bounding-set=-sys_nice stdbuf -oL -eL "$ue_bin" "${ue_args[@]}"
) >"$out/ue.log" 2>&1 &
ue=$!
pids+=("$ue")

deadline=$((SECONDS + ${XSAI_RFSIM_ATTACH_TIMEOUT:-95}))
while ! "${ue_cmd[@]}" ip -4 addr show dev oaitun_ue1 2>/dev/null | grep -q 'inet 10\.45\.'; do
    if (( SECONDS >= deadline )) || ! kill -0 "$gnb" 2>/dev/null || ! kill -0 "$ue" 2>/dev/null \
        || { [[ -n ${iq_bridge:-} ]] && ! kill -0 "$iq_bridge" 2>/dev/null; }; then
        printf 'The native RFsim UE did not get its PDU Session address.\n' >&2
        tail -n 24 "$out/gnb.log" "$out/ue.log" >&2
        exit 1
    fi
    sleep .25
done
address=$("${ue_cmd[@]}" ip -4 -o addr show dev oaitun_ue1 | awk '{sub(/\/.*/, "", $4); print $4; exit}')
printf 'XSAI_RFSIM_SESSION ue=%s\n' "$address" | tee "$out/test.log"
"${ue_cmd[@]}" ip route replace 198.51.100.7/32 dev oaitun_ue1 src "$address"
"${ue_cmd[@]}" ping -I oaitun_ue1 -c 3 -W "${XSAI_RFSIM_PACKET_TIMEOUT:-5}" 198.51.100.7 | tee "$out/ping.log"
"${ue_cmd[@]}" python3 - "$address" "${XSAI_RFSIM_PACKET_TIMEOUT:-5}" <<'PY' | tee -a "$out/test.log"
import socket
import sys

with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
    client.bind((sys.argv[1], 51001))
    client.settimeout(float(sys.argv[2]))
    peer = ("198.51.100.7", 51002)
    client.sendto(b"XSAIUP", peer)
    payload, sender = client.recvfrom(1500)
    if (payload, sender) != (b"NET-OK", peer):
        raise SystemExit("Native RFsim IPv4 UDP reply differs")
print("XSAI_RFSIM_UDP_PASS tx=XSAIUP rx=NET-OK")
PY
wait_for grep -q '^DATA_NETWORK_UDP_PASS ' "$out/dn.log"
if [[ -n "${XSAI_RFSIM_BRIDGE_GUEST:-}" ]]; then
    grep -q '^XSAI_RFSIM_IQ direction=dl blocks=[1-9]' "$iq_log"
    grep -q '^XSAI_RFSIM_IQ direction=ul blocks=[1-9]' "$iq_log"
    grep '^XSAI_RFSIM_IQ direction=' "$iq_log" | tail -n 4 | tee -a "$out/test.log"
fi
sleep .25
kill -INT "$capture"
wait "$capture"
ul_hex=$(sed -nE 's/.*Bearer Context Setup: .*incoming TEID=(0x[[:xdigit:]]+).*/\1/p' "$out/gnb.log" | head -n 1)
dl_hex=$(sed -nE 's/.*PDU Session Setup Response: .*outgoing TEID=(0x[[:xdigit:]]+).*/\1/p' "$out/gnb.log" | head -n 1)
[[ -n "$ul_hex" && -n "$dl_hex" ]]
python3 "$here/verify-capture.py" "$out/core.pcap" --native-ping --ue "$address" \
    --ul-teid "$((ul_hex))" --dl-teid "$((dl_hex))" | tee "$out/capture-check.log"
printf 'XSAI_NATIVE_RFSIM_OPEN5GS_PASS gnb_pid=%s ue_pid=%s\n' "$gnb" "$ue" | tee -a "$out/test.log"
