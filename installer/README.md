# NX2Linux 0.5.1 · Local installer RC1

Build a fresh English Arch Linux ARM system with KDE Plasma and Breeze Dark on your PC. This candidate uses the 12 December 2026 package selection. It is experimental. Console validation is pending. Large applications running together in Plasma can exhaust the host profile's memory. Save your work and use one large application at a time.

## Install

1. Verify the archive using the separately received SHA256SUMS file. Extract it on a Linux filesystem.
2. Open a terminal in the extracted directory. Run **./install** as an ordinary user. It creates a new `switch/NX2Linux` tree in the current directory. You can give it an existing output directory or the root of a mounted microSD card instead.

```sh
./install
# Or build directly to an already mounted card
./install "/run/media/$USER/MYSD"
# Or select German for a new installation
./install --language de_DE "/run/media/$USER/MYSD"
```

3. If you built locally, copy the resulting `switch/NX2Linux` directory to the card under `switch`. Never merge it into an existing installation. The eight disk files hold your personal data. Safely eject the card.
4. Launch NX2Linux from your existing compatible Switch 2 homebrew environment. Let the first login create the keyring. Use **Plus → Start KDE Plasma** on the Mario Kart World profile. Civilization VII supports the terminal and individual applications. Networking is opt-in via **Plus → Enable Networking**. Rendering uses software. The loader, games and firmware are separate prerequisites.

There is no need to select, install or update guest packages manually. **English (en_US)** is the default. Choose de_DE, fr_FR, es_ES, it_IT, pt_BR, nl_NL or pl_PL with `--language`. The console menus remain English. Use **Plus → Keyboard layout** for US or German input. KDE's **System Settings → Region & Language** controls per-user language and formats. Some applications have incomplete translations.

## PC requirements

Use an up-to-date x86-64 Arch Linux PC with unprivileged user namespaces, a working HTTPS connection and a correct clock. Allow 34 GiB of local build space plus 9 GiB at the destination. Use a Linux filesystem for the build cache. FAT32 is supported for the final files. A multi-core PC with 16 GiB RAM or more is recommended. The first build downloads about 1.6 GiB and compiles Linux and Mesa. This can take a while.

The host needs the standard Arch build environment, Python 3.11+ with venv and pip, Pacman and the Arch keyring, Git, CMake, Ninja, wayland, libarchive, GnuPG, curl, bubblewrap, e2fsprogs, systemd, p11-kit, ca-certificates-utils, OpenSSL and libelf. On a minimal Arch host the following is a one-time host setup command. It also performs a full system upgrade. Review the transaction before confirming.

```sh
sudo pacman -Syu --needed base-devel git cmake ninja python python-pip wayland libarchive gnupg curl bubblewrap e2fsprogs systemd p11-kit ca-certificates-utils openssl libelf archlinux-keyring
```

The installer never invokes sudo. It downloads the cross compiler, QEMU, SDK and Python build requirements into private directories. Run `./install --help` for options. Owners of the exact 0.5.1 candidate NRO may skip compilation with `./install --nro /path/to/NX2Linux.nro /path/to/output`. Only the original SHA-256 is accepted. This option still needs 23 GiB of local build space plus the output.

## Recovery

* If a transfer stops, run the same command again. The cache defaults to `~/.cache/nx2linux-051-local`. Each completed package is rechecked. The build starts from a fresh directory. See `build.log` in the cache for details.
* Missing files or HTTP 404 can mean the rolling mirror has replaced a version. Use a newer complete installer snapshot. Never mix versions, skip checks or substitute a community archive.
* On signature or digest errors, check the clock and the integrity of the installer. Stop if verification keeps failing. There is no unsigned fallback.
* The installer refuses an existing NX2Linux directory. Use a different directory or card. Installation uses a temporary sibling directory and verifies every file before renaming it. After a power failure a hidden staging directory may remain.
* The host log can show a failed native attempt to run ARM ldconfig, and warnings for group ownership in a single-ID namespace. The installer reruns ldconfig with QEMU and checks the guest cache. It restores the six affected paths in the ext4 image and verifies the filesystem before splitting.
* `SHA256SUMS` inside the generated tree applies only before first boot. Booting changes the disk.

Read DISTRIBUTION.md for scope and sources. The archived 0.5.1 BUILDING.md describes the previous manual workflow. Use this installer and current.lock for RC1.
