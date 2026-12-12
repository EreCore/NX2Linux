#!/bin/bash
# KDE Plasma session on nx2drm (sandbox diagnosis): $1 = extra environment.
# Output of the whole session: /tmp/kwin.log; session bus: /tmp/kwin-bus
# (gfx/tests/guest/kwinprobe.sh reads both).
export QT_FORCE_STDERR_LOGGING=1 $1
echo "$DBUS_SESSION_BUS_ADDRESS" > /tmp/kwin-bus
exec /usr/lib/nx2linux/nx2-desktop.sh startplasma-wayland 2>/tmp/kwin.log
