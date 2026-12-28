#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
if (( $# != 5 )); then
    printf 'Usage: unshare -Urn %s NEW_OUT OPEN5GS_YAML NR_SOFTMODEM OAI_GNB_CONF SCF_NVIPC_NATIVE_PROBE\n' "$0" >&2
    exit 2
fi
out=$(realpath -m -- "$1") profile=$(realpath -- "$2")
gnb=$(realpath -- "$3") template=$(realpath -- "$4") probe=$(realpath -- "$5")
source "$here/core-services.sh"

prefix="xsai-native-$$"
prach_report=${XSAI_NATIVE_PRACH_REPORT:-}
if [[ -n "$prach_report" ]]; then
    prach_report=$(realpath -- "$prach_report")
fi
msg3_fixture=${XSAI_NATIVE_MSG3_FIXTURE:-}
if [[ -n "$msg3_fixture" ]]; then
    : "${prach_report:?Set XSAI_NATIVE_PRACH_REPORT before replaying Msg3}"
    msg3_fixture=$(realpath -- "$msg3_fixture")
fi
if [[ -n "${XSAI_NATIVE_MSG3_PHY_RUNNER:-}" ]]; then
    : "${prach_report:?Set XSAI_NATIVE_PRACH_REPORT before running Msg3 PHY}"
    [[ -z "$msg3_fixture" ]] || { printf 'Choose either the Msg3 fixture or the PHY runner.\n' >&2; exit 2; }
    export XSAI_NATIVE_MSG3_PHY_RUNNER
    XSAI_NATIVE_MSG3_PHY_RUNNER=$(realpath -- "$XSAI_NATIVE_MSG3_PHY_RUNNER")
    export XSAI_MSG3_RUN_DIR="$out"
fi
if [[ -n "${XSAI_NATIVE_MSG4_ACK_RUNNER:-}" ]]; then
    : "${XSAI_NATIVE_MSG3_PHY_RUNNER:?Set the Msg3 PHY runner before running Msg4 PUCCH}"
    export XSAI_NATIVE_MSG4_ACK_RUNNER
    XSAI_NATIVE_MSG4_ACK_RUNNER=$(realpath -- "$XSAI_NATIVE_MSG4_ACK_RUNNER")
fi
if [[ -n "${XSAI_NATIVE_MSG4_PDSCH_RUNNER:-}" ]]; then
    : "${XSAI_NATIVE_MSG4_ACK_RUNNER:?Set the Msg4 PUCCH runner before running Msg4 PDSCH}"
    export XSAI_NATIVE_MSG4_PDSCH_RUNNER
    XSAI_NATIVE_MSG4_PDSCH_RUNNER=$(realpath -- "$XSAI_NATIVE_MSG4_PDSCH_RUNNER")
fi
if [[ -n "${XSAI_NATIVE_PRACH_RUNNER:-}" ]]; then
    : "${prach_report:?Set XSAI_NATIVE_PRACH_REPORT for the live PRACH cell configuration}"
    export XSAI_NATIVE_PRACH_RUNNER
    XSAI_NATIVE_PRACH_RUNNER=$(realpath -- "$XSAI_NATIVE_PRACH_RUNNER")
    export XSAI_MSG3_RUN_DIR="$out"
fi
if [[ -n "${XSAI_NATIVE_SRB1_RUNNER:-}" ]]; then
    : "${XSAI_NATIVE_MSG4_PDSCH_RUNNER:?Set the Msg4 PHY runner before running SRB1}"
    : "${XSAI_NATIVE_DBCTL:?Set XSAI_NATIVE_DBCTL to the isolated Open5GS test database tool}"
    export XSAI_NATIVE_SRB1_RUNNER
    XSAI_NATIVE_SRB1_RUNNER=$(realpath -- "$XSAI_NATIVE_SRB1_RUNNER")
    bash "$XSAI_NATIVE_DBCTL" --db_uri=mongodb://127.0.0.1/open5gs add \
        999700000203190 465b5ce8b199b49faa5f0a2ee238a6bc e8ed289deba952e4283b54e88e6183ca \
        >"$out/subscriber.log" 2>&1
fi
if [[ -n "${XSAI_NATIVE_CONNECTED_DL_RUNNER:-}" ]]; then
    : "${XSAI_NATIVE_SRB1_RUNNER:?Set the SRB1 runner before the dedicated downlink runner}"
    export XSAI_NATIVE_CONNECTED_DL_RUNNER
    XSAI_NATIVE_CONNECTED_DL_RUNNER=$(realpath -- "$XSAI_NATIVE_CONNECTED_DL_RUNNER")
fi
if [[ -n "${XSAI_NATIVE_CONNECTED_UCI_RUNNER:-}" ]]; then
    : "${XSAI_NATIVE_CONNECTED_DL_RUNNER:?Set the dedicated PDSCH runner for connected UCI}"
    : "${AERIAL_XSAI_CONTROL_ROOT:?Set the Format 2 CPU build and data directory}"
    export XSAI_NATIVE_CONNECTED_UCI_RUNNER AERIAL_XSAI_CONTROL_ROOT XSAI_NATIVE_MAC_DEBUG=1
    XSAI_NATIVE_CONNECTED_UCI_RUNNER=$(realpath -- "$XSAI_NATIVE_CONNECTED_UCI_RUNNER")
fi
if [[ -n "${XSAI_NATIVE_AUTH_PUSCH_RUNNER:-}" ]]; then
    : "${XSAI_NATIVE_CONNECTED_UCI_RUNNER:?Set the connected UCI runner for authentication}"
    : "${XSAI_NATIVE_AUTH_TOOL:?Set the Open5GS authentication response helper}"
    export XSAI_NATIVE_AUTH_PUSCH_RUNNER XSAI_NATIVE_AUTH_TOOL XSAI_NATIVE_REQUEST_AUTH_UL=1
    XSAI_NATIVE_AUTH_PUSCH_RUNNER=$(realpath -- "$XSAI_NATIVE_AUTH_PUSCH_RUNNER")
    XSAI_NATIVE_AUTH_TOOL=$(realpath -- "$XSAI_NATIVE_AUTH_TOOL")
    mongosh --quiet 'mongodb://127.0.0.1/open5gs' --eval '
        const write = db.subscribers.updateOne({imsi: "999700000203190"}, {$set: {"security.sqn": NumberLong("32")}});
        if (write.matchedCount !== 1) quit(1);
    ' >"$out/auth-sqn.log" 2>&1
fi
if [[ -n "${XSAI_NATIVE_SECURITY_DL_RUNNER:-}" ]]; then
    : "${XSAI_NATIVE_AUTH_PUSCH_RUNNER:?Set the authentication runner for the security downlink}"
    : "${XSAI_NATIVE_SECURITY_BUILD:?Set the security downlink build}"
    export XSAI_NATIVE_SECURITY_DL_RUNNER XSAI_NATIVE_SECURITY_BUILD
    XSAI_NATIVE_SECURITY_DL_RUNNER=$(realpath -- "$XSAI_NATIVE_SECURITY_DL_RUNNER")
fi
if [[ -n "${XSAI_NATIVE_SECURITY_UL_RUNNER:-}" ]]; then
    : "${XSAI_NATIVE_SECURITY_DL_RUNNER:?Set the dedicated security downlink runner}"
    export XSAI_NATIVE_SECURITY_UL_RUNNER
    XSAI_NATIVE_SECURITY_UL_RUNNER=$(realpath -- "$XSAI_NATIVE_SECURITY_UL_RUNNER")
fi
python3 - "$template" "$out/gnb.conf" "$prefix" "$prach_report" "${XSAI_NATIVE_SRB1_RUNNER:-}" <<'PY'
from pathlib import Path
import os
import re
import sys

template, output, prefix, report, srb1 = sys.argv[1:]
config = Path(template).read_text()
assignments = {
    "mcc": "999",
    "mnc": "70",
    "mnc_length": "2",
    "nr_cellid": "262145L",
    "physCellId": "41",
    "amf_ip_address": '({ ipv4 = "127.0.0.5"; })',
    "GNB_IPV4_ADDRESS_FOR_NG_AMF": '"127.0.0.2"',
    "GNB_IPV4_ADDRESS_FOR_NGU": '"127.0.0.2"',
}
if report:
    tag, pci, index, root, zcz, *_ = Path(report).read_text().split()
    if tag != "SCF_PRACH_REPORT" or not all(value.isdecimal() for value in (pci, index, root, zcz)):
        raise ValueError("Invalid XSAI PRACH report")
    assignments.update({
        "physCellId": pci,
        "prach_ConfigurationIndex": index,
        "prach_RootSequenceIndex": root,
        "zeroCorrelationZoneConfig": zcz,
        "dl_UL_TransmissionPeriodicity": "7",
        "nrofDownlinkSlots": "5",
        "nrofDownlinkSymbols": "0",
        "nrofUplinkSlots": "15",
        "nrofUplinkSymbols": "0",
    })
if srb1:
    # Reserve a large enough first scheduled TB for one complete SRB1 PDU.
    # The Msg3 allocator has separate MCS selection.
    assignments["ul_max_mcs"] = "9"
    config, count = re.subn(r"(\bul_max_mcs\s*=\s*[^;]+;)", r"ul_min_mcs = 9;\n  \1", config)
    if count != 1:
        raise ValueError("Missing native OAI uplink MCS configuration")
if os.environ.get("XSAI_NATIVE_MAC_DEBUG") == "1":
    config, count = re.subn(r"(\blog_config\s*:\s*\{)", r'\1\n  nr_mac_log_level = "debug";', config)
    if count != 1:
        raise ValueError("Missing log_config in the native OAI config")
for name, value in assignments.items():
    pattern = r"(\b" + name + r"\s*=\s*)" + (r"\(\{[^}]*\}\)" if name == "amf_ip_address" else r"[^;]+")
    config, count = re.subn(pattern, lambda match: match[1] + value, config)
    if count != 1:
        raise ValueError(f"Unexpected OAI config field {name}")

config, count = re.subn(
    r'(tr_s_preference\s*=\s*"aerial";)',
    lambda match: match[1] + f'\n  tr_s_shm_prefix = "{prefix}";\n  tr_s_poll_core = -1;',
    config,
)
if count != 1:
    raise ValueError("Missing Aerial transport in OAI config")
Path(output).write_text(config)
PY

python3 "$here/capture.py" "$out/core.pcap" >"$out/capture.log" 2>&1 &
capture=$!
pids+=("$capture")
wait_for grep -q '^CAPTURE_READY' "$out/capture.log"

probe_args=("$prefix" "$out/fapi.bin" "${XSAI_NATIVE_SLOTS:-3400}")
if [[ -n "$prach_report" ]]; then probe_args+=("$prach_report"); fi
if [[ -n "$msg3_fixture" ]]; then probe_args+=("$msg3_fixture"); fi
duration=${XSAI_NATIVE_TIMEOUT:-180}
timeout "$duration" "$probe" "${probe_args[@]}" >"$out/phy.log" 2>&1 &
phy=$!
pids+=("$phy")
wait_for grep -q '^SCF_NATIVE_NVIPC_READY' "$out/phy.log"
(
    cd -- "$out"
    export LD_LIBRARY_PATH="$(dirname -- "$gnb")${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    exec setpriv --bounding-set=-sys_nice timeout --kill-after=5 "$((duration + 5))" "$gnb" -O "$out/gnb.conf" --nfapi AERIAL
) >"$out/gnb.log" 2>&1 &
oai=$!
pids+=("$oai")
wait_for grep -Fq 'gNB-N2 accepted' "$out/amf.log"
wait_for grep -Fq 'Received NGSetupResponse from AMF' "$out/gnb.log"
wait "$phy"
kill -INT "$capture"
wait "$capture"
grep -q '^SCF_NATIVE_OAI_NV_IPC_PASS$' "$out/phy.log"
if [[ -n "$prach_report" ]]; then
    grep -Fq 'initiating RA procedure' "$out/gnb.log"
    grep -q '^SCF_NATIVE_MSG3_GRANT ' "$out/phy.log"
fi
if [[ -n "${XSAI_NATIVE_PRACH_RUNNER:-}" ]]; then
    grep -q '^SCF_NATIVE_PRACH_PHY ' "$out/phy.log"
fi
if [[ -n "${XSAI_NATIVE_MSG3_PHY_RUNNER:-}" ]]; then
    grep -q '^SCF_NATIVE_MSG3_PHY_RX ' "$out/phy.log"
fi
if [[ -n "${XSAI_NATIVE_MSG4_PDSCH_RUNNER:-}" ]]; then
    grep -q '^SCF_NATIVE_MSG4_PHY_DECISION .* feedback=0$' "$out/phy.log"
fi
if [[ -n "${XSAI_NATIVE_SRB1_RUNNER:-}" ]]; then
    grep -q '^SCF_NATIVE_SRB1_PHY_RX ' "$out/phy.log"
    wait_for grep -Fq 'Received RRCSetupComplete' "$out/gnb.log"
    wait_for grep -Fiq 'Registration request' "$out/amf.log"
fi
if [[ -n "${XSAI_NATIVE_AUTH_PUSCH_RUNNER:-}" ]]; then
    grep -q '^SCF_NATIVE_AUTH_PHY_RX ' "$out/phy.log"
fi
if [[ -n "$msg3_fixture${XSAI_NATIVE_MSG3_PHY_RUNNER:-}" ]]; then
    ack_source=FIXTURE
    if [[ -n "${XSAI_NATIVE_MSG4_ACK_RUNNER:-}" ]]; then ack_source=PHY; fi
    grep -q "^SCF_NATIVE_MSG4_${ack_source}_ACK " "$out/phy.log"
    wait_for grep -Fq 'CBRA procedure succeeded' "$out/gnb.log"
    grep -F 'CBRA procedure succeeded' "$out/gnb.log"
fi
grep -F 'Received NGSetupResponse from AMF' "$out/gnb.log"
grep '^SCF_NATIVE_' "$out/phy.log"
