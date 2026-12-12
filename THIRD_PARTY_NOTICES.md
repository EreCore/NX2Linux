# Third-party notices

NX2Linux's own code is licensed under **GPL-2.0-or-later** unless a file says otherwise (SPDX headers).
Some files are derived from GPL-2.0-only sources, and the program links the Linux kernel (LKL), so binaries
of NX2Linux are distributed under the terms of the **GNU General Public License, version 2** (`LICENSE`).

## Contained in this repository

| Path | Origin | License |
|---|---|---|
| `kernel/patches/*.patch`, `kernel/drm/nx2drm.c` | NX2Linux changes to Linux Kernel Library and its drivers, through December 10, 2026 | GPL-2.0 |
| `kernel/net/nat.c` | gx network code from EreCore's Chromium NX / Firefox Ounce ports (`gx/nat.c`), adapted for NX2Linux through December 9, 2026 | GPL-2.0-only |
| `assets/fonts/LatGrkCyr-12x22.psfu.gz`, `term/font_data.c` | kbd 2.10.0's LatGrkCyr font, derived from Linux `sun12x22`. The uncompressed PSF matches the [upstream kbd font](https://github.com/legionus/kbd/blob/v2.10.0/data/consolefonts/LatGrkCyr-12x22.psfu). Use `python3 tools/psf2c.py assets/fonts/LatGrkCyr-12x22.psfu.gz term/font_data.c` to regenerate the C data. | GPL-2.0 |
| `rootfs-build/mesa/softpipe-lazy-texture-cache.patch` | NX2Linux changes to Mesa 26.3.1 softpipe, December 10, 2026. See `rootfs-build/mesa/LICENSE-Softpipe.txt` for the upstream copyright and permission notice. | MIT |
| `rootfs-build/overlay/etc/xdg/kdeglobals` | Colour values adapted from [KDE Breeze 6.8.4](https://github.com/KDE/breeze/blob/v6.8.4/colors/BreezeDark.colors), with NX2Linux look-and-feel defaults. See `rootfs-build/LICENSE-BreezeDark.txt` for the original credits and terms. | LGPL-2.0-or-later for the Breeze contribution |
| `rootfs-build/overlay/usr/share/wallpapers/Next/contents/images{,_dark}/1280x720.png` | **"Hanabi" by Krystian Zajdel**, from [KDE Breeze 6.8.4](https://github.com/KDE/breeze/tree/v6.8.4/wallpapers/Next). NX2Linux resized the light and dark images to 1280×720 on December 10, 2026. | [CC-BY-SA-4.0](https://creativecommons.org/licenses/by-sa/4.0/) applies to the resized images |
| `screenshots/*.png` | screen output of NX2Linux showing KDE software (Plasma, KWin, Konsole, Dolphin, Kate, System Settings, Breeze icons) and the "Hanabi" wallpaper | KDE software: GPL/LGPL; wallpaper: CC-BY-SA-4.0 (Krystian Zajdel) |

## Not contained, needed to build or run

| Component | License | Notes |
|---|---|---|
| Linux Kernel Library, <https://github.com/lkl/linux> | GPL-2.0 | pinned in `BUILDING.md` |
| Mbed TLS 2.28 | Apache-2.0 | Development Bridge, development builds only |
| Mesa 26.3.1 | MIT | optional private softpipe build |
| libounce (Switch 2 port of libnx) | ISC (libounce contributors and libnx authors) | linked into the console program and includes mimalloc (MIT) |
| devkitPro devkitA64 and switch-tools | GPL and other licenses, see the devkitPro packages | build tools plus the newlib C runtime and GCC runtime linked into the console program |
| wayland-protocols | MIT and other permissive licenses, see the source XML files | protocol inputs for the dedicated KWin renderer |
| Arch Linux ARM packages (`deps/rootfs-packages.lock`) | per package | the guest system; installed on the console disk, not part of this repository |
| kaiHEN / the game-based loader | — | the homebrew environment NX2Linux runs in; not part of this project |

NX2Linux contains no code, keys, firmware or game data of Nintendo. Nintendo Switch is a trademark of
Nintendo; Civilization VII and Mario Kart World are trademarks of their owners. This project is not
affiliated with or endorsed by any of them.
