# NX2Linux 0.5.1 Beta – Ready-to-Use

**Online setup for an x86-64 Arch Linux PC.** [Download the online installer](https://github.com/EreCore/NX2Linux/releases/download/v0.5.1-beta.1/NX2Linux-0.5.1-Beta-Online.tar.gz). Extract the archive on a Linux filesystem, open a terminal in this directory and run `./install` as a regular user. The NRO is prebuilt. The installer retrieves the Linux packages, prepares KDE Plasma and verifies the result. See [INSTALL.txt](https://github.com/EreCore/NX2Linux/releases/download/v0.5.1-beta.1/INSTALL.txt) for the copy and launch steps.

Use a current Arch installation with a correct clock, an HTTPS connection and unprivileged user namespaces. Allow 32 GiB free on the PC for the standard procedure and 9 GiB on the card. The first download is about 725 MiB. Required packages include Python 3.11 or newer, Bash, coreutils, curl, tar, libarchive, pacman, archlinux-keyring, gnupg, bubblewrap, systemd, util-linux, e2fsprogs, p11-kit and ca-certificates-utils. No compiler, cross toolchain or SDK is needed. Native Windows and macOS setup is unsupported.

## Options

* The default output is `switch/NX2Linux` in the current directory. For direct installation, pass a mounted card root to `./install` in quotes. The installer needs 23 GiB on a separate local cache filesystem in this case. It refuses to overwrite an existing installation. Back up your files first.
* US English is the default. For example, `./install --language de_DE` selects German for the new guest. The other choices are en_US, fr_FR, es_ES, it_IT, pt_BR, nl_NL and pl_PL. Console menus are in English. Press **+ → Keyboard layout** for US or German input.
* Keep all eight disk files together under `switch/NX2Linux/disk`. Each holds 1 GiB. FAT32 is supported. First boot changes these files, so their initial checksums only apply before launch.

## If a download stops

Run the same command again. The installer reuses verified downloads from `~/.cache/nx2linux-051-prebuilt`. The cache must be on a Linux filesystem with a simple path. See `build.log` there. The installer uses a verified emulator to run guest setup tools. A host-side exec format message during package installation can occur when pacman tries to start the ARM linker helper. The installer runs the helper under emulation and checks the resulting cache.

The tested selection in current.lock has 650 packages. If a pinned package is gone, the installer requests a consistent replacement selection from the same official mirror. It checks the package names, architectures, repositories, hashes, signatures, dependencies and pinned keyring. It rejects downgrades. The selected lock is copied to the installation. Later versions may behave differently. If verification fails, stop and check the release page for updates.

## Console

Use Mario Kart World for Plasma and either supported profile for the terminal. The desktop uses software rendering and may start slowly. Avoid multiple large applications at once. The console starts a root shell. Only run software you trust. See [SOURCES.md](BETA-SOURCES.md), [LICENSE](../LICENSE) and the bundled THIRD_PARTY_NOTICES.md.
