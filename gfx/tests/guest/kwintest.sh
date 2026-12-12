#!/bin/bash
# KWin on nx2drm (sandbox diagnosis).
#   $1 = extra environment (exported), $2 = DRM debug mask for the kernel log
#   (0 = off, 0x14 = KMS|ATOMIC; never run dmesg meanwhile), $3 = client command
# KWin's (and its clients') output goes to /tmp/kwin.log; the session bus
# address to /tmp/kwin-bus (for a probe started separately, gfx/tests/nx2fb
# NX2FB_PROBE: never fork a subshell here that runs on after the exec below).
if [ "${2:-0}" != 0 ]; then echo 8 > /proc/sys/kernel/printk; echo "$2" > /sys/module/drm/parameters/debug; fi
export QT_FORCE_STDERR_LOGGING=1 QT_NO_XDG_DESKTOP_PORTAL=1 $1
echo "$DBUS_SESSION_BUS_ADDRESS" > /tmp/kwin-bus
exec /usr/lib/nx2linux/nx2-desktop.sh kwin_wayland --drm --no-lockscreen --no-global-shortcuts "${3:-konsole}" 2>/tmp/kwin.log
