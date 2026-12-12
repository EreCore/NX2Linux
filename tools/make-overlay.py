#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Packs NX2Linux's own files for the guest system into one blob that the
program carries (kernel/overlay.c writes it into the root file system at boot
when the disk's stamp differs). Sources:
  - rootfs-build/overlay/  (files, directories, symlinks; owner root)
  - guest programs compiled here for aarch64 Linux (GUEST_PROGRAMS below)
Format (little endian):
  b"NX2OVL1\\0", u32 count, 16 bytes version (hex of the content's SHA-256),
  then per entry: u8 type (1 dir, 2 file, 3 symlink), 3 bytes 0, u32 mode,
  u32 path length, u32 data length, path (absolute, no NUL), data.
Usage: make-overlay.py --out overlay.bin --build-dir DIR --cc GCC --sysroot ROOTFS SOURCE_DIR
"""
import argparse
import hashlib
import os
import struct
import subprocess
import sys

# (source, path in the guest, extra flags)
GUEST_PROGRAMS = [
    ("gfx/guest/nx2-login1.c", "/usr/lib/nx2linux/nx2-login1", ["-lsystemd"]),
]


def build_programs(src, build_dir, cc, sysroot):
    os.makedirs(build_dir, exist_ok=True)
    out = []
    for source, guest, flags in GUEST_PROGRAMS:
        exe = os.path.join(build_dir, os.path.basename(guest))
        cmd = [cc, "-O2", "-Wall", "--sysroot=" + sysroot, "-isystem", sysroot + "/usr/include",
               "-L" + sysroot + "/usr/lib", "-ffile-prefix-map=" + src + "=.",
               os.path.join(src, source), "-o", exe] + flags
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode:
            sys.stderr.write(r.stdout + r.stderr)
            sys.exit("make-overlay: compiling %s failed" % source)
        out.append((exe, guest))
    return out


def walk_overlay(root, prefix=""):
    entries = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        rel = os.path.relpath(dirpath, root)
        guest_dir = (prefix or "/") if rel == "." else prefix + "/" + rel
        if rel != ".":
            entries.append((1, 0o755 if not os.path.islink(dirpath) else 0o777, guest_dir, b""))
        for name in sorted(filenames + [d for d in dirnames if os.path.islink(os.path.join(dirpath, d))]):
            p = os.path.join(dirpath, name)
            guest = os.path.join(guest_dir, name)
            if os.path.islink(p):
                entries.append((3, 0o777, guest, os.readlink(p).encode()))
            else:
                mode = os.stat(p).st_mode & 0o7777
                with open(p, "rb") as f:
                    entries.append((2, mode, guest, f.read()))
    return entries


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--build-dir", required=True)
    ap.add_argument("--cc", required=True)
    ap.add_argument("--sysroot", required=True)
    ap.add_argument("--softpipe", help="private Mesa installation from tools/build-mesa-softpipe.sh")
    ap.add_argument("source")
    a = ap.parse_args()
    src = os.path.abspath(a.source)
    entries = walk_overlay(os.path.join(src, "rootfs-build", "overlay"))
    if a.softpipe:
        required = ("lib/libgbm.so.1", "lib/libEGL_mesa.so.0", "lib/libGLX_mesa.so.0",
                    "lib/dri/kms_swrast_dri.so", "lib/dri/swrast_dri.so", "lib/gbm/dri_gbm.so")
        for name in required:
            if not os.path.isfile(os.path.join(a.softpipe, name)):
                ap.error(f"softpipe installation is missing {name}")
        entries.extend(walk_overlay(a.softpipe, "/usr/lib/nx2linux/mesa"))
    entries.append((2, 0o644, "/usr/lib/nx2linux/mesa.enabled", b"1\n" if a.softpipe else b"0\n"))
    for exe, guest in build_programs(src, a.build_dir, a.cc, a.sysroot):
        with open(exe, "rb") as f:
            entries.append((2, 0o755, guest, f.read()))
    # directories first (parents before children), then the rest in path order
    entries.sort(key=lambda e: (e[0] != 1, e[2]))
    h = hashlib.sha256()
    body = b""
    for t, mode, path, data in entries:
        p = path.encode()
        rec = struct.pack("<B3xIII", t, mode, len(p), len(data)) + p + data
        h.update(rec)
        body += rec
    version = h.hexdigest()[:16].encode()
    blob = b"NX2OVL1\0" + struct.pack("<I", len(entries)) + version + body
    tmp = a.out + ".part"
    with open(tmp, "wb") as f:
        f.write(blob)
    os.replace(tmp, a.out)
    files = sum(1 for e in entries if e[0] == 2)
    print("make-overlay: %d entries (%d files), %d KiB, version %s" % (len(entries), files, len(blob) >> 10,
                                                                      version.decode()))


if __name__ == "__main__":
    main()
