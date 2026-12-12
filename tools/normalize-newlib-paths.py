#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Use source-relative filenames in diagnostics from the devkitA64 newlib."""

import re
import sys
from pathlib import Path


path = Path(sys.argv[1])
original = path.read_bytes()
# newlib's floating-point conversion code embeds __FILE__ in assertions.
# Keep the original string slots and the ELF layout, including relocations.
source_path = re.compile(
    rb"/home/[\w./+-]+/devkitpro/pacman-packages/devkita64/newlib/src/"
    rb"newlib-[\w.-]+/(newlib/libc/stdlib/[\w.-]+\.c)(?=\x00)"
)
normalized = source_path.sub(
    lambda match: match[1].ljust(len(match[0]), b"\x00"), original
)
if normalized != original:
    path.write_bytes(normalized)
