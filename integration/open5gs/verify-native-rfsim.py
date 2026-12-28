#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Verify a single native OAI RFsim attach and Open5GS data session."""
import argparse
import re
import runpy
from pathlib import Path


def require(pattern, text, purpose):
    match = re.search(pattern, text, re.MULTILINE | re.IGNORECASE)
    if not match:
        raise ValueError(f"Missing {purpose}")
    return match


def verify(run, bridge):
    def log(name):
        return (run / name).read_text(errors="replace")

    ue = log("ue.log")
    gnb = log("gnb.log")
    test = log("test.log")
    ping = log("ping.log")
    require(r"UE synchronized!", ue, "UE cell synchronization")
    require(r"SIB1 decoded", ue, "SIB1 IQ decode")
    require(r"RAR-Msg2 decoded", ue, "random access response")
    require(r"4-Step RA procedure succeeded", ue, "UE contention-resolution acceptance")
    rnti = require(r"UE ([\da-f]+): Received Ack of Msg4\. CBRA procedure succeeded", gnb,
                   "gNB Msg4 acknowledgement")[1]
    require(rf"RNTI {rnti}\) Received RRCSetupComplete", gnb, "same-UE RRC setup")
    require(r"Send NAS_UPLINK_DATA_REQ message\(RegistrationComplete\)", ue, "NAS Registration Complete")
    address = require(r"Received PDU Session Establishment Accept, UE IPv4: ([\d.]+)", ue,
                      "PDU Session Establishment Accept")[1]
    require(rf"^XSAI_RFSIM_SESSION ue={re.escape(address)}$", test, "UE tunnel address")
    require(r"^3 packets transmitted, 3 received, 0% packet loss", ping, "three returned ICMP echo replies")
    require(r"^XSAI_RFSIM_UDP_PASS tx=XSAIUP rx=NET-OK$", test, "UE UDP reply")
    require(rf"^DATA_NETWORK_UDP_PASS ue={re.escape(address)} ", log("dn.log"), "DN UDP receive and reply")
    require(r"^XSAI_NATIVE_RFSIM_OPEN5GS_PASS gnb_pid=\d+ ue_pid=\d+$", test, "native end-to-end result")
    ul = int(require(r"Bearer Context Setup: .*incoming TEID=(0x[\da-f]+)", gnb, "UPF TEID")[1], 0)
    dl = int(require(r"PDU Session Setup Response: .*outgoing TEID=(0x[\da-f]+)", gnb, "gNB TEID")[1], 0)
    if bridge != "direct":
        name = "gem5-iq/program.out" if bridge == "gem5" else "iq-bridge.log"
        raw = log(name)
        for direction in ("ul", "dl"):
            records = re.findall(rf"^XSAI_RFSIM_IQ direction={direction} blocks=(\d+) samples=(\d+) "
                                r"packets=(\d+) timestamp=(\d+) gaps=(\d+)$", raw, re.MULTILINE)
            if not records or int(records[-1][0]) < 250 or int(records[-1][4]) != 0:
                raise ValueError(f"Missing continuous {direction} IQ transfer through {bridge}")
            print(f"XSAI_RFSIM_IQ_VERIFIED {bridge} direction={direction} blocks={records[-1][0]} "
                  f"samples={records[-1][1]} packets={records[-1][2]} gaps={records[-1][4]}")
    capture = runpy.run_path(str(Path(__file__).with_name("verify-capture.py")))
    capture["verify"](run / "core.pcap", address, {"UL": ul, "DL": dl}, native_ping=True)
    print(f"XSAI_NATIVE_RFSIM_CHAIN_VERIFIED bridge={bridge} rnti={rnti} ue={address} "
          "search=pass ra=pass rrc=pass registration=pass pdu=pass ping=3/3 udp=bidirectional")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("--bridge", choices=("direct", "qemu", "gem5"), required=True)
    args = parser.parse_args()
    verify(args.run, args.bridge)
