#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# MKW Sandbox. Supply an idle sandbox SD and a directory for the evidence.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
sd=$(realpath "${1:?Sandbox SD directory}")
out=$(realpath -m "${2:?Output directory}")
mkdir -p "$out/sd/switch/NX2Linux"
cp -a --reflink=auto "$sd/switch/NX2Linux/disk" "$out/sd/switch/NX2Linux/"
chmod -R u+w "$out/sd"
export NX2SIM_SD=$out/sd NX2SIM_PROFILE=mkw
qemu=$root/toolchain/host/usr/bin/qemu-aarch64-static
ulimit -c 0
cd "$out"
guest=/usr/local/bin
suite=$root/gfx/tests/guest
NX2RUN_COPY="$suite/plasma-qa.sh=$guest/plasma-qa.sh,$suite/plasmatest.sh=$guest/plasmatest.sh" \
  timeout 120 "$qemu" -cpu cortex-a78ae "$root/build-sim/rt/nx2run" /usr/bin/true > prepare.log 2>&1
export NX2FB_REPEAT=${NX2FB_REPEAT:-2}
export NX2FB_SCRIPT="100:shot:$out/desktop.ppm;106:click:30,690;114:shot:$out/launcher.ppm;120:type:konsole\\n;156:shot:$out/konsole.ppm;160:drag:640,103,695,152;164:shot:$out/drag.ppm;170:type:/usr/local/bin/plasma-qa.sh\\n;205:chord:56,15;209:shot:$out/switch.ppm;228:shot:$out/editors.ppm;232:chord:56,62;262:shot:$out/settings-xwayland.ppm"
export NX2FB_DUMP=228
export NX2FB_CHECK=/tmp/nx2-plasma-qa-ok NX2FB_EXPECT=$'plasma-42\n'
export NX2FB_SAVE="/tmp/kwin.log=$out/kwin.log,/tmp/nx2-plasma-qa.log=$out/apps.log,/tmp/nx2-qa-dolphin.log=$out/dolphin.log,/tmp/nx2-qa-kate.log=$out/kate.log,/tmp/nx2-qa-systemsettings.log=$out/settings.log,/tmp/nx2-qa-x11.log=$out/x11.log"
timeout "$((NX2FB_REPEAT * 390))" "$qemu" -cpu cortex-a78ae "$root/build-sim/gfx/nx2fb" \
  "$guest/plasmatest.sh ''" 310 "$out/final.ppm" 2>&1 | tee run.log
