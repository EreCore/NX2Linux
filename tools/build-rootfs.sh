#!/bin/bash
# Builds the Arch Linux ARM guest root (rootfs/) with the real pacman as a
# fake root (user namespace). Install scriptlets and hooks cannot run here
# (aarch64 programs): they are recorded in rootfs/var/lib/nx2linux/pending-hooks
# and run on the first start inside NX2Linux (or in the sandbox).
# The pacman keyring used for building stays outside the root (a temporary directory):
# a disk image must not carry a keyring; each console creates its own at the
# first login (/etc/profile.d/nx2linux-first-login.sh). The build log (with host
# paths) goes to cache/build-rootfs.log, not into the root.
# Usage: build-rootfs.sh <package>...    install from the repositories (pacman -Sy)
#        build-rootfs.sh --lock <file>   install exactly the packages of a lock file
#                                        from cache/pkg-aarch64 (pacman -U)
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
R=$ROOT/rootfs
CONF=$ROOT/rootfs-build/pacman-alarm.conf
KEYS=$ROOT/toolchain/alarm/keyring-root/usr/share/pacman/keyrings
CACHE=$ROOT/cache/pkg-aarch64
[ -d "$KEYS" ] || { echo "missing $KEYS (see BUILDING.md: Arch Linux ARM keyring)" >&2; exit 1; }
# nohooks: an empty hook directory (git does not keep empty directories)
mkdir -p "$R/var/lib/pacman" "$R/etc/pacman.d" "$CACHE" "$R/var/lib/nx2linux" "$(dirname "$CONF")/nohooks"
if [ "${1:-}" = --lock ]; then
  MODE=-U; PKGS=()
  while read -r n v a; do
    case "$n" in ''|'#'*) continue;; esac
    f=$(ls "$CACHE/$n-$v-$a".pkg.tar.* 2>/dev/null | grep -v '\.sig$' | head -1 || true)
    [ -n "$f" ] || { echo "missing in $CACHE: $n-$v-$a" >&2; exit 1; }
    PKGS+=("$f")
  done < "${2:?lock file}"
else
  MODE=-Sy; PKGS=(archlinuxarm-keyring "$@")
fi
# short path: gpg-agent puts its sockets into the keyring directory
GPGDIR=$(mktemp -d "${TMPDIR:-/tmp}/nx2-gnupg.XXXXXX")
trap 'rm -rf "$GPGDIR"' EXIT
unshare -r bash -s "$R" "$CONF" "$KEYS" "$CACHE" "$GPGDIR" "$ROOT/cache/build-rootfs.log" "$MODE" "${PKGS[@]}" <<'INNER'
set -euo pipefail
R=$1; CONF=$2; KEYS=$3; CACHE=$4; G=$5; LOG=$6; MODE=$7; shift 7
if [ ! -f "$G/pubring.gpg" ] && [ ! -f "$G/pubring.kbx" ]; then
  mkdir -p "$G" && chmod 700 "$G"
  pacman-key --gpgdir "$G" --config "$CONF" --init >/dev/null
  pacman-key --gpgdir "$G" --config "$CONF" --populate-from "$KEYS" --populate archlinuxarm
fi
pacman --root "$R" --config "$CONF" --dbpath "$R/var/lib/pacman" --gpgdir "$G" \
  --cachedir "$CACHE" --hookdir "$(dirname "$CONF")/nohooks" --noconfirm --needed "$MODE" "$@" 2>&1 \
  | tee -a "$LOG" | grep -v -E "^\s*$" | tail -40
gpgconf --homedir "$G" --kill gpg-agent 2>/dev/null || true
INNER
