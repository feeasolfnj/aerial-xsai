#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
if (( $# != 1 )); then
    printf 'Usage: %s NEW_OPEN5GS_BUILD_ROOT\n' "$0" >&2
    exit 2
fi
root=$(realpath -m -- "$1")
mkdir -- "$root"
git clone --depth 1 --branch v2.8.0 https://github.com/open5gs/open5gs.git "$root/src"
git -C "$root/src" rev-parse HEAD > "$root/open5gs-revision.txt"
grep -Fxq 157f611a530e292e40ec50f9d23f0ef5d4fcd6a6 "$root/open5gs-revision.txt"
cp -- "$here/adapter.c" "$root/src/tests/registration/xsai-radio.c"
cat >>"$root/src/tests/registration/meson.build" <<'EOF'

xsai_radio_exe = executable('xsai-radio',
    sources : ['xsai-radio.c'],
    c_args : testunit_core_cc_flags,
    link_args : ['-Wl,--wrap=testngap_send_to_nas'],
    dependencies : libtest5gc_dep)
EOF
python3 - "$root/src/src/amf/timer.c" "${XSAI_LAB_NAS_TIMER_SECONDS:-300}" <<'PY'
from pathlib import Path
import re
import sys

path = Path(sys.argv[1])
seconds = int(sys.argv[2])
if seconds < 1:
    raise ValueError("XSAI_LAB_NAS_TIMER_SECONDS must be a positive integer")
source = path.read_text()
for timer in ("T3550", "T3555", "T3560", "T3570"):
    pattern = r"(\[AMF_TIMER_" + timer + r"\]\s*=\s*\{[^\n]*ogs_time_from_sec\()[0-9]+"
    source, count = re.subn(pattern, lambda match: f"{match[1]}{seconds}", source)
    if count != 1:
        raise ValueError(f"Unexpected timer definition {timer}")
path.write_text(source)
PY
# GCC 11 can report an array-bounds warning in the bundled libtins DHCPv6 code.
meson setup "$root/build" "$root/src" --buildtype=release -Dcpp_args=-Wno-error=array-bounds
ninja -C "$root/build" -j "${XSAI_BUILD_JOBS:-8}" tests/registration/xsai-radio src/amf/open5gs-amfd
