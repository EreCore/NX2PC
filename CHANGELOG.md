# Changelog

## 0.5.5 – December 24, 2026

First release under the name NX2PC. See the [README](README.md) for the reasons and the [release notes](https://github.com/EreCore/NX2PC/releases) for all details.

- Renamed from NX2Linux to NX2PC. LibreWolf with uBlock Origin is included.
- The desktop, video in `mpv` and 3D games are drawn by the graphics chip, through OunceVK and Zink. The desktop runs at 60 frames per second.
- Added sound for all programs through PipeWire, PulseAudio and ALSA.
- The Linux disk grows by itself from 8 GB up to 256 GB and always leaves a part of the microSD card free.
- Installation without a PC installer: one ZIP file for the microSD card.
- Programs see the real amount of free memory, unused memory is given back, and large program files are loaded once for all processes.
- Clean return to the homebrew menu, no zombie processes, no standstill during downloads.
- `pacman` creates its key ring when it is first used, no longer at the first start.

## 0.5.1 Beta 1 – Ready-to-Use

- Added an online installer with a prebuilt NRO. Installation requires an x86-64 Arch Linux PC and internet access. Users need no compiler or console SDK.
- The installer verifies Arch Linux ARM packages, prepares Plasma with US English by default and creates eight FAT32-compatible 1 GiB files. It checks every output file and refuses to replace an existing installation.
- If a package has left the mirror, the installer checks a complete replacement set against the original package list, keyring and version constraints.
- Added a [source archive](https://github.com/EreCore/NX2Linux/releases/download/v0.5.1-beta.1/NX2Linux-0.5.1-Beta-Sources.tar), [license information](https://github.com/EreCore/NX2PC/blob/v0.5.1-beta.1/docs/BETA-SOURCES.md) and a [setup guide](https://github.com/EreCore/NX2PC/blob/v0.5.1-beta.1/docs/BETA-INSTALL.md).
- The private Beta candidate was successfully tested on a physical Nintendo Switch 2, including KDE Plasma startup under Mario Kart World.
- The public online installer uses the same prebuilt NRO with ten updated guest packages. Hardware validation of that exact package selection remains pending.

## 0.5.1 — December 10, 2026

- Localized the application, diagnostics, tools, and release documentation into English. New guest disks use US English for the terminal and KDE Plasma. The console menu offers US and German keyboard layouts for USB and on-screen input.
- Updated KWin to use a dedicated Mesa 26.3.1 softpipe build that allocates texture tile caches on demand. The guest can also use its system Mesa build.
- Initialized the guest CA trust store during disk creation so HTTPS can work on a clean installation.
- Firefox is available as an optional installation from the official Arch Linux ARM repository.
- Fixed process, thread, and D-Bus cleanup so Plasma can start again after a session closes. Added a sandbox test covering repeated Plasma sessions, application launch, window movement, and task switching.
- The developer reported a Plasma desktop session under Mario Kart World on the 0.5.1 development build. At that stage, hardware testing of the English release build was pending. See [Hardware tests](docs/HARDWARE-TESTS.md).

## 0.5.0 — December 10, 2026

- Added **Start KDE Plasma** to the terminal menu when running under Mario Kart World. The session uses KWin on NX2Linux's DRM/KMS device, softpipe for compositing, and Qt Quick's software renderer.
- Fixed KWin's first frame by aligning the runtime and kernel monotonic clocks and allowing positioned primary planes in the KMS driver.
- Reserved kernel resources for storage and diagnostics when launching applications or creating threads. This addresses SD card I/O failures observed when Civilization VII's resource budget was exhausted.
- Made Breeze Dark the desktop default and added five adjustable pointer speeds. Desktop startup now builds guest MIME, GSettings, icon, and font caches once.
- Added a boot-time overlay for updating NX2Linux session files on an existing guest disk. Fixed process memory handling across fork and exec, restored standard device links, and increased the runtime image window.

## 0.4.1 — December 10, 2026

- Added the `nx2drm` display driver with primary and cursor planes, shared buffers, and page flips. Initial KWin testing used the new DRM device in the sandbox.
- Fixed process exit with blocked threads and D-Bus service activation. Shared memory backed by `memfd` now writes back on unmap and `msync`, allowing compositors to share keyboard maps with clients.
- Added the `nx2-login1` guest service and desktop session launcher.

## 0.4.0 — December 9, 2026

- Added KDE Konsole, Kate, Dolphin, and System Settings to the terminal menu. The applications render through Qt's Linux framebuffer backend.
- Added controller, USB mouse, and USB keyboard support for graphical applications using guest input devices. The controller's on-screen keyboard sends key events through the selected layout.
- Isolated graphical applications in their own sessions so closing an application returns to the terminal. Startup failures are shown on screen and program output is recorded in a guest log.
- Extended the runtime's support for multithreaded fork and shared mappings. Added kernel support for the virtual framebuffer and userspace input devices.

## 0.3.1 — December 9, 2026

- Added optional guest networking through virtio-net and host-socket NAT, including DNS forwarding and SNTP clock synchronization.
- Fixed concurrent DNS queries and configured pacman to work on the guest kernel while retaining its unprivileged download user.
- Fixed memory bookkeeping for multithreaded fork and started the login shell in `/root`.

## 0.3.0 — December 9, 2026

- Introduced an interactive Bash terminal with job control, xterm-compatible sequences, color, UTF-8, scrollback, and USB, controller, and touch input.
- Fixed shell pipelines that fork without immediately calling exec. Added job-control stop signals and orphan reaping to the guest kernel. Shutdown remounts the root file system read-only before stopping the kernel.

## 0.2.4 — December 8, 2026

- Added a fallback that mounts the guest disk through `/dev/vda` when the standard LKL mount fails. Added disk and kernel diagnostics for mount failures.
- Verified the startup checks and execution of Arch Linux ARM tools on Switch 2 under Civilization VII.

## 0.2.3 — December 8, 2026

- Fixed an LKL thread identity mismatch on Switch 2 and added a startup check for it.
- Corrected kernel shutdown, thread cleanup, and handling of fatal kernel errors.

## 0.2.2 — December 8, 2026

- Removed unsupported system calls from the Switch 2 boot path. Added a post-link system call check to the console build.

## 0.2.1 — December 8, 2026

- Fixed a startup crash by placing relocatable LKL data in a writable segment. Added post-link ELF validation and a series of development NROs for testing individual startup stages.
- Improved heap accounting, cleanup after initialization errors, and staged update recovery.

## 0.2.0 — December 8, 2026

- Added the Development Bridge with one-time pairing, audited commands, staged updates, and the `tools/nx2dev` client. Release builds exclude the bridge.

## 0.1.1 — December 8, 2026

- Restored libounce's default heap initialization, improved heap-backed guest memory and nested fork handling, and added startup stage logging.

## 0.1.0 — Initial development

- Introduced the AArch64 guest runtime, the Linux Kernel Library, a segmented ext4 block device, and a sandbox simulating the host environment.
