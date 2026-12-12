# NX2Linux

**Arch Linux ARM and KDE Plasma running locally on Nintendo Switch 2.**

NX2Linux is an experimental open-source project that brings a Linux userspace, an interactive terminal and a graphical desktop to a compatible Nintendo Switch 2 homebrew environment. It uses an adapted Linux Kernel Library (LKL) and an ARM64 guest runtime. It runs locally on the console, not through remote desktop streaming, and does not replace the original console operating system.

**Verified on physical Nintendo Switch 2 hardware:** the Linux terminal works successfully with both Mario Kart World and Civilization VII. The full KDE Plasma desktop runs under Mario Kart World, but remains experimental and slow. Full Plasma does not work under Civilization VII. These results were demonstrated with earlier development builds.

[Downloads and releases](https://github.com/EreCore/NX2Linux/releases) · [Installation guide](installer/README.md) · [Hardware test history](docs/HARDWARE-TESTS.md)

![KDE Plasma running on physical Nintendo Switch 2 hardware](screenshots/hardware/05-plasma-desktop.jpg)

*Physical hardware demonstration: KDE Plasma running locally on a docked Nintendo Switch 2 under Mario Kart World (development build).*

## Upcoming Ready-to-Use Release

A fully prebuilt, offline installation of NX2Linux is currently in preparation for users who prefer not to build the system themselves. The goal is simple: download the archive, extract it, and copy the installation files to the microSD card. No local compilation or additional package downloads will be required for the initial installation. An existing compatible homebrew environment will still be required.

The prebuilt installation has already been assembled and passed PC sandbox and installation tests. I am currently completing the third-party license and corresponding-source review to ensure that the package can be redistributed in compliance with the applicable licenses. Separate hardware validation of the exact prebuilt release is still pending.

I hope to publish the Ready-to-Use release within the next few days. Its release remains a priority, but there is no confirmed release date yet. The [Local RC1 installer](https://github.com/EreCore/NX2Linux/releases/tag/v0.5.1-local-rc1) is already available in the meantime.

## Features

- Arch Linux ARM (AArch64) with an adapted Linux 6.18 kernel.
- KDE Plasma 6.8.4 with KWin Wayland and Breeze Dark.
- Interactive Bash terminal, shell scripts and Pacman package management.
- Persistent 8 GiB Linux filesystem split into eight FAT32-compatible segments.
- Networking, DNS and HTTPS through the existing console network connection.
- Controller navigation, on-screen keyboard and virtual mouse pointer.
- English by default, with eight selectable Linux locales and US/German keyboard layouts.

## Physical hardware demonstration

These photographs show NX2Linux running on the developer's physical Nintendo Switch 2 in docked mode. They were provided on December 12, 2026 and show a development build, not a separately validated public RC1 build. The images are unmodified; no screen content has been replaced or translated. Some menu labels are in German because the developer's personal development environment used German. The public Local RC1 installer defaults to English.

### 1. Linux terminal and guest system information

| Interactive Linux terminal | Arch Linux ARM system information |
| --- | --- |
| ![NX2Linux terminal on physical hardware](screenshots/hardware/01-terminal.jpg) | ![Arch Linux ARM, Linux kernel, AArch64 and guest resource information](screenshots/hardware/02-system-information.jpg) |

The system-information photograph shows the output of `/etc/os-release`, `uname`, `lscpu`, `free` and `df`. CPU count, memory and filesystem capacity describe the Linux guest environment, not the complete physical specifications of Nintendo Switch 2. Fastfetch was not installed in this development environment.

### 2. NX2Linux menu and Plasma startup

| NX2Linux 0.5.1 development menu | KDE Plasma startup screen |
| --- | --- |
| ![NX2Linux development menu in German](screenshots/hardware/03-nx2linux-menu.jpg) | ![KDE Plasma splash screen on physical hardware](screenshots/hardware/04-plasma-startup.jpg) |

The development menu provides access to the terminal, KDE Plasma, individual graphical applications, networking and keyboard settings. It also shows development-only Bridge controls that are not part of the public release interface.

### 3. KDE Plasma and graphical applications

The [running Plasma desktop shown above](screenshots/hardware/05-plasma-desktop.jpg) demonstrates the desktop milestone. The following photographs show Dolphin and System Settings in the graphical environment.

| Dolphin file manager | KDE System Settings |
| --- | --- |
| ![Dolphin on physical Nintendo Switch 2 hardware](screenshots/hardware/06-dolphin.jpg) | ![KDE System Settings on physical Nintendo Switch 2 hardware](screenshots/hardware/07-system-settings.jpg) |

These photographs document the developer's hardware tests. They do not establish compatibility of every application or demonstrate the exact public RC1 build. The guest clock visible in the photographs was not synchronized, so its on-screen date is not the test date. Desktop operation remains slow and experimental.

## PC sandbox screenshots

The following images were captured during PC sandbox testing of earlier development builds. They illustrate the Linux environment and graphical interface, separately from the hardware photographs above.

![KDE Plasma desktop running in the NX2Linux PC sandbox](screenshots/2026-12-10_0.5.0-dev_sandbox-mkw_plasma-desktop-breeze-dark.png)

*Development build: KDE Plasma with Breeze Dark in the PC sandbox.*

| KDE Konsole | Plasma application launcher |
| --- | --- |
| ![Konsole](screenshots/2026-12-10_0.5.0-dev_sandbox-mkw_plasma-konsole-taskbar.png) | ![Application launcher](screenshots/2026-12-10_0.5.0-dev_sandbox-mkw_plasma-application-launcher.png) |
| **Dolphin file manager** | **Kate text editor** |
| ![Dolphin](screenshots/2026-12-10_0.5.0-dev_sandbox-mkw_dolphin-breeze-dark-linuxfb.png) | ![Kate](screenshots/2026-12-10_0.5.0-dev_sandbox-mkw_kate-breeze-dark-linuxfb.png) |
| **System Settings** | **Early KWin window and keyboard test (0.4.2-dev)** |
| ![System Settings](screenshots/2026-12-10_0.5.0-dev_sandbox-mkw_system-settings-breeze-dark-linuxfb.png) | ![KWin Konsole test](screenshots/2026-12-10_0.4.2-dev_sandbox-mkw_kwin-konsole-keyboard-input.png) |

*These screenshots predate RC1. Firefox icons visible in earlier builds do not indicate browser support in the current release; Firefox is not preinstalled in RC1.*

## Download and installation

The current release is **NX2Linux 0.5.1 Local RC1**, an experimental release candidate. The local installer obtains the required guest packages from official Arch Linux ARM mirrors and builds the installation on your PC.

1. Open the [Local RC1 release](https://github.com/EreCore/NX2Linux/releases/tag/v0.5.1-local-rc1).
2. Download `NX2Linux-0.5.1-Local-RC1.tar.gz` and `SHA256SUMS`.
3. Follow the [complete installation guide](installer/README.md) and the release notes.
4. Copy the generated installation to your microSD card as described in the guide.

The supported installer environment is x86-64 Arch Linux. At least 43 GiB of free PC storage is required for the standard local build, and at least 9 GiB is required on the microSD card. An existing compatible homebrew environment is required.

A prebuilt offline installation archive is in preparation but is not publicly available yet. See [Upcoming Ready-to-Use Release](#upcoming-ready-to-use-release) for the current status.

## Compatibility and development status

NX2Linux has been tested repeatedly on a physical Nintendo Switch 2 as well as in the PC sandbox. It is not a sandbox-only proof of concept.

### Physical Nintendo Switch 2 tests

| Host game | Linux terminal | Full KDE Plasma desktop |
| --- | --- | --- |
| Mario Kart World | Tested on hardware; works well | Tested on hardware; desktop starts and is usable for basic tasks, but performance remains limited |
| Civilization VII | Tested on hardware; works well | Not functional; disabled in RC1 due to host resource limitations |

Earlier hardware tests confirmed interactive Bash, controller input, the on-screen keyboard, persistent storage, DNS, HTTPS and Pacman package installation. Individual KDE applications were also demonstrated in earlier builds. The successful Plasma hardware demonstration with Mario Kart World took place on December 10, 2026.

Mario Kart World is the recommended host for graphical desktop use. Civilization VII is recommended for terminal use. Successful desktop startup does not mean that all graphical applications are compatible or that the desktop is ready for everyday use.

### Current release candidate

The public 0.5.1 Local RC1 installer and its generated guest environment have passed additional PC sandbox and installation tests. The exact newly packaged RC1 build has not yet been separately validated on physical hardware. This does not invalidate the successful physical-console tests of earlier NX2Linux builds.

See the [hardware test history](docs/HARDWARE-TESTS.md) and [release notes](https://github.com/EreCore/NX2Linux/releases/tag/v0.5.1-local-rc1) for further details.

## Known limitations

- Graphics currently use software rendering; hardware GPU acceleration is not available. Desktop startup and application responsiveness on physical hardware remain slow.
- Full KDE Plasma is unavailable under Civilization VII because of host resource limitations.
- Multiple large graphical applications can exhaust available memory or other host resources.
- Full XWayland compatibility and external USB input remain unverified on this release.
- The current installer requires an x86-64 Arch Linux PC; native Windows and macOS installers are not available.
- Long-term hardware stability and the exact firmware compatibility range remain unverified.

Back up existing installations and important microSD card data before testing.

## Development

The repository contains the NX2Linux source code, kernel patches, runtime, graphical integration, diagnostics, tests and local installer.

See [BUILDING.md](BUILDING.md) for build information and [CHANGELOG.md](CHANGELOG.md) for development history.

## Development & AI Assistance

NX2Linux was initiated and is maintained by **EreCore**.

The project is developed through human-directed engineering and AI-assisted software development. AI tools used during development include Anthropic Claude Code, OpenAI Codex, OpenAI ChatGPT, and Google Antigravity / Gemini.

These tools have assisted with implementation, debugging, performance optimization, testing, technical research, and documentation. EreCore oversees project direction, architectural decisions, hardware validation, and release management.

## License and credits

Developed by **EreCore**.

NX2Linux is built on the work of the Linux and LKL developers, Arch Linux ARM, KDE, Qt, Mesa, Wayland, devkitPro, libounce, libnx and other open-source contributors.

See [LICENSE](LICENSE), [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and [installer/DISTRIBUTION.md](installer/DISTRIBUTION.md) for applicable licensing and distribution information.

NX2Linux is an independent project. It is not affiliated with or endorsed by Nintendo, Arch Linux ARM, KDE or the developers of the referenced games. This software is experimental and provided without warranty under the applicable license terms.
