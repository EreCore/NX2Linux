# Hardware tests

All tests ran on one Nintendo Switch 2 with the kaiHEN homebrew environment, NX2Linux started from the
homebrew menu while a game was the host process. "Sandbox" results (a PC running the AArch64 build under
QEMU with Horizon's rules and resource limits modelled) are not listed here; they are
**not** hardware results.

| Date | Build | Host title | Result | Evidence |
|---|---|---|---|---|
| 2026-12-09 | 0.2.4 | Civilization VII | Kernel up in 42 ms, ext4 root disk mounted, `uname`, `bash` (fork/exec, pipes), `pacman --version` | session log |
| 2026-12-09 | 0.3.1 | Civilization VII | Interactive terminal (controller, on-screen keyboard), `top`, network with DNS and HTTPS (`curl`), `pacman -Sy` / `pacman -S nano`, clean exit | session log |
| 2026-12-10 | 0.4.1 | Civilization VII | **KDE applications on the console's screen**: KDE Konsole, Dolphin and KDE System Settings (Qt framebuffer mode), pointer via controller, return to the terminal | session log, developer report |
| 2026-12-10 | 0.5.1 development build | Mario Kart World | **KDE Plasma desktop** (KWin on NX2Linux's KMS device, Plasma shell and panel) | developer report |
| 2026-12-12/13 | 0.5.1 private Beta candidate | Mario Kart World | **Successful KDE Plasma startup on physical hardware.** Same prebuilt NRO as the public online installer; the guest package selection differs by ten updated packages. | developer report |

## Findings that changed the code

- **0.4.1:** with ~200 KDE libraries loaded, Civilization VII's 2 MiB kernel resource pool (KSystemResource)
  was used up (2040/2048 KiB). Afterwards SD card reads and writes failed, ext4 aborted its journal (the file
  system was checked afterwards: no damage) and System Settings hung. Since 0.5.0, code images, threads and
  protection changes leave a reserve for storage and diagnostics.
- 0.4.1 also showed a pointer that moved far too fast (fixed in 0.5.0: speed in pixels per second, dead zone,
  five speed levels) and a light theme (0.5.0: KDE Breeze Dark by default).
- Start times measured on the console in 0.4.1 (first start, Civilization VII): Dolphin ≈ 12 s, System
  Settings ≈ 16 s. Later builds generate the caches pacman's hooks would build (MIME, icons, fonts) once, which
  shortened Dolphin's start in the sandbox; the effect on the console has not been measured yet.

## Not yet confirmed on hardware

USB keyboard and mouse, the Development Bridge, several large programs at once inside Plasma, the Plasma
session under Civilization VII (disabled: its kernel resource pool is too small), GPU acceleration (none yet).

The private 0.5.1 Beta candidate has passed a developer-reported physical console test, including KDE Plasma startup under Mario Kart World. The public online installer uses the same prebuilt NRO, but includes ten updated guest packages. Hardware validation of that exact online-generated installation remains pending.
