# Third-party notices and licensing

**Project maintainer: EreCore (Dean Schroeder)**

NX2PC's own original source files are licensed under **GNU GPL-2.0-or-later** unless an individual file states otherwise via its SPDX header. The maintainer attribution above applies strictly to NX2PC's own project files and integration work; all third-party copyright notices, original author credits, `CONTRIBUTORS`, and component licenses remain intact and unmodified under their original terms.

Because the Horizon host executable (`NX2PC.nro`) statically links the **Linux Kernel Library** (`lkl.o`, **GPL-2.0**) and includes components derived from GPL-2.0-only code, binaries of `NX2PC.nro` are distributed as a combined work under the **GNU General Public License, version 2** (`LICENSE`). For compiled binary components linked together inside `NX2PC.nro`, GPL-2.0 applies to the combined program (`NX2PC.nro`), whereas independent userland binaries stored in the separate ext4 guest disk segments (`disk/root.000`–`root.007`) represent mere aggregation on a storage medium and retain their own respective package licenses (and any copyleft, notice, patent, or trademark obligations attached to each package). Note expressly that the Linux kernel syscall exception (`Linux-syscall-note`) applies to userland applications calling kernel syscalls across the syscall boundary, and does **not** exempt statically linked kernel library object code (`lkl.o`) inside `NX2PC.nro` from GPL-2.0 copyleft requirements.

## 1. NX2PC components, derivatives, and artwork

| Path / component | Origin & third-party credit | License |
|---|---|---|
| `diag/`, `host/`, `kernel/blk.c`, `kernel/lkl_host.c`, `kernel/mount.c`, `kernel/overlay.c`, `rt/`, `term/`, `gfx/`, build scripts | Original NX2PC host, runtime, terminal, graphics, diagnostics, and build infrastructure (`Project maintainer: EreCore (Dean Schroeder)`) | `GPL-2.0-or-later` |
| `kernel/patches/*.patch`, `kernel/drm/nx2drm.c` | NX2PC modifications to Linux Kernel Library (`lkl/linux`) and Linux DRM | `GPL-2.0` (`licenses/LICENSE-GPL-2.0.txt`) |
| `kernel/net/nat.c` | Network Address Translation code adapted for NX2PC from the Firefox Ounce homebrew project (`gx/nat.c`, GPL-2.0) | `GPL-2.0-only` |
| `assets/fonts/LatGrkCyr-12x22.psfu.gz`, `term/font_data.c` | `kbd` `2.10.0` `LatGrkCyr-12x22` console font, derived from Linux `sun12x22`. Uncompressed PSF matches upstream `kbd 2.10.0` (`data/consolefonts/LatGrkCyr-12x22.psfu`). Regenerate via `python3 tools/psf2c.py assets/fonts/LatGrkCyr-12x22.psfu.gz term/font_data.c`. | `GPL-2.0` |
| `rootfs-build/mesa/softpipe-lazy-texture-cache.patch` & `/usr/lib/nx2linux/mesa/` | NX2PC lazy-texture-cache patch + cross-built software Mesa **26.3.1** (`softpipe`) and `wayland-protocols` **1.49** for isolated KWin/LibreWolf software rendering | `MIT` / permissive XML (`licenses/LICENSE-Softpipe.txt`, `licenses/mesa-license-MIT.txt`, `licenses/mesa-license.rst`) |
| `rootfs-build/overlay/etc/xdg/kdeglobals` | Colour values adapted from KDE Breeze **6.8.4** `BreezeDark.colors` (Andrew Lake / KDE contributors) with NX2PC look-and-feel defaults | `LGPL-2.0-or-later` (`licenses/LICENSE-BreezeDark.txt`) |
| `rootfs-build/overlay/usr/share/wallpapers/Next/contents/images{,_dark}/1280x720.png` | **"Hanabi" by Krystian Zajdel**, from KDE Breeze **6.8.4** (`wallpapers/Next`). Light and dark wallpapers resized by NX2PC to 1280×720. | `CC-BY-SA-4.0` (applies to resized adaptations) |
| `rootfs-build/overlay/usr/lib/nx2linux/pacman-keys/` | Public signing key of the Arch Linux ARM project (`68B3 537F 39A3 13B3 E574 D067 7719 3F15 2BDB E6A6`), unchanged from its package `archlinuxarm-keyring` `20240419-2`. `pacman` uses it to check packages. | Public key of Arch Linux ARM |
| `rootfs-build/overlay/usr/local/share/applications/audacity.desktop` | Menu entry of Audacity **3.7.9** (Audacity contributors), changed by NX2PC to start without X11. A separate file for the guest disk. Audacity itself is not included. | `GPL-3.0-or-later` (`licenses/GPL-3.0.txt`) |

## 2. Statically linked SDKs, runtimes, and host libraries in `NX2PC.nro`

| Component | Version | License & location in `licenses/` |
|---|---|---|
| **Linux Kernel Library (`lkl/linux`)** | Upstream commit `642b93a78e92460fa95bb9fab0c9ed9565f3173d` | `GPL-2.0` (`licenses/LICENSE-GPL-2.0.txt`) |
| **OunceVK (`libouncevk-gl.a`)** | `20261123.1-1` (Switch 2 Vulkan/NVK + Zink OpenGL/ES/EGL built on Mesa **26.2.2** `git-97d70925dc` and **zlib 1.3.1**) | `MIT` / Mesa / SGI / Khronos / zlib (`licenses/ouncevk-20261123.1/README.md`, `mesa-license.rst`, `zlib-license.txt`) |
| **`libounce`** (Switch 2 port of `libnx`, includes **mimalloc**) | `20261127-1` | `ISC` + `BSD` + `MIT` (`licenses/libnx-ISC.txt`, `licenses/libounce-ISC.txt`, `licenses/libounce-additional-notices.txt`, `licenses/mimalloc-MIT.txt`) |
| **devkitA64 `newlib`** | `4.6.0.20260123-4` | Multi-license BSD / FreeBSD / Red Hat / newlib notices (`licenses/newlib-COPYING.NEWLIB.txt`, `licenses/Runtime-supplement.txt`) |
| **devkitA64 GCC runtime** (`libgcc`, `libstdc++`, startup CRT objects) | `15.2.0-7` | `GPL-3.0-or-later WITH GCC-exception-3.1` (`licenses/GPL-3.0.txt`, `licenses/GCC-Runtime-Library-Exception.txt`, `licenses/Runtime-supplement.txt`) |
| **`libtirpc` reference notices** (XDR / ONC-RPC definitions referenced by toolchain/host environment) | `1.3.8` | BSD / Sun RPC notices (`licenses/libtirpc-notices.txt`) |

## 3. LibreWolf and uBlock Origin `1.77.4`

### LibreWolf `162.0.1-1`

The guest disk contains LibreWolf 162.0.1-1, the official LibreWolf linux-arm64 release (`librewolf-162.0.1-1-linux-arm64-package.tar.xz`, SHA-256 `2cd424d63995cd562a8588c41c970f03ca709508ef6d6658f34ec5e72556c244`), repackaged by NX2PC as the pacman package `librewolf 162.0.1-1` (`rootfs-build/librewolf/PKGBUILD`) with unchanged program files. LibreWolf is an independent project based on Mozilla Firefox and is licensed under the **Mozilla Public License 2.0**, with the further licenses listed in `about:license` (copies in `licenses/upstream-notices/librewolf-162.0.1/`). Corresponding source code: `librewolf-162.0.1-1.source.tar.gz` in the same release.

NX2PC **configures and adapts** LibreWolf for the Switch 2 with a separate NX2PC system configuration (`GPL-2.0-or-later`, source in `rootfs-build/librewolf/` and `rootfs-build/overlay/` of the NX2PC source code):

- a block of `defaultPref()` settings appended to `/usr/lib/librewolf/librewolf.cfg` (`rootfs-build/librewolf/nx2pc.cfg`): process and thread limits, JavaScript JIT with write-protected code, media decoding, software WebRender, English interface, dark theme, start page, telemetry and background services off, and normal browsing behaviour (cookies, history, and sign-ins kept across restarts, account sign-in/sync available); the default shortcut list uses `lockPref`, while individual tiles can be removed or pinned;
- LibreWolf's `/usr/lib/librewolf/distribution/policies.json`, changed to install the included uBlock Origin from a local file and to show new-tab shortcuts;
- `/usr/lib/nx2linux/bin/librewolf`: launcher (environment for Wayland and software rendering, Linux sandboxes off because LKL provides no namespaces or seccomp, lighter uBlock Origin filter selection and dark theme for the first starts through managed storage);
- `/usr/lib/nx2linux/librewolf/userChrome.css`: hides the expected "content sandbox disabled" notification;
- `/usr/share/applications/librewolf.desktop`: menu entry that uses the launcher.

LibreWolf is not affiliated with NX2PC and is not affiliated with or endorsed by Mozilla. Firefox® is a trademark of the Mozilla Foundation.

### uBlock Origin `1.77.4`

The guest disk contains `ublock.xpi` (`1.77.4`, SHA-256 `5ffd52b863d5a02a639423e90252f7a7f8866c5599e360970f4d1f69dfc4b74a`) in `/usr/lib/librewolf/distribution/`, byte-identical to the official release asset `uBlock0_1.77.4.firefox.signed.xpi` (signed by Mozilla's add-on service) by **Raymond Hill and contributors** (`https://github.com/gorhill/uBlock`), together with NX2PC managed-storage settings (`/usr/lib/nx2linux/ublock/{initial,standard}.json`). uBlock Origin is an independent project and is not affiliated with LibreWolf, Mozilla, or NX2PC.

- **Primary license:** GNU General Public License v3 (`licenses/ublock-1.77.4/LICENSE.txt`, `licenses/GPL-3.0.txt`). Source code: `uBlock-1.77.4.tar.gz` in the same release.
- **Bundled third-party components and filter attributions inside `ublock.xpi` (preserved in `licenses/ublock-1.77.4/`):**
  - `js-beautify`, `css-tree`, `hsluv`, `CodeMirror`: MIT (`licenses/ublock-1.77.4/lib-*-LICENSE.txt`)
  - `regexanalyzer`: see `licenses/ublock-1.77.4/lib-regexanalyzer-README.md`
  - `Inter` font: SIL OFL 1.1 (`licenses/ublock-1.77.4/font-Inter-OFL-1.1.txt`)
  - `Metropolis` font: Unlicense (`licenses/ublock-1.77.4/font-Metropolis-UNLICENSE.txt`)
  - `FontAwesome v4.7.0`: SIL OFL 1.1 (font), MIT (CSS/LESS), CC BY 3.0 (documentation) (`licenses/ublock-1.77.4/img-FontAwesome-v4.7.0-LICENSE.txt`)
  - `URLhaus filter`: CC0 1.0 (`licenses/ublock-1.77.4/assets-urlhaus-filter-LICENSE.md`)
  - `Peter Lowe's Ad and tracking server list` (`licenses/ublock-1.77.4/assets-pgl-yoyo-README.md`)
  - `EasyList` / `EasyPrivacy` and `Public Suffix List` (`MPL-2.0`) (`licenses/ublock-1.77.4/assets-easylist-headers.txt`)
  - `flagpedia.net` country flags: public domain (`licenses/ublock-1.77.4/img-flags-README.txt`)

## 4. Guest root filesystem packages (650 installed packages)

The guest packages are separate programs with their own licenses. The two guest source archives contain recipes and upstream sources for 336 package bases. LibreWolf has a separate source archive and a packaging recipe in the NX2PC source tree. See `SOURCE_ACCESS.md` for the index and additional archives.

All **650** installed guest packages are inventoried with exact versions, build dates, packagers, licenses, upstream URLs, and notice locations in `PACKAGE_MANIFEST.txt` and `licenses/GUEST-LICENSES.tsv`.

- **In-disk license directory (`rootfs/usr/share/licenses/`) & external bundle (`licenses/rootfs/`):** All 275 package license directories and 101 SPDX license/exception texts present in `/usr/share/licenses/` inside the guest disk image (3.35 MiB uncompressed) are also reproduced externally under `licenses/rootfs/` so every third-party notice can be inspected directly without mounting the ext4 disk.
- **Supplemented upstream notices (`licenses/upstream-notices/`):** For the **30** notice-bearing packages whose installed guest Pacman files omitted a `/usr/share/licenses/<pkg>/` subdirectory (`abseil-cpp`, `benchmark`, `cairo`, `dbus-broker`, `e2fsprogs`, `librewolf` + extracted `license.html` & vendor notices, `glycin`, `gumbo-parser`, `hunspell`, `libassuan`, `libblake3`, `liblc3`, `libldac`, `libraw`, `libtommath`, `mbedtls3`, `nspr`, `nss`, `onetbb`, `opencore-amr`, `perl`, `python`, `shaderc`, `spirv-tools`, `srt`, `taglib`, `union`, `vulkan-icd-loader`, `zeromq`, `zxing-cpp`), exact-version upstream `LICENSE`, `NOTICE`, `AUTHORS`, `COPYING`, and copyright files are bundled under `licenses/upstream-notices/`.
- **Special copyleft, notice, patent, and distribution conditions in guest packages:**
  - **Berkeley DB (`db5.3` `5.3.28-7`, Sleepycat):** Clause 3 (`licenses/rootfs/db5.3/LICENSE`) requires that redistributions include, or explain how to obtain, the complete source code of Berkeley DB **and** of the software that uses it. In this disk image these are `perl` and `jack2`; the sources of all three are included in the guest source archives.
  - **Fraunhofer FDK AAC (`libfdk-aac` `3.0.0-1`, `LicenseRef-Fraunhofer`):** Redistribution is allowed without fees if the complete license text is kept (`licenses/rootfs/libfdk-aac/NOTICE`) and the complete source code is made available free of charge (included in the guest source archives). The license grants **no patent license**; use for AAC encoding or decoding may require patent licenses from third parties. In this disk image only PipeWire's Bluetooth AAC codec plug-in (`pipewire-audio`, MIT) uses the library.
  - **LibRaw (`libraw` `0.22.3-1`, `CDDL-1.0` or `LGPL-2.1-only`, at the recipient's choice):** Source code is included in the guest source archives; notices in `licenses/upstream-notices/libraw-0.22.3/`. Used by `libkdcraw` and `libvips`.
  - **GPLv3 / LGPLv3 packages (`bash`, `coreutils`, `ffmpeg`, `gcc-libs`, `qt6-*`, `ublock.xpi`, etc.):** Subject to GPLv3 §6 / LGPLv3 §4 corresponding source and library relinking/replacement rules. Qt packages carry `GPL-3.0-only, LGPL-3.0-only, LicenseRef-Qt-Commercial, Qt-GPL-exception-1.0`; **no commercial Qt license is asserted or claimed**. Qt WebEngine Chromium and Rust ecosystem notices are included in `licenses/Chromium-licenses.txt` and `licenses/Rust-notices.txt`.
  - **LGPLv2.1 packages:** Subject to corresponding source and shared-library replacement or relinking provisions (`LGPL-2.1.txt`).
  - **MPL-2.0 / MPL-1.1 packages (`librewolf`, `nss`, `nspr`, `ca-certificates-mozilla`, `glycin`, `srt`, `zeromq`, `cairo`, `hunspell`, `taglib`):** Covered source code access and modification notices under MPL-2.0 §3.2 / MPL-1.1 §3.2.
  - **Apache-2.0 `NOTICE` and attribution packages (`abseil-cpp`, `benchmark`, `dbus-broker`, `gumbo-parser`, `libblake3`, `libcups`, `liblc3`, `libldac`, `llvm-libs`, `mbedtls3`, `onetbb`, `openssl`, `shaderc`, `spirv-tools`, `vulkan-icd-loader`, `zxing-cpp`, etc.):** Attribution notices (`LICENSE`, `NOTICE`, `AUTHORS`) preserved in `licenses/rootfs/` and `licenses/upstream-notices/`.
  - **Artwork & Fonts:** GNOME `adwaita-icon-theme` / `adwaita-cursors` / `adwaita-icon-theme-legacy` (`CC-BY-SA-3.0 OR LGPL-3.0-only`, GNOME Project); `sound-theme-freedesktop` (`GPL` / `CC-BY*`); Noto fonts (`OFL-1.1`, `licenses/noto-fonts-*`); Hack & DejaVu fonts (`licenses/rootfs/ttf-*`).

## 5. Trademarks and independence notice

- **Independent project:** NX2PC is an **independent open-source homebrew project** (`Project maintainer: EreCore (Dean Schroeder)`). It is **not affiliated with, endorsed by, sponsored by, or connected to Nintendo Co., Ltd.** Nintendo Switch and Nintendo Switch 2 are trademarks of Nintendo. NX2PC contains **no Nintendo code, keys, firmware, SDK files, or game assets**.
- **Linux®:** Linux® is the registered trademark of Linus Torvalds in the U.S. and other countries. NX2PC is not a product of, and is not endorsed by, Linus Torvalds or the Linux Foundation. The project name does not contain the Linux® mark; "Linux®" is used only to describe the software.
- **Arch Linux / Arch Linux ARM:** NX2PC is **based on Arch Linux ARM**: its guest disk uses Arch Linux ARM packages, including the unchanged `filesystem 2025.10.12-1` package (its `/usr/share/pixmaps/archlinux-logo*` files stay unchanged); the system identity `/etc/os-release` names NX2PC (`ID=nx2pc`, `ID_LIKE=arch`). NX2PC is **not an official release of Arch Linux or Arch Linux ARM** and is not endorsed by either project. The Arch Linux trademarks (`ARCH LINUX`, the stylized logo) belong to the Arch Linux Project Lead and Judd Vinet (`https://terms.archlinux.org/docs/trademark-policy/`).
- **Mozilla:** Firefox® and Mozilla® are trademarks of the Mozilla Foundation in the U.S. and other countries. NX2PC includes LibreWolf, an independent project based on Firefox (section 3); NX2PC and LibreWolf are not affiliated with, endorsed by, or sponsored by Mozilla.
- **Other trademarks:** KDE® is a registered trademark of KDE e.V. Sid Meier's Civilization VII, Mario Kart World, Qt, NVIDIA, and all other third-party names remain trademarks of their respective owners and are used only to identify the corresponding software or products.
