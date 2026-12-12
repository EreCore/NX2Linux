#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# R1 measurement: for each program, the DT_NEEDED closure inside the guest
# root and what NX2Linux has to map for it per process (no code sharing
# between processes): number of images (= RO mappings), sum of PT_LOAD spans,
# code bytes, writable bytes. Libraries a program loads later with dlopen
# (Qt/KDE plugins, QML modules) are not in the closure: the numbers are a
# lower bound.
import os, struct, sys

ROOT = sys.argv[1]
LIBDIRS = ["/usr/lib", "/usr/lib/pulseaudio", "/usr/lib/firefox"]

def parse(path):
    with open(path, "rb") as f:
        d = f.read()
    if d[:4] != b"\x7fELF" or d[4] != 2:
        return None
    phoff, = struct.unpack_from("<Q", d, 0x20)
    phentsize, phnum = struct.unpack_from("<HH", d, 0x36)
    loads, dyn = [], None
    for i in range(phnum):
        p_type, p_flags, p_off, p_vaddr, _, p_filesz, p_memsz, p_align = struct.unpack_from("<IIQQQQQQ", d, phoff + i * phentsize)
        if p_type == 1:
            loads.append((p_flags, p_vaddr, p_memsz, p_filesz))
        elif p_type == 2:
            dyn = (p_off, p_filesz)
    needed, runpath, strtab_vaddr, strsz = [], [], None, 0
    entries = []
    if dyn:
        off, sz = dyn
        for i in range(sz // 16):
            tag, val = struct.unpack_from("<qQ", d, off + i * 16)
            if tag == 0:
                break
            entries.append((tag, val))
            if tag == 5: strtab_vaddr = val
            if tag == 10: strsz = val
    def v2o(v):
        for fl, va, ms, fs in loads:
            pass
        # map vaddr to file offset via program headers
        for i in range(phnum):
            p_type, _, p_off, p_vaddr, _, p_filesz, _, _ = struct.unpack_from("<IIQQQQQQ", d, phoff + i * phentsize)
            if p_type == 1 and p_vaddr <= v < p_vaddr + p_filesz:
                return p_off + (v - p_vaddr)
        return None
    if strtab_vaddr is not None:
        so = v2o(strtab_vaddr)
        def s(o):
            e = d.index(b"\0", so + o)
            return d[so + o:e].decode()
        for tag, val in entries:
            if tag == 1: needed.append(s(val))
            if tag in (15, 29): runpath += s(val).split(":")
    lo = min(v for _, v, _, _ in loads) & ~0xfff
    hi = max(v + m for _, v, m, _ in loads)
    span = ((hi - lo) + 0xfff) & ~0xfff
    code = sum(m for fl, v, m, _ in loads if fl & 1)
    rw = sum(m for fl, v, m, _ in loads if fl & 2)
    return dict(needed=needed, runpath=runpath, span=span, code=code, rw=rw)

cache = {}
def find(name, runpath):
    for dirn in runpath + LIBDIRS:
        dirn = dirn.replace("$ORIGIN", "/usr/lib")
        p = ROOT + dirn + "/" + name
        if os.path.exists(p):
            return os.path.realpath(p)
    return None

def closure(prog):
    path = os.path.realpath(ROOT + prog)
    seen, order, missing = {}, [], []
    todo = [path]
    while todo:
        p = todo.pop(0)
        if p in seen:
            continue
        if p not in cache:
            cache[p] = parse(p)
        info = cache[p]
        seen[p] = info
        order.append(p)
        if not info:
            continue
        for n in info["needed"]:
            q = find(n, info["runpath"])
            if q: todo.append(q)
            else: missing.append(n)
    return seen, missing

progs = sys.argv[2:]
tot_span = tot_imgs = 0
print(f"{'program':38s} {'images':>8s} {'span MiB':>10s} {'code MiB':>9s} {'RW MiB':>7s}  missing")
for prog in progs:
    seen, missing = closure(prog)
    infos = [i for i in seen.values() if i]
    span = sum(i["span"] for i in infos); code = sum(i["code"] for i in infos); rw = sum(i["rw"] for i in infos)
    tot_span += span; tot_imgs += len(infos)
    print(f"{prog:38s} {len(infos):8d} {span/2**20:10.1f} {code/2**20:9.1f} {rw/2**20:7.1f}  {','.join(sorted(set(missing))) or '-'}")
print(f"{'TOTAL (no sharing, a copy per process)':38s} {tot_imgs:8d} {tot_span/2**20:10.1f}")
