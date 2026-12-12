# SPDX-License-Identifier: GPL-2.0-or-later
# NX2Linux first login: what every console must create for itself. A release
# disk carries neither a machine id (D-Bus) nor a pacman keyring (its private
# signing key would be the same for every user).
if [ "$(id -u)" = 0 ] && [ ! -s /etc/machine-id ]; then
	dbus-uuidgen > /etc/machine-id.new 2>/dev/null && mv -f /etc/machine-id.new /etc/machine-id
fi
if [ "$(id -u)" = 0 ] && [ ! -s /etc/pacman.d/gnupg/trustdb.gpg ]; then
	echo "NX2Linux: setting up the pacman keyring. This may take a moment."
	if pacman-key --init >/dev/null 2>&1 && pacman-key --populate archlinuxarm >/dev/null 2>&1; then
		echo "NX2Linux: pacman keyring ready"
	else
		rm -rf /etc/pacman.d/gnupg
		echo "NX2Linux: could not set up the pacman keyring. NX2Linux will retry at the next login."
	fi
fi
