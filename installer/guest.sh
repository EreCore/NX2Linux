#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# NX2Linux 2026-12-12. Build only in a new private workspace.
set -euo pipefail
here=$(dirname "$(realpath "$0")")
root=$PWD/rootfs
cache=$1
lang=$2
mkdir -p "$root"/{var/lib/pacman,etc/pacman.d,var/lib/nx2linux} nohooks
while read -r name; do ln -s /dev/null "nohooks/$name"; done < "$here/hooks.list"
cat > local.conf <<'EOF'
[options]
Architecture = aarch64
SigLevel = Required TrustedOnly
LocalFileSigLevel = Required TrustedOnly
CheckSpace
NoExtract = boot/*
EOF
files=()
while read -r name version arch; do
    f="$cache/$name-$version-$arch.pkg.tar.xz"
    [[ -s $f && -s $f.sig ]] || { echo "Missing package or signature for $name" >&2; exit 1; }
    files+=("$f")
done < "$here/current.lock"
keydir=$(mktemp -d /tmp/nx2-keys.XXXXXXXX)
trap 'gpgconf --homedir "$keydir" --kill gpg-agent || true; rm -rf "$keydir"' EXIT
unshare -r bash -seu -- "$root" "$keydir" "${files[@]}" <<'EOF'
r=$1
g=$2
shift 2
pacman-key --gpgdir "$g" --config "$PWD/local.conf" --init
pacman-key --gpgdir "$g" --config "$PWD/local.conf" --populate-from "$PWD/toolchain/alarm/keyring-root/usr/share/pacman/keyrings" --populate archlinuxarm
pacman --root "$r" --dbpath "$r/var/lib/pacman" --config "$PWD/local.conf" --gpgdir "$g" --hookdir "$PWD/nohooks" --noconfirm --noscriptlet -U "$@"
pacman --root "$r" --dbpath "$r/var/lib/pacman" --config "$PWD/local.conf" --gpgdir "$g" -Dk
EOF
printf 'LANG=%s.UTF-8\n' "$lang" > "$root/etc/locale.conf"
sed -i 's|^Server = .*|Server = https://de3.mirror.archlinuxarm.org/$arch/$repo|' "$root/etc/pacman.d/mirrorlist"
sed -i 's/^LocalFileSigLevel *=.*/LocalFileSigLevel = Required TrustedOnly/' "$root/etc/pacman.conf"
# libalpm may try to execute the ARM dynamic linker cache helper on x86.
# Run it explicitly under the verified static emulator in the isolated guest.
bwrap --unshare-all --die-with-parent --clearenv --bind "$root" / --dev /dev --proc /proc \
  --ro-bind "$PWD/toolchain/host/usr/bin/qemu-aarch64-static" /dev/qemu --chdir / /dev/qemu /usr/bin/ldconfig
test -s "$root/etc/ld.so.cache"
