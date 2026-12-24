#!/bin/bash
# Checks that a release build carries nothing of the Development Bridge:
# no bridge sources in the build, no NX2_DEV_BUILD define, no bridge symbols
# or strings in the binary. Exit 1 on any finding.
set -euo pipefail
B=${1:?release build dir}
grep -qx 'NX2_PROFILE:STRING=release' "$B/CMakeCache.txt" || { echo "ERROR: not a release build"; exit 1; }
ELF=$B/NX2PC.elf
[ -s "$ELF" ] || { echo "ERROR: NX2PC.elf missing"; exit 1; }
python3 - "$B/compile_commands.json" <<'PY'
import json
from pathlib import Path
import shlex
import sys

entries = json.loads(Path(sys.argv[1]).read_text())
if not entries:
    sys.exit("ERROR: empty compile database")
for entry in entries:
    args = entry.get("arguments") or shlex.split(entry["command"])
    if any(arg.startswith("-DNX2_DEV_BUILD") for arg in args):
        sys.exit("ERROR: NX2_DEV_BUILD defined")
    if "bridge" in Path(entry["file"]).parts:
        sys.exit("ERROR: bridge sources in the build")
    if any(arg.startswith("-DNX2_LOCAL_TEST_APP") for arg in args):
        sys.exit("ERROR: NX2_LOCAL_TEST_APP (nx2test) defined")
    if "nx2test" in Path(entry["file"]).parts:
        sys.exit("ERROR: nx2test sources in the build")
PY
export PATH=$(dirname "$0")/../toolchain/host/usr/bin:$PATH
matches=$(strings "$ELF" | awk 'tolower($0) ~ /nx2bridge|nx2dev|development bridge|nx2_bridge_/ {print}')
[ -z "$matches" ] || { echo "ERROR: bridge strings in the binary"; exit 1; }
# bridge_list/bridge_lock: the kernel's DRM display-bridge core (drm_bridge.c,
# since nx2drm in 0.4.1), nothing of the Development Bridge
matches=$(aarch64-linux-gnu-nm "$ELF" | awk '$NF ~ /^(nx2_bridge|bridge_)/ && $NF !~ /^(bridge_list|bridge_lock)$/ {print}')
[ -z "$matches" ] || { echo "ERROR: bridge symbols"; exit 1; }
grep -qx 'NX2_LOCAL_TEST_APP:BOOL=OFF' "$B/CMakeCache.txt" || { echo "ERROR: NX2_LOCAL_TEST_APP is not OFF"; exit 1; }
grep -qx 'local_test=OFF' "$B/kernel/overlay-mesa.txt" 2>/dev/null || { echo "ERROR: guest overlay built with test tools"; exit 1; }
matches=$(strings "$ELF" | awk '/nx2-test|nx2test|nx2-gpu-demo|nx2-gl-check/ {print}')
[ -z "$matches" ] || { echo "ERROR: test tool strings in the binary"; exit 1; }
echo "OK: release build without Development Bridge or test tools ($(basename "$ELF"))"
