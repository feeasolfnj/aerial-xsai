# SPDX-License-Identifier: Apache-2.0
# Sourced by a lab runner after assigning here, out and profile.
bin=${OPEN5GS_BIN:-/usr/local/bin}
if [[ "$(readlink /proc/self/ns/net)" == "$(readlink /proc/1/ns/net)" ]] || (( EUID != 0 )); then
    printf 'Run this test under unshare -Urn to isolate network state.\n' >&2
    exit 2
fi
mkdir -- "$out"
mkdir -- "$out/mongo"
ulimit -c 0
pids=()
cleanup() {
    for (( i=${#pids[@]}-1; i>=0; --i )); do kill "${pids[i]}" 2>/dev/null || true; done
    for pid in "${pids[@]}"; do wait "$pid" 2>/dev/null || true; done
}
trap cleanup EXIT
wait_for() {
    for (( i=0; i<150; ++i )); do
        "$@" && return
        sleep 0.1
    done
    return 1
}

ip link set lo up
ip tuntap add dev ogstun mode tun
ip addr add 10.45.0.1/16 dev ogstun
ip -6 addr add 2001:db8:cafe::1/48 dev ogstun
ip link set ogstun up
sysctl -qw net.ipv4.ip_forward=1
unshare -n bash -c '
    set -euo pipefail
    printf "%s\n" "$$" > "$1/dn.pid"
    while [[ ! -e "$1/dn.link" ]]; do sleep 0.05; done
    ip link set lo up
    ip address add 198.51.100.7/24 dev dn-end
    ip link set dn-end up
    ip route add 10.45.0.0/16 via 198.51.100.1
    exec python3 "$2/data-network.py"
' bash "$out" "$here" >"$out/dn.log" 2>&1 &
pids+=("$!")
wait_for test -s "$out/dn.pid"
ip link add dn-core type veth peer name dn-end
ip link set dn-end netns "$(cat "$out/dn.pid")"
ip addr add 198.51.100.1/24 dev dn-core
ip link set dn-core up
touch "$out/dn.link"
wait_for grep -q '^DATA_NETWORK_READY' "$out/dn.log"

mongod --bind_ip 127.0.0.1 --nounixsocket --dbpath "$out/mongo" --logpath "$out/mongo.log" >"$out/mongo.stdout" 2>&1 &
pids+=("$!")
mongo_ready() { timeout 1 bash -c 'exec 3<>/dev/tcp/127.0.0.1/27017' 2>/dev/null; }
wait_for mongo_ready
awk '
    /^  freeDiameter:/ { skip = 1; next }
    skip && /^    / { next }
    { skip = 0; print }
' "$profile" >"$out/core.yaml"
for nf in nrf scp udm udr ausf pcf nssf bsf upf smf amf; do
    executable="$bin/open5gs-${nf}d"
    if [[ "$nf" == amf && -n "${XSAI_LAB_AMF:-}" ]]; then
        executable=$XSAI_LAB_AMF
    fi
    "$executable" -c "$out/core.yaml" >"$out/$nf.log" 2>&1 &
    pids+=("$!")
    wait_for grep -Fq 'initialize...done' "$out/$nf.log"
    if [[ "$nf" != nrf && "$nf" != upf ]]; then
        wait_for grep -Fq 'NF registered' "$out/$nf.log"
    fi
done
wait_for grep -q 'ngap_server' "$out/amf.log"
wait_for grep -qi 'PFCP associated' "$out/smf.log"
