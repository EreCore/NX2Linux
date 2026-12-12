#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Starts what a graphical KDE session needs on NX2Linux - the system bus and
# the login session (nx2-login1) - and then runs the given command in it,
# e.g. "startplasma-wayland" (nx2-plasma.sh) or "kwin_wayland --drm konsole".
# Load the guest locale for direct launches as well as launches from the Plus menu.
. /etc/profile.d/locale.sh
set -u
mkdir -p /run/dbus /run/user/0 && chmod 700 /run/user/0
# /tmp is mounted fresh for each boot. KWin's Xwayland wrapper expects the
# socket directory normally made by the distro's tmpfiles rules.
mkdir -p -m 1777 /tmp/.X11-unix || exit 1
bus_alive() {
	dbus-send --system --print-reply --reply-timeout=1000 --dest=org.freedesktop.DBus / org.freedesktop.DBus.GetId >/dev/null 2>&1
}
# a session that was ended (Plus > end) leaves the socket of its system bus
# behind: start a new bus unless the old one still answers
if [ -S /run/dbus/system_bus_socket ] && ! bus_alive; then
	rm -f /run/dbus/system_bus_socket
fi
if [ ! -S /run/dbus/system_bus_socket ]; then
	# --nofork in the background: a fork that goes on without exec (--fork)
	# is the one pattern NX2Linux's runtime handles badly
	dbus-daemon --system --nofork --nopidfile &
	bus_pid=$!
	for ((i = 0; i < 100; i++)); do
		[ -S /run/dbus/system_bus_socket ] && break
		kill -0 "$bus_pid" 2>/dev/null || break
		sleep 0.1
	done
	if ! bus_alive; then
		echo "nx2-desktop: system bus did not start" >&2
		exit 1
	fi
fi
has_login1() {
	dbus-send --system --print-reply --reply-timeout=1000 --dest=org.freedesktop.DBus / org.freedesktop.DBus.NameHasOwner \
		string:org.freedesktop.login1 2>/dev/null | grep -q 'boolean true'
}
if ! has_login1; then
	/usr/lib/nx2linux/nx2-login1 &
	login_pid=$!
	for ((i = 0; i < 100; i++)); do
		has_login1 && break
		kill -0 "$login_pid" 2>/dev/null || break
		sleep 0.2
	done
	if ! has_login1; then
		echo "nx2-desktop: login1 not available" >&2
		exit 1
	fi
fi
[ -s /etc/hostname ] && hostname "$(cat /etc/hostname)" 2>/dev/null
export XDG_RUNTIME_DIR=/run/user/0 XDG_SESSION_ID=1 XDG_SEAT=seat0 XDG_VTNR=1 XDG_SESSION_TYPE=wayland \
	XDG_SESSION_CLASS=user XDG_CURRENT_DESKTOP=KDE XDG_SESSION_DESKTOP=KDE KDE_FULL_SESSION=true
# Mesa without GPU and without JIT (kaiHEN allows no executable anonymous
# memory): softpipe for KWin's compositing. Qt Quick programs (Plasma's shell,
# System Settings) draw with Qt's software renderer, which is much faster
# than OpenGL on softpipe.
export GALLIUM_DRIVER=softpipe KWIN_DRM_DEVICES=/dev/dri/card0 QT_QUICK_BACKEND=software
if [[ ${NX2_MESA_SOFTPIPE:-auto} != system && ! -e $HOME/.config/nx2linux/system-mesa ]]; then
	if [[ -r /usr/lib/nx2linux/mesa.enabled && $(</usr/lib/nx2linux/mesa.enabled) == 1 ]]; then
		export PATH=/usr/lib/nx2linux/bin:$PATH
	fi
fi
# two malloc arenas per process: every further arena reserves 128 MiB of the
# image window (see gfx/display.c in NX2Linux's sources)
export MALLOC_ARENA_MAX=2
# thread stacks of 2 MiB instead of 8 (NX2Linux backs all writable memory at once)
ulimit -s 2048 2>/dev/null
# NX2Linux's session defaults first (/etc/xdg/nx2linux: autostart entries not
# needed on the console), then the system's; no desktop portal (Qt programs
# would start four portal services for nothing)
export XDG_CONFIG_DIRS=/etc/xdg/nx2linux:/etc/xdg QT_NO_XDG_DESKTOP_PORTAL=1
unset QT_QPA_PLATFORM QT_QPA_FB_FORCE_FULLSCREEN
exec "$@"
