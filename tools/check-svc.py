#!/usr/bin/env python3
"""Refuse an NRO whose code contains a SVC the kaiHEN process may not call.

Homebrew under kaiHEN runs in the host game's process, started with kaiHEN's
own exefs (kaihen/bin/hen/exefs.nsp). Its main.npdm (ACI0 kernel
capabilities, read from the card on 2026-12-08) permits exactly the SVCs in
KAIHEN_HEN below. A SVC outside that list ends the whole process at once,
without a return value and before any log line can be written: every
NX2Linux 0.2.1 start died that way in stage 4 (svcGetResourceLimitLimitValue,
0x30). hbloader's syscall hints mark nearly every SVC as available, so the
program cannot find this out at run time.

Exception: 0x80, used by libounce's cpuwinCreateImages (console
framebuffer). It is part of the ladder NROs 1 and 2, which ran to the end on
the console (0.2.1, 2026-12-08), so the console path does not reach it or the
kernel allows it there.

Every executable section is scanned for the AArch64 SVC encoding
(0xD4000001 | imm16 << 5); the enclosing symbol is reported.

Usage: check-svc.py <elf> [...]   exit 0 = all OK
"""
import struct
import sys

from elftools.elf.constants import SH_FLAGS
from elftools.elf.elffile import ELFFile

KAIHEN_HEN = set(range(0x01, 0x2A)) | {0x34, 0x35} | set(range(0x40, 0x46)) | {0x51, 0x52}
VERIFIED_EXTRA = {0x80}
ALLOWED = KAIHEN_HEN | VERIFIED_EXTRA


def functions(elf):
    out = []
    symtab = elf.get_section_by_name('.symtab')
    if symtab is None:
        return out
    for sym in symtab.iter_symbols():
        if sym['st_info']['type'] in ('STT_FUNC', 'STT_NOTYPE') and sym['st_value'] and sym.name and not sym.name.startswith('$'):
            out.append((sym['st_value'], sym['st_value'] + sym['st_size'], sym.name))
    out.sort()
    return out


def owner(funcs, addr):
    """The function containing addr, else the nearest symbol below it
    (libounce's assembler SVC wrappers carry no size)."""
    best = None
    for lo, hi, name in funcs:
        if lo <= addr < hi:
            return name
        if lo <= addr and (best is None or lo > best[0]):
            best = (lo, name)
    return best[1] if best else '?'


def check(path):
    bad = []
    with open(path, 'rb') as f:
        elf = ELFFile(f)
        funcs = functions(elf)
        for sec in elf.iter_sections():
            if not sec['sh_flags'] & SH_FLAGS.SHF_EXECINSTR:
                continue
            data = sec.data()
            base = sec['sh_addr']
            for off in range(0, len(data) - 3, 4):
                w = struct.unpack_from('<I', data, off)[0]
                if w & 0xFFE0001F != 0xD4000001:
                    continue
                imm = (w >> 5) & 0xFFFF
                if imm not in ALLOWED:
                    bad.append((imm, base + off, owner(funcs, base + off)))
    for imm, addr, name in bad:
        print('%s: SVC 0x%02x at %#x in %s is not permitted for the kaiHEN process' % (path, imm, addr, name))
    return not bad


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    ok = all([check(p) for p in sys.argv[1:]])
    if ok:
        print('check-svc: %d file(s) OK' % (len(sys.argv) - 1))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
