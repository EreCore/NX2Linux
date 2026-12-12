#!/bin/bash
# Checks that a release build carries nothing of the Development Bridge:
# no bridge sources in the build, no NX2_DEV_BUILD define, no bridge symbols
# or strings in the binary. Exit 1 on any finding.
set -euo pipefail
B=${1:?release build dir}
grep -qx 'NX2_PROFILE:STRING=release' "$B/CMakeCache.txt" || { echo "ERROR: not a release build"; exit 1; }
ELF=$B/NX2Linux.elf
[ -s "$ELF" ] || { echo "ERROR: NX2Linux.elf missing"; exit 1; }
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
        sys.exit("ERROR: NX2_DEV_BUILD is set")
    if "bridge" in Path(entry["file"]).parts:
        sys.exit("ERROR: bridge sources in the build")
PY
export PATH=$(dirname "$0")/../toolchain/host/usr/bin:$PATH
matches=$(strings "$ELF" | awk 'tolower($0) ~ /nx2bridge|nx2dev|development bridge|nx2_bridge_/ {print}')
[ -z "$matches" ] || { echo "ERROR: bridge strings in the binary"; exit 1; }
# bridge_list/bridge_lock: the kernel's DRM display-bridge core (drm_bridge.c,
# since nx2drm in 0.4.1), nothing of the Development Bridge
matches=$(aarch64-linux-gnu-nm "$ELF" | awk '$NF ~ /^(nx2_bridge|bridge_)/ && $NF !~ /^(bridge_list|bridge_lock)$/ {print}')
[ -z "$matches" ] || { echo "ERROR: bridge symbols"; exit 1; }
echo "OK: release build without any part of the Development Bridge ($(basename "$ELF"))"
