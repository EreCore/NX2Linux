# Building NX2Linux

Use an x86_64 Linux host with unprivileged user namespaces enabled. Install Git,
CMake 3.25 or newer, Make, Python 3, a native C compiler, libarchive tools,
GnuPG, pacman, Meson, Ninja, pkg-config, patch, e2fsprogs, systemd-sysusers,
Bubblewrap, p11-kit and the Arch Linux `ca-certificates-utils` package.
The kernel build also uses the usual Linux kernel build dependencies (including
bison, flex, bc and the OpenSSL and ELF development headers).

## Pinned dependencies

| Dependency | Pin | Used for |
|---|---|---|
| Linux Kernel Library, <https://github.com/lkl/linux> | commit `642b93a78e92460fa95bb9fab0c9ed9565f3173d` + `kernel/patches/*.patch` | the in-process Linux 6.18 kernel, `toolchain/src/lkl` |
| Mbed TLS | 2.28.10, `toolchain/src/mbedtls-2.28` | Development Bridge (development builds only) |
| Mesa and wayland-protocols | 26.3.1 and 1.49, SHA-256 values in `tools/build-mesa-softpipe.sh`, patch in `rootfs-build/mesa/` | dedicated software renderer shipped with the KWin session |
| devkitPro devkitA64 | GCC 15.2.0, newlib 4.6.0.20260123 | console build, together with the devkitPro switch-tools and CMake helpers |
| libounce (Switch 2 port of libnx) | [20261127](https://github.com/ouncebrew/libounce/releases/tag/20261127), package `20261127-1` in `$DEVKITPRO/libounce` | console runtime library |
| Host cross toolchain | `deps/host-toolchain.lock` | `aarch64-linux-gnu-*`, `qemu-user-static`; fetched and verified by `tools/archpkg.py` |
| Guest root file system | `deps/rootfs-packages.lock` | Arch Linux ARM packages, `tools/build-rootfs.sh` |
| Arch Linux ARM keyring | `archlinuxarm-keyring-20240419-2-any.pkg.tar.xz`, SHA-256 `3cb36869edfe413672a6e932cc55d7f8386e1a9d3b38663cfb3bc6fe0d146e21` | build-time package verification, `toolchain/alarm/keyring-root` |

## Release build

Build from the versioned NX2Linux source archive to use the same source build
identifier as the packaged NRO. For the host toolchain, pass the appropriate
Arch package database and signing keyring to `tools/archpkg.py`, or obtain the
exact packages and detached signatures from the Arch Linux Archive. Check the
package hashes against `deps/host-toolchain.lock` and extract into `toolchain/host`.
For the guest, place all packages and detached signatures listed by version in
`deps/rootfs-packages.lock` in `cache/pkg-aarch64` before using the locked build.

```sh
# LKL source. Alternatively, unpack lkl-linux-642b93a7.tar.xz into toolchain/src/lkl.
git clone https://github.com/lkl/linux.git toolchain/src/lkl
git -C toolchain/src/lkl checkout 642b93a78e92460fa95bb9fab0c9ed9565f3173d
tools/build-lkl.sh
# The build keyring comes from the pinned archlinuxarm-keyring package.
mkdir -p toolchain/alarm/keyring-root && bsdtar -xf archlinuxarm-keyring-20240419-2-any.pkg.tar.xz -C toolchain/alarm/keyring-root usr
tools/build-rootfs.sh --lock deps/rootfs-packages.lock
tools/make-disk.sh disk 8
# Prints the absolute path to use for NX2_MESA_SOFTPIPE_DIR.
tools/build-mesa-softpipe.sh
cmake -S . -B build-switch2-release -DNX2_TARGET=switch2 -DNX2_PROFILE=release \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/libounce/cmake/Switch2.cmake" \
      -DNX2_MESA_SOFTPIPE_DIR="$NX2_MESA_SOFTPIPE_DIR"
cmake --build build-switch2-release
tools/check-release.sh build-switch2-release
```

`-DNX2_PROFILE=dev` requires Mbed TLS 2.28.10 at `toolchain/src/mbedtls-2.28` and builds
`NX2Linux-dev.nro` with the Development Bridge (`tools/nx2dev`) and the bring-up
ladder `NX2Linux-Stage1..5.nro`. Every console build is checked by `tools/check-elf.py` and `tools/check-svc.py`.

## Tests

```sh
cmake -S . -B build-host -DNX2_TARGET=host
cmake --build build-host
ctest --test-dir build-host --output-on-failure
cmake -S . -B build-sim -DNX2_TARGET=sim -DNX2_PROFILE=release \
      -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-linux-gnu.cmake \
      -DNX2_MESA_SOFTPIPE_DIR="$NX2_MESA_SOFTPIPE_DIR"
cmake --build build-sim
ctest --test-dir build-sim --output-on-failure
```

Set `NX2SIM_SD` to a disposable directory containing `switch/NX2Linux/disk/`
to run guest integration tests. `tools/test-plasma.sh <sandbox-sd> <out-dir>`
copies this disk and exercises Plasma in the sandbox. `tools/regression.sh`
also exercises the terminal, networking and the guest runtime. The bridge
portions require a development sandbox build.

## Installing on an SD card

`tools/install-sd.sh release build-switch2-release [--disk <disk-dir>]` (mount point: `NX2_SD_MOUNT`) copies
to `sdmc:/switch/NX2Linux/` and verifies every file by reading it back from the card.

On a running guest, choose **Enable Networking** from the **Plus** menu. To install
Firefox from the official Arch Linux ARM repository, run `pacman -Syu firefox`
in the guest terminal. This also applies the distribution's pending package updates.

## Language and keyboard settings

New disk images use `en_US.UTF-8` in the terminal and KDE Plasma. The disk builder
uses the guest's glibc tools under QEMU to generate the US English and German
locales and runs the host's `systemd-sysusers` to initialize guest service accounts.
It also extracts the guest packages' CA certificates in an isolated environment
so TLS clients can use the trust store on the first login.

Set `LANG` in `/etc/locale.conf` and start a new session to change the guest locale.
KDE Plasma also offers per-user language and format settings in
**System Settings → Region & Language**. Use `locale -a` to list installed locales.
To add another UTF-8 locale, use `localedef` in directory mode. For example, to
add French, run:

```sh
localedef --no-archive -i fr_FR -f UTF-8 /usr/lib/locale/fr_FR.utf8
```

Use **Plus → Keyboard layout** to switch between US and German for the console
terminal and graphical launches. KDE Plasma can use additional keyboard layouts
through **System Settings → Keyboard**.
