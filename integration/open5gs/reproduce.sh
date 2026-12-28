#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

script=$(realpath -- "${BASH_SOURCE[0]}")
repo=$(cd -- "$(dirname -- "$script")/../.." && pwd)
lab=$(realpath -m -- "${XSAI_REPRO_LAB:-$HOME/aerial-xsai-open5gs-repro}")
r="$repo/integration/open5gs"
jobs=${XSAI_BUILD_JOBS:-8}

mode=${1:-all}
usage() {
    echo 'Usage: bash integration/open5gs/reproduce.sh [all|prepare|run|verify RUN_DIR NATIVE_AUTH_HELPER]'
}
case "$mode" in
    all|prepare|run) (( $# <= 1 )) || { usage >&2; exit 2; } ;;
    verify) (( $# == 3 )) || { usage >&2; exit 2; } ;;
    -h|--help) usage; exit ;;
    *) usage >&2; exit 2 ;;
esac

if [[ "$mode" == verify ]]; then
    run=$(realpath -- "$2")
    helper=$(realpath -- "$3")
    python3 "$r/verify-native-bootstrap.py" "$run" --backend gem5
    python3 "$r/verify-native-msg3.py" "$run" --require-fronthaul --require-native-srb1 --backend gem5
    python3 "$r/verify-native-auth.py" "$run" --uci-backend gem5 --auth-backend gem5 \
        --security-backend gem5 --security-ul-backend gem5 \
        --as-security-dl-backend gem5 --as-security-ul-backend gem5 \
        --capability-dl-backend gem5 --capability-ul-backend gem5 \
        --registration-dl-backend gem5 --registration-ul-backend gem5 \
        --configuration-dl-backend gem5 --session-ul-backend gem5 --nas-extractor "$helper"
    python3 "$r/verify-native-reconfiguration.py" "$run" --dl-backend gem5 --ul-backend gem5 --helper "$helper"
    python3 "$r/verify-native-data.py" "$run" --backend gem5
    grep -Fxq SCF_NATIVE_OAI_NV_IPC_PASS "$run/phy.log"
    grep '^DATA_NETWORK_UDP_PASS ' "$run/dn.log"
    exit
fi

[[ "$repo:$lab" != *[[:space:]]* ]] || { echo 'Use Linux paths without spaces for both checkout and work directory.' >&2; exit 2; }
cd "$repo"
revision=$(git rev-parse HEAD)
export AERIAL_SDK="${AERIAL_SDK:-$lab/deps/aerial}"
export AERIAL_GEM5_REPO="${AERIAL_GEM5_REPO:-$lab/deps/gem5-xsai}"
export AERIAL_GEM5_BINARY="${AERIAL_GEM5_BINARY:-$AERIAL_GEM5_REPO/build/RISCV_MATRIX/gem5.opt}"
export AERIAL_CUDA_HEADERS="${AERIAL_CUDA_HEADERS:-$lab/deps/cuda/usr/local/cuda-13.3/targets/x86_64-linux/include}"
export AERIAL_RV64_NETTLE_ROOT="${AERIAL_RV64_NETTLE_ROOT:-$lab/deps/rv64-nettle}"
export AERIAL_XSAI_WORK="$lab/work"
export XSAI_BUILD_JOBS="$jobs"
export OPENBLAS_NUM_THREADS=1
core="$lab/core"
native="$lab/native"
pdsch="$lab/pdsch"
pd="$lab/downlink"
deps="$lab/deps"
nfs=(nrf scp udm udr ausf pcf nssf bsf upf smf amf)
gem5_revision=64fcdc7b73131d04b6b2abee5e397bd7c57633dc

if [[ "$mode" != prepare ]]; then
    for binary in mongod mongosh ip sysctl unshare setpriv python3; do
        command -v "$binary" >/dev/null || { printf 'Missing required command: %s\n' "$binary" >&2; exit 2; }
    done
    [[ -c /dev/net/tun ]] || { echo 'Missing /dev/net/tun in this Linux environment.' >&2; exit 2; }
    unshare -Urn true
fi

checkout() {
    local dest=$1 url=$2 sha=$3
    if [[ ! -e "$dest/.git" ]]; then
        git init -q "$dest"
        git -C "$dest" remote add origin "$url"
    fi
    if ! git -C "$dest" rev-parse --verify HEAD >/dev/null 2>&1; then
        git -C "$dest" fetch --depth=1 origin "$sha"
        GIT_LFS_SKIP_SMUDGE=1 git -C "$dest" checkout -q --detach FETCH_HEAD
    fi
    [[ "$(git -C "$dest" rev-parse HEAD)" == "$sha" ]] || {
        printf 'Expected %s at %s\n' "$sha" "$dest" >&2
        return 1
    }
}

fetch_package() {
    local url=$1 name=$2 sha=$3 package="$deps/packages/$2"
    mkdir -p "$deps/packages"
    if [[ ! -f "$package" ]]; then
        curl --fail --location --retry 3 --silent --show-error "$url/$name" -o "$package.part"
        printf '%s  %s\n' "$sha" "$package.part" | sha256sum -c --
        mv -- "$package.part" "$package"
    fi
    printf '%s  %s\n' "$sha" "$package" | sha256sum -c --
}

prepare_gem5() {
    if [[ -x "$AERIAL_GEM5_BINARY" ]]; then
        [[ -r "$AERIAL_GEM5_REPO/configs/example/se.py" ]] || {
            printf 'Missing configs/example/se.py in %s\n' "$AERIAL_GEM5_REPO" >&2
            return 1
        }
        return
    fi
    command -v scons >/dev/null || { echo 'Install SCons before building gem5-XSAI.' >&2; return 1; }
    checkout "$AERIAL_GEM5_REPO" https://github.com/sada22222/gem5-xsai.git "$gem5_revision"
    checkout "$AERIAL_GEM5_REPO/ext/dramsim3/DRAMsim3" https://github.com/umd-memsys/DRAMsim3.git \
        29817593b3389f1337235d63cac515024ab8fd6e
    SCONSFLAGS="${SCONSFLAGS:+$SCONSFLAGS }--ignore-style" JOBS="$jobs" \
        bash "$AERIAL_GEM5_REPO/quickstart/xsai.sh" build
}

prepare_cuda_headers() {
    local base=https://developer.download.nvidia.com/compute/cuda/repos/ubuntu2204/x86_64
    if [[ "$AERIAL_CUDA_HEADERS" == "$deps/cuda/usr/local/cuda-13.3/targets/x86_64-linux/include" && ! -f "$deps/cuda-headers-ready" ]]; then
        while read -r name sha; do
            fetch_package "$base" "$name" "$sha"
            dpkg-deb -x "$deps/packages/$name" "$deps/cuda"
        done <<'PACKAGES'
cuda-cudart-dev-13-3_13.3.29-1_amd64.deb 600e5cf3685d0afae85970ba02451358068b7b56c954999b9149900ec5d940d9
cuda-driver-dev-13-3_13.3.29-1_amd64.deb 9ff314357a66e7602d0fe9a354052f60f7571138e9d4e1e98f3dd06cd899e021
cuda-crt-13-3_13.3.33-1_amd64.deb d7a7893e49a84f7b6bfe4cdbbecbfecd4fe1f30e00cc33e2643352ea317f5be6
cccl-13-3_13.3.3.3.1-2_amd64.deb a096b6c6bf3cc3684e9cab4cc2c6ff7163aa6f152db02fcdaa06110432706b53
PACKAGES
        touch "$deps/cuda-headers-ready"
    fi
    for header in cuda.h cuda_runtime.h cuda_fp8.h nv/target crt/host_defines.h; do
        [[ -r "$AERIAL_CUDA_HEADERS/$header" ]] || {
            printf 'Missing CUDA header %s in %s\n' "$header" "$AERIAL_CUDA_HEADERS" >&2
            return 1
        }
    done
}

if [[ ( "$mode" == prepare || "$mode" == all ) && ! -f "$lab/prepared" ]]; then
    python3 -c 'import numpy, h5py' || { echo 'Install python3-numpy and python3-h5py before preparing fixtures.' >&2; exit 2; }
    if [[ -e "$core" || -e "$native" || -e "$lab/msg3" ]]; then
        printf 'A previous build is incomplete in %s. Set XSAI_REPRO_LAB to a new directory.\n' "$lab" >&2
        exit 2
    fi
    mkdir -p "$deps" "$pd"
    checkout "$AERIAL_SDK" https://github.com/NVIDIA/aerial-cuda-accelerated-ran.git 4f65f97c1d5f701ce911f7dda8f1b1f3f0c7693c
    checkout "$deps/oai" https://github.com/OPENAIRINTERFACE/openairinterface5g.git 207aac94d13e714abac8062ebf869805f2acd6dc
    checkout "$deps/simde" https://github.com/simd-everywhere/simde.git 71fd833d9666141edcd1d3c109a80e228303d8d7
    checkout "$deps/asn1c" https://github.com/mouse07410/asn1c.git 940dd5fa9f3917913fd487b13dfddfacd0ded06e
    if grep -aqm1 '^version https://git-lfs.github.com/spec/v1' "$AERIAL_SDK/testVectors/cuPhyChEstCoeffs.h5"; then
        git -C "$AERIAL_SDK" lfs pull --include='testVectors/cuPhyChEstCoeffs.h5' --exclude=''
    fi
    prepare_cuda_headers
    if [[ ! -r "$AERIAL_RV64_NETTLE_ROOT/usr/lib/riscv64-linux-gnu/libnettle.a" ]]; then
        nettle=nettle-dev_3.7.3-1build2_riscv64.deb
        fetch_package https://ports.ubuntu.com/pool/main/n/nettle "$nettle" \
            8f82f0c82eb011dceb2d7ef19a2ccdfb123e855236833cced5bd4882f7f6a344
        mkdir -p "$AERIAL_RV64_NETTLE_ROOT"
        dpkg-deb -x "$deps/packages/$nettle" "$AERIAL_RV64_NETTLE_ROOT"
    fi
    if [[ ! -x "$deps/asn1c-install/bin/asn1c" ]]; then
        (cd "$deps/asn1c" && autoreconf -iv && ./configure --prefix="$deps/asn1c-install" && make -j"$jobs" && make install)
    fi
    XSAI_LAB_NAS_TIMER_SECONDS=3600 bash "$r/build-adapter.sh" "$core"
    targets=()
    for nf in "${nfs[@]}"; do
        targets+=("src/$nf/open5gs-${nf}d")
    done
    ninja -C "$core/build" -j"$jobs" "${targets[@]}"
    mkdir -p "$core/bin"
    for nf in "${nfs[@]}"; do
        ln -s "$core/build/src/$nf/open5gs-${nf}d" "$core/bin/open5gs-${nf}d"
    done

    bash integration/cuphycontroller-scf/nvipc/build-native.sh "$AERIAL_SDK" "$deps/oai" \
        "$deps/simde" "$deps/asn1c-install/bin/asn1c" "$native"
    export AERIAL_OAI_ASN1_DIR="$native/oai/openair2/RRC/NR/MESSAGES"
    python3 pdsch/prepare.py "$AERIAL_SDK" "$pdsch"
    bash pdsch/run.sh preflight "$pdsch/tables" "$pdsch/fixtures" "$pdsch/run"
    export AERIAL_XSAI_CONTROL_ROOT="$lab/control"
    bash control/run.sh preflight uci

    python3 notebook/prepare_pusch_profile.py "$AERIAL_SDK" "$lab/msg3-profile" \
        --rb 8 --mcs 1 --first 0 --symbols 13 --dmrs-mask 0x0421 --tb-bytes 36
    python3 notebook/prepare_pusch_profile.py "$AERIAL_SDK" "$lab/srb1-profile" \
        --rb 5 --mcs 9 --first 0 --symbols 13 --dmrs-mask 0x0421 --tb-bytes 101
    AERIAL_PUSCH_ASSETS="$lab/msg3-profile" bash integration/cuphycontroller-scf/run.sh build \
        "$lab/msg3" "$pdsch/tables" "$pdsch/run"
    AERIAL_RV64_ASN1="$lab/msg3/build/asn1/libasn1_nr_rrc.a" AERIAL_PUSCH_ASSETS="$lab/srb1-profile" \
        bash integration/cuphycontroller-scf/run.sh build "$lab/srb1" "$pdsch/tables" "$pdsch/run"
    qemu-riscv64 "$lab/msg3/build/cuphycontroller_scf" --xsai-offline-prach-report |
        grep -xE 'SCF_PRACH_REPORT( [0-9]+){7}' >"$lab/prach-cell.txt"

    for entry in 'msg4 48 1 225' 'connected 19 0 66' 'security 12 0 42' 'as-security 7 0 24' \
        'capability 8 0 28' 'registration 20 0 72' 'configuration 18 0 63' \
        'reconfig-head 48 0 169' 'reconfig-tail 6 0 21' 'sib1 16 5 129 0x0244 10 2'; do
        read -r -a cfg <<<"$entry"
        bash "$r/run-msg4-pdsch.sh" build "$pd/${cfg[0]}" "${cfg[@]:1}"
    done
    libs="$core/build/lib/core:$core/build/lib/crypt:$core/build/lib/nas/common:$core/build/lib/nas/5gs"
    LD_RUN_PATH="$libs" LIBRARY_PATH="$libs${LIBRARY_PATH:+:$LIBRARY_PATH}" bash "$r/build-native-auth.sh" "$core" \
        "$AERIAL_OAI_ASN1_DIR" "$lab/native-auth"
    prepare_gem5
    printf '%s\n' "$revision" >"$lab/prepared"
    printf 'Build complete: %s\n' "$lab"
fi

[[ -f "$lab/prepared" && "$(cat "$lab/prepared")" == "$revision" && -x "$AERIAL_GEM5_BINARY" ]] || {
    echo 'Run prepare for this checkout. Use a new XSAI_REPRO_LAB when switching commits.' >&2; exit 2;
}
[[ "$mode" != prepare ]] || exit 0

export OPEN5GS_BIN="$core/bin"
export XSAI_LAB_AMF="$core/build/src/amf/open5gs-amfd"
ogs_libs=$(find "$core/build/lib" -type l -name 'libogs*.so' -printf '%h\n' | sort -u | paste -sd :)
export LD_LIBRARY_PATH="$ogs_libs:$native/nvipc/nvipc:$native/nvipc/nvlog${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export XSAI_NATIVE_DBCTL="$core/src/misc/db/open5gs-dbctl"
export XSAI_NATIVE_AUTH_TOOL="$lab/native-auth"
export XSAI_NATIVE_PRACH_REPORT="$lab/prach-cell.txt"
unset XSAI_NATIVE_MSG3_FIXTURE
export AERIAL_XSAI_CONTROL_ROOT="$lab/control"
export XSAI_MSG3_GUEST="$lab/msg3/build/cuphycontroller_scf" XSAI_MSG3_ASSETS="$lab/msg3-profile"
export XSAI_NATIVE_SRB1_GUEST="$lab/srb1/build/cuphycontroller_scf" XSAI_NATIVE_SRB1_ASSETS="$lab/srb1-profile"
export XSAI_MSG3_TABLES="$pdsch/tables"
export XSAI_MSG4_BUILD="$pd/msg4" XSAI_CONNECTED_DL_BUILD="$pd/connected"
export XSAI_NATIVE_SIB1_BUILD="$pd/sib1" XSAI_NATIVE_RAR_BUILD="$pd/capability"
export XSAI_NATIVE_SECURITY_BUILD="$pd/security" XSAI_NATIVE_AS_SECURITY_BUILD="$pd/as-security"
export XSAI_NATIVE_CAPABILITY_BUILD="$pd/capability" XSAI_NATIVE_REGISTRATION_BUILD="$pd/registration"
export XSAI_NATIVE_CONFIGURATION_BUILD="$pd/configuration"
export XSAI_NATIVE_RECONFIGURATION_HEAD_BUILD="$pd/reconfig-head" XSAI_NATIVE_RECONFIGURATION_TAIL_BUILD="$pd/reconfig-tail"
export XSAI_NATIVE_MSG3_PHY_RUNNER="$r/run-msg3-phy.sh" XSAI_NATIVE_SRB1_RUNNER="$r/run-msg3-phy.sh"
export XSAI_NATIVE_PRACH_RUNNER="$r/run-native-prach.sh" XSAI_NATIVE_BOOTSTRAP_DL_RUNNER="$r/run-native-bootstrap-pdsch.sh"
export XSAI_NATIVE_MSG4_ACK_RUNNER="$r/run-msg4-pucch.sh" XSAI_NATIVE_CONNECTED_UCI_RUNNER="$r/run-native-connected-pucch.sh"
export XSAI_NATIVE_MSG4_PDSCH_RUNNER="$r/run-msg4-pdsch.sh" XSAI_NATIVE_CONNECTED_DL_RUNNER="$r/run-msg4-pdsch.sh"
export XSAI_NATIVE_SECURITY_DL_RUNNER="$r/run-msg4-pdsch.sh" XSAI_NATIVE_AS_SECURITY_RUNNER="$r/run-msg4-pdsch.sh"
export XSAI_NATIVE_CAPABILITY_DL_RUNNER="$r/run-msg4-pdsch.sh" XSAI_NATIVE_REGISTRATION_DL_RUNNER="$r/run-msg4-pdsch.sh"
export XSAI_NATIVE_CONFIGURATION_DL_RUNNER="$r/run-msg4-pdsch.sh" XSAI_NATIVE_RECONFIGURATION_DL_RUNNER="$r/run-msg4-pdsch.sh"
export XSAI_NATIVE_AUTH_PUSCH_RUNNER="$r/run-native-auth-pusch.sh" XSAI_NATIVE_SECURITY_UL_RUNNER="$r/run-native-security-pusch.sh"
export XSAI_NATIVE_AS_SECURITY_UL_RUNNER="$r/run-native-as-security-pusch.sh" XSAI_NATIVE_CAPABILITY_UL_RUNNER="$r/run-native-capability-pusch.sh"
export XSAI_NATIVE_REGISTRATION_UL_RUNNER="$r/run-native-registration-pusch.sh" XSAI_NATIVE_SESSION_UL_RUNNER="$r/run-native-session-pusch.sh"
export XSAI_NATIVE_RECONFIGURATION_UL_RUNNER="$r/run-native-reconfiguration-pusch.sh"
export XSAI_NATIVE_DATA_UL_RUNNER="$r/run-native-data-pusch.sh" XSAI_NATIVE_DATA_DL_RUNNER="$r/run-native-data-pdsch.sh"
export XSAI_NATIVE_SSB_IQ=1 XSAI_NATIVE_CONTINUOUS_HARQ=1 XSAI_NATIVE_POST_ACK_SLOTS=500 XSAI_NATIVE_SLOTS=3400
export XSAI_NATIVE_TIMEOUT="${XSAI_NATIVE_TIMEOUT:-9900}" AERIAL_GEM5_TIMEOUT="${AERIAL_GEM5_TIMEOUT:-900}"
export XSAI_MSG3_BACKEND=gem5 XSAI_CONNECTED_UCI_BACKEND=gem5 XSAI_CONNECTED_DL_BACKEND=gem5
for stage in SSB BOOTSTRAP_DL AUTH SECURITY SECURITY_UL AS_SECURITY AS_SECURITY_UL CAPABILITY_DL CAPABILITY_UL \
    REGISTRATION_DL REGISTRATION_UL CONFIGURATION_DL SESSION_UL RECONFIGURATION_DL RECONFIGURATION_UL DATA_UL DATA_DL; do
    export "XSAI_NATIVE_${stage}_BACKEND=gem5"
done

run_parent=$(mktemp -d "$lab/run.XXXXXXXX")
run="$run_parent/lab"
printf '%s\n' "$run" >"$lab/latest-run.path"
printf 'Simulation output: %s\n' "$run"
if unshare -Urn bash "$r/run-native-probe.sh" "$run" "$core/build/configs/sample.yaml" \
    "$native/oai/nr-softmodem" "$native/oai-source/ci-scripts/conf_files/gnb-vnf.sa.band78.273prb.aerial.conf" \
    "$native/nvipc/scf-nvipc-native-probe" >"$run_parent/runner.log" 2>&1; then
    :
else
    status=$?
    printf 'Simulation exited with status %s. See %s and %s\n' "$status" "$run_parent/runner.log" "$run/phy.log" >&2
    exit "$status"
fi
bash "$script" verify "$run" "$lab/native-auth" | tee "$run/verification.log"
