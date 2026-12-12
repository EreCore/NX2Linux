#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Caches that pacman's hooks build after an installation but which could not
# be built while NX2Linux's disk was made on a PC (the tools are aarch64
# programs): GSettings schemas (xdg-desktop-portal aborts without them), the
# MIME database (without it every Qt/KDE program parses the 2 MB XML source at
# start), icon theme caches, the desktop file database and fontconfig's cache.
# Runs once before the first graphical program (gfx/display.c); a new VERSION
# runs it again. Output: /var/log/nx2linux-caches.log
VERSION=1
# a machine id for D-Bus (release disks have none; see /etc/profile.d/nx2linux-first-login.sh)
[ -s /etc/machine-id ] || { dbus-uuidgen > /etc/machine-id.new 2>/dev/null && mv -f /etc/machine-id.new /etc/machine-id; }
STAMP=/var/lib/nx2linux/caches.done
[ "$(cat "$STAMP" 2>/dev/null)" = "$VERSION" ] && exit 0
mkdir -p /var/lib/nx2linux /var/log
exec >>/var/log/nx2linux-caches.log 2>&1
echo "== $(date -u +%FT%TZ) caches, version $VERSION"
errors=0
run() {
	local s=$EPOCHREALTIME
	"$@"
	local rc=$?
	if (( rc )); then
		errors=$((errors + 1))
	fi
	awk -v a="$s" -v b="$EPOCHREALTIME" -v rc=$rc -v c="$*" 'BEGIN { printf "rc=%d %.1f s: %s\n", rc, b - a, c }'
}
run glib-compile-schemas /usr/share/glib-2.0/schemas
run update-mime-database /usr/share/mime
for t in hicolor breeze breeze-dark; do
	[ -f "/usr/share/icons/$t/index.theme" ] && run gtk-update-icon-cache -q -t -f "/usr/share/icons/$t"
done
run update-desktop-database -q /usr/share/applications
run fc-cache -s
if (( errors )); then
	echo "== $errors cache errors. NX2Linux will retry on the next launch."
	exit 1
fi
printf '%s\n' "$VERSION" > "$STAMP.new" && mv -f "$STAMP.new" "$STAMP" || exit 1
echo "== $(date -u +%FT%TZ) done"
