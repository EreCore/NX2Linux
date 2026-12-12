# NX2Linux 0.5.1 Local RC1 · 12 December 2026

This experimental source installer replaces the preassembled download. Start with README.md. For installation, use only a supported x86-64 Linux host. The NX2Linux program sources and release profile are unchanged. The locally built NRO may have a different hash. Its guest overlay matched the original release overlay byte for byte in testing.

## Compared with the previous candidate

* A new, complete Pacman resolution kept 650 guest package names. Of these, 587 versions match the old candidate and 63 changed. See delta.tsv for every change. The earlier count of 50 was a prior mirror observation. There was no search for deleted versions.
* Plasma Workspace, Plasma Desktop and KWin remain at 6.8.4-1. Konsole, Kate, Dolphin, Ark and Gwenview moved from 26.08.3-1 to 26.12.0-1. curl, D-Bus, VLC and several libraries changed too. The guest Mesa package and the separately built 26.3.1 software renderer are retained.
* New images offer eight generated locales instead of two. US English, the two console keyboard layouts, Breeze Dark and the 8 × 1 GiB disk layout are retained. The guest mirror defaults to the HTTPS Aachen endpoint. Local package files now require trusted signatures.
* The new builder masks the selected ARM package hooks on the PC, disables native scriptlet execution, runs ARM ldconfig under QEMU and restores selected group ownership and mode bits in ext4. It keeps the original service-account, CA, first-login and desktop cache setup. No full systemd boot is involved.
* Downloads depend on the upstream servers retaining the files. A manifest is a record of the tested versions, not a promise of future availability.

## Test boundaries

Host and simulator unit tests, both terminal profiles, guest networking, HTTPS, Pacman, locale generation, Plasma startup and FAT32 image read-back were tested. The stress sequence opening multiple large KDE applications in Plasma remains unreliable. It also failed on the old candidate. The Civilization VII profile can run out of kernel resources when opening System Settings or a Dolphin helper. The Quick Settings page showed a QML load error on both candidates under that profile. Use the Mario Kart World profile for the desktop. Hardware, external USB input and long-term stability still need validation. See the included source tree for the prior hardware history.

The final desktop run confirmed the English locale, Breeze Dark, software rendering, Konsole input and persistence across a restart. In the separate XWayland probe the server started, but the test window was not visible. Treat X11 application support as unverified. A Dolphin helper also failed to load a library on the Civilization VII profile with both package sets.
