#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Runs in a Konsole window opened by the sandbox's application launcher.
set -euo pipefail
log=/tmp/kwin.log
result=/tmp/nx2-plasma-qa.log
exec > "$result" 2>&1
settings=/root/.config/nx2linux-qa
if [[ -f $settings ]]; then
	[[ $(kreadconfig6 --file "$settings" --group QA --key Persistent) == plasma-42 ]]
	echo 'Persistent configuration read from the previous session'
fi
kwriteconfig6 --file "$settings" --group QA --key Persistent plasma-42

windows() {
	local label=$1 script=/tmp/nx2-qa-windows.js id
	cat > "$script" <<JS
for (const w of workspace.windowList()) {
    const r = w.frameGeometry;
    print("NX2QA $label " + w.resourceClass + " | " + w.caption + " | " + r.x + "," + r.y + " | active " + w.active);
}
JS
	id=$(qdbus6 org.kde.KWin /Scripting org.kde.kwin.Scripting.loadScript "$script" "nx2-qa-$label")
	qdbus6 org.kde.KWin /Scripting/Script"$id" org.kde.kwin.Script.run
	sleep 2
	grep -F "NX2QA $label " "$log"
}

printf 'NX2Linux: KDE Kate test\n' >/tmp/NX2Linux-QA.txt
windows konsole
dolphin /root >/tmp/nx2-qa-dolphin.log 2>&1 &
dolphin=$!
kate -n /tmp/NX2Linux-QA.txt >/tmp/nx2-qa-kate.log 2>&1 &
kate=$!
sleep 48
list=$(windows editors)
printf '%s\n' "$list"
grep -qi dolphin <<< "$list"
grep -qi 'NX2Linux-QA.txt' <<< "$list"
sleep 12
windows after-close
kill "$dolphin" "$kate" 2>/dev/null || true
wait "$dolphin" "$kate" 2>/dev/null || true

systemsettings >/tmp/nx2-qa-systemsettings.log 2>&1 &
settings_pid=$!
xmessage -title 'NX2 XWayland QA' -timeout 50 'NX2Linux XWayland' >/tmp/nx2-qa-x11.log 2>&1 &
x11_pid=$!
sleep 30
list=$(windows system)
printf '%s\n' "$list"
grep -qi systemsettings <<< "$list"
grep -q 'NX2 XWayland QA' <<< "$list"
printf 'plasma-42\n' >/tmp/nx2-plasma-qa-ok
wait "$x11_pid" || true
kill "$settings_pid" 2>/dev/null || true
wait "$settings_pid" 2>/dev/null || true
