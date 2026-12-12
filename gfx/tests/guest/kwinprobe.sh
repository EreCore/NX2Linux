#!/bin/bash
# Probe of a running KWin session (started by the host, see kwintest.sh):
# processes, KWin's support information and window list, session bus names.
export DBUS_SESSION_BUS_ADDRESS=$(cat /tmp/kwin-bus) WAYLAND_DISPLAY=wayland-0 XDG_RUNTIME_DIR=/run/user/0
{
	echo "== ps"; ps -eLo pid,tid,ppid,stat,time,comm 2>&1 | awk '$5 != "00:00:00" || NR == 1'
	echo "== bus names"; qdbus6 2>&1 | grep -v '^ *:' | head -80
	echo "== KWin windows"
	cat > /tmp/kwin-list.js <<'JS'
for (const w of workspace.windowList()) print("NX2WIN " + w.resourceClass + " | " + w.caption + " | " + w.frameGeometry.x + "," + w.frameGeometry.y + " " + w.frameGeometry.width + "x" + w.frameGeometry.height + " | layer " + w.layer + " desktopWindow " + w.desktopWindow + " dock " + w.dock + " minimized " + w.minimized);
JS
	id=$(qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.loadScript /tmp/kwin-list.js nx2list 2>&1)
	echo "script id: $id"
	qdbus6 org.kde.KWin /Scripting/Script$id org.kde.kwin.Script.run 2>&1
	sleep 3
	grep NX2WIN /tmp/kwin.log
	echo "== KWin supportInformation"
	qdbus6 org.kde.KWin /KWin org.kde.KWin.supportInformation 2>&1 | head -120
} > /tmp/kwinprobe.txt 2>&1
