#!/bin/bash
# Builds the NX2Linux root disk from rootfs/: an ext4 file system (made with
# mke2fs -d inside a user namespace, so every file belongs to root as pacman
# installed it), split into 1 GiB segment files root.000, root.001, ...
# Usage: make-disk.sh <output dir> [size in GiB, default 8]
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=${1:?output directory}
SIZE=${2:-8}
mkdir -p "$OUT"
# NX2Linux's own files on top of the packages (rootfs-build/overlay)
R=$ROOT/rootfs
cp -a "$ROOT/rootfs-build/overlay/." "$R/"

# Seed new disks with US English as the default. Compile US English and German
# with the guest's glibc tools so both are available in KDE System Settings.
# Keep locale.conf out of the NRO overlay so updates preserve user settings.
if [ ! -e "$R/etc/locale.conf" ]; then
  install -m 644 "$ROOT/rootfs-build/locale.conf" "$R/etc/locale.conf"
fi
for locale in en_US de_DE; do
  LC_ALL=C I18NPATH="$R/usr/share/i18n" "$ROOT/toolchain/host/usr/bin/qemu-aarch64-static" \
    -L "$R" "$R/usr/bin/localedef" --no-archive -i "$locale" -f UTF-8 "$R/usr/lib/locale/$locale.utf8"
done

# Create service accounts from the guest packages' sysusers files before
# shipping the disk. In particular, the system bus needs the dbus account.
LC_ALL=C unshare -r systemd-sysusers --root="$R"

# Initialize the guest's trust store before its first network use. Run the
# guest package's extraction script with native p11-kit tools and expose
# only the guest's certificate configuration and trust sources.
bwrap --unshare-all --die-with-parent --clearenv --setenv PATH /usr/bin \
  --ro-bind /usr /usr --symlink usr/lib /lib --symlink usr/lib /lib64 \
  --symlink usr/bin /bin --dev /dev --proc /proc --tmpfs /tmp \
  --bind "$R/etc/ca-certificates" /etc/ca-certificates \
  --bind "$R/etc/ssl/certs" /etc/ssl/certs \
  --ro-bind "$R/usr/share/ca-certificates" /usr/share/ca-certificates \
  --ro-bind "$R/usr/bin/update-ca-trust" /usr/bin/update-ca-trust \
  /usr/bin/update-ca-trust extract
test -s "$R/etc/ca-certificates/extracted/tls-ca-bundle.pem" || {
  echo "The guest TLS trust store is empty" >&2
  exit 1
}

TMP=$OUT/.root.img.part
rm -f "$TMP"
truncate -s "${SIZE}G" "$TMP"
# 4 KiB blocks, journal, no lazy init (the card is written once, completely)
unshare -r mke2fs -q -t ext4 -b 4096 -L nx2root -E lazy_itable_init=0,lazy_journal_init=0 \
  -d "$ROOT/rootfs" "$TMP"
e2fsck -fn "$TMP" >/dev/null 2>&1 && echo "e2fsck: clean" || { echo "e2fsck reports errors"; exit 1; }
rm -f "$OUT"/root.[0-9][0-9][0-9]
split -b 1G -d -a 3 "$TMP" "$OUT/root."
rm -f "$TMP"
ls -la "$OUT"
