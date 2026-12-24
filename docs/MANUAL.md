# NX2PC 0.5.5 manual

*This is the README that comes with the release, with all details about storage, controls and the browser. For a short start see the [README](../README.md) of the project.*

**NX2PC – A Linux® environment for Nintendo Switch 2**

**Project maintainer: EreCore (Dean Schroeder)**

NX2PC is an **independent open-source homebrew project** that runs a Linux® environment based on **Arch Linux ARM** with the **KDE Plasma 6** desktop on a Nintendo Switch 2. It is not an official release of Arch Linux or Arch Linux ARM, and it is not affiliated with, endorsed by, or sponsored by Nintendo, the Linux Foundation, Linus Torvalds, Arch Linux, Arch Linux ARM, KDE, LibreWolf, Mozilla, or any other third party named in this document.

The release includes:

- the NX2PC host program (`NX2PC.nro`), which runs the Linux Kernel Library (LKL) as a homebrew application,
- a ready-to-use guest disk (`disk/root.000`–`root.007`) with Arch Linux ARM packages, KDE Plasma 6 (Breeze Dark), US English locale (`en_US.UTF-8`) and US keyboard layout. It starts with 8 GiB and [grows by itself](#storage) when Linux needs more,
- GPU-accelerated desktop compositing through OunceVK-GL, with a Mesa 26.3.1 software renderer (softpipe) as fallback,
- the **LibreWolf** web browser with the **uBlock Origin 1.77.4** add-on, configured for the console (see [LibreWolf and uBlock Origin](#librewolf-and-ublock-origin)),
- a performance overlay (frame rate, CPU, memory, processes). It is off by default and can be switched on in the Plus menu.

---

## Installation

### Requirements

- A Nintendo Switch 2 that can already start homebrew applications (`.nro` files) from a homebrew menu. NX2PC does not include, provide, or explain any tool for this.
- A FAT32 or exFAT microSD card with at least **9 GiB** of free space. The guest disk takes more only when you install more, and never fills the card (see [Storage](#storage)).
- A computer with a ZIP extractor (`unzip`, 7-Zip, or a file manager).

### Step 1: Download and extract

Download **`NX2PC-0.5.5.zip`**, compare its SHA-256 checksum with `NX2PC-0.5.5.zip.sha256`, and extract it to a temporary folder on your computer. `SHA256SUMS` inside the archive lists the checksum of every extracted file (`sha256sum -c SHA256SUMS`).

> If an older `sdmc:/switch/NX2PC/` installation exists on your card, back up the whole folder first. The files `disk/root.000` and up (there may be more than eight) hold your Linux apps, settings, and personal files; replacing them resets the guest disk. To start over, delete all old `root.*` files before you copy the new ones.

### Step 2: Copy the files to the microSD card

Copy the extracted `switch` folder into the **root directory of the microSD card** (`sdmc:/`) and merge it with the existing `sdmc:/switch/` folder without deleting other homebrew. Do not create extra folders (for example `sdmc:/NX2PC-0.5.5/switch/...`). The result must look like this:

```text
sdmc:/
└── switch/
    └── NX2PC/
        ├── LICENSE                 (GNU GPL version 2)
        ├── NX2PC.nro               (NX2PC host program)
        ├── THIRD_PARTY_NOTICES.md  (third-party credits and licenses)
        ├── installed-utc.txt       (release timestamp, used as the lowest valid guest clock time)
        ├── disk/
        │   ├── root.000
        │   ├── ...
        │   └── root.007
        └── licenses/               (full license texts and package notices)
```

`README.md`, `PACKAGE_MANIFEST.txt`, `SOURCE_ACCESS.md`, and `SHA256SUMS` from the top level of the archive are reference documents; they can stay on your computer.

### Step 3: Eject the card safely

1. Check that `NX2PC.nro` and all eight disk segments (`root.000`–`root.007`) are in `sdmc:/switch/NX2PC/`.
2. Eject the microSD card safely on your computer so that all writes are completed.
3. Insert the card while the Switch 2 is **powered off**.

### Step 4: Start NX2PC

1. Open your homebrew menu through a host title from the tested list below.
2. Select **NX2PC**.
3. When the Linux terminal appears, press **Plus (+)** to open the menu:
   - **Enable network / check status** or **Choose a Wi-Fi network** connects to the internet.
   - **Start KDE Plasma** starts the desktop (large-memory host titles only).
   - The first desktop start creates system caches and takes longer than later starts.

---

## Tested host titles

Only titles that were run on physical Switch 2 hardware are listed; the observations come from the builds named in the table. Other titles have not been tested, even where a menu text mentions them as examples. The GitHub release notes state the hardware test status of the final release package.

| Host title (title ID) | Firmware and builds | Observed on hardware | Limits |
|---|---|---|---|
| **Sid Meier's Civilization VII** (`0100c3601518c000`) | `23.0.1` (development builds 0.2.4–0.4.1) | Linux kernel start, Bash shell, Wi-Fi with NAT and `pacman`, single KDE applications (Konsole, Dolphin, System Settings) on the framebuffer. | About 2 MiB of host system resources: **KDE Plasma is not available**; GPU acceleration not verified. |
| **Mario Kart World** (`0400c3f00006e000`) | `23.0.1` (0.5.5 development builds) | Full KDE Plasma 6 with KWin and OunceVK-GL GPU compositing (60 FPS), built-in speaker with sleep/wake audio recovery, web video and audio playback, several tabs, clean exit and relaunch. Programs and 3D games installed with `pacman` ([list](#installing-programs)), guest disk grown from 8 to 13 GiB. The release program ran on 24 December 2026 without an error. | Needed for the full desktop. The browser runs without its process sandbox (see below). |

---

## Controls and safe shutdown

| Action | Input |
|---|---|
| Open / close the NX2PC menu | **Plus (+)** |
| Confirm / back | **A** / **B** |
| Show / hide the on-screen keyboard | **Y** |
| Move the pointer (desktop) | **Left stick** or USB mouse |
| Left / right click | **A** / **B** or USB mouse |
| Enter key in desktop applications | **X** |
| Scroll terminal history | **L** / **R** |
| Size and limit of the guest disk | In the terminal: **Plus → Linux storage**, change the limit with **A** |
| Performance overlay (Off / Mini / Standard / Extended), off by default | In the desktop: **Plus → Performance overlay**, change with **←/→** |

**Always exit cleanly before you remove the card or power off:** in KDE Plasma choose **Plus → Close application** to return to the terminal, then **Plus → Exit NX2PC**. Wait until the homebrew menu is back.

---

## Installing programs

Connect to Wi-Fi, open **Konsole** in Plasma and update the system once. Then install what you like, for example a game:

```bash
pacman -Syu
pacman -S supertux
```

The programs appear in the start menu. The first installation takes about ten seconds longer, because `pacman` creates its key ring. The guest disk grows by itself when it gets full (see [Storage](#storage)).

| Tested on 24 December 2026 | Programs |
|---|---|
| **Work on the console** | SuperTuxKart (3D, 60 frames per second), SuperTux, OpenTTD, Pingus, DOSBox, GIMP, Audacity (playback only), mpv, Kate, KCalc, Git, Python with NumPy, Clang, CMake, nginx, Valkey, Node.js with `--jitless` |
| **Do not work yet** | LibreOffice, Java, Node.js without `--jitless`, Box64, Thunderbird, GCC and Go (Clang works), VLC (on the disk, but it needs X11; install `mpv` for video files) and other programs that need X11, Telegram, vkQuake and other programs with Vulkan windows, Luanti and Chromium B.S.U. |

Other devices cannot connect to servers on the console. There is no microphone, and games do not see a gamepad: the controller moves the pointer and presses keys. The GitHub release notes list start times, frame rates and the reasons.

---

## Storage

The guest disk starts with 8 GiB, about 3.5 GiB of it free. When less than 1 GiB is left, NX2PC adds another file of 1 GiB (`root.008`, `root.009`, ...) to `sdmc:/switch/NX2PC/disk/` while Linux keeps running. The card therefore holds what Linux uses plus about 2 GiB at most. Linux programs see the space that can still be added as free space.

- **The microSD card is never filled.** A twentieth of the card always stays free for games and updates, but at least 2 GiB and at most 8 GiB. NX2PC measures the card before every step. On a full card Linux reports `No space left on device`, like any computer with a full disk, and existing files stay intact.
- **You can set a limit:** **Plus → Linux storage** shows the size and the possible size. **A** changes the limit: automatic (up to 256 GiB), 16, 32, 64, 128 GB, or no growth.
- **The disk does not become smaller again** when you delete files in Linux.
- **Back up and restore all `root.*` files together.** Delete the `root.*` files on the card before you copy a backup back. If a file is missing or incomplete, NX2PC says so when it starts.

A disk from an earlier NX2PC 0.5.5 build grows in the same way. Nothing has to be converted.

---

## LibreWolf and uBlock Origin

The guest disk includes:

- **LibreWolf 162.0.1-1** (an independent, privacy-focused build of Firefox): the official LibreWolf linux-arm64 release, repackaged as a pacman package with unchanged program files.
- **uBlock Origin 1.77.4** by Raymond Hill and contributors: the official release file signed by Mozilla's add-on service, unchanged (SHA-256 `5ffd52b863d5a02a639423e90252f7a7f8866c5599e360970f4d1f69dfc4b74a`).

NX2PC **configures and adapts** both programs with a separate NX2PC system configuration so that they run reliably within the memory, thread, and graphics limits of the Switch 2:

| File in the guest | Purpose |
|---|---|
| `/usr/lib/librewolf/librewolf.cfg` (NX2PC block at the end) | Default preferences: one content process, limited thread pools, JavaScript JIT with write-protected code, media decoding through the RDD process with PulseAudio/PipeWire output, software WebRender, English (US) interface, dark theme, `about:home` start page with search, logo, and shortcuts (no widgets, stories, or sponsored content), the window stays open when the last tab is closed, telemetry and background services off. Normal browsing: cookies, history, and sign-ins are kept across restarts, and account sign-in/sync is available. The default shortcut list is locked with `lockPref` and includes Wikipedia, YouTube, Reddit and GitHub. You can remove individual tiles or pin your own. |
| `/usr/lib/librewolf/distribution/policies.json` | LibreWolf's policies, with uBlock Origin installed from the local file below and new-tab shortcuts on. |
| `/usr/lib/librewolf/distribution/ublock.xpi` | The unchanged, signed uBlock Origin 1.77.4 release. |
| `/usr/lib/nx2linux/bin/librewolf` | Launcher: Wayland and software rendering settings, turns off the Linux sandboxes that the LKL kernel cannot provide, and gives uBlock Origin a lighter filter-list selection and its dark theme for the first starts (as managed storage; the user's own settings apply afterwards). |
| `/usr/lib/nx2linux/librewolf/userChrome.css` | Hides the "content sandbox disabled" notification, which is expected on this system. |
| `/usr/share/applications/librewolf.desktop` | Menu entry that starts LibreWolf through the launcher above. |

**Security note:** because LKL provides no namespaces or seccomp, the browser runs **without its process sandbox**, and all guest sessions run as `root`. Do not sign in to sensitive accounts or open untrusted websites.

LibreWolf is an independent project and is not affiliated with NX2PC; it is not affiliated with or endorsed by Mozilla. Firefox® is a trademark of the Mozilla Foundation. uBlock Origin is an independent project and is not affiliated with LibreWolf, Mozilla, or NX2PC.

---

## Diagnostics

Session and crash logs are written to `sdmc:/NX2Diagnostics/NX2PC/` on the microSD card so that problems can be examined and sent to the maintainer. NX2PC has no telemetry and never sends data on its own.

---

## Source code and licenses

- `NX2PC.nro` statically links the Linux Kernel Library (GPL-2.0), OunceVK-GL (MIT / Mesa / zlib), libounce (ISC / MIT), newlib, and the GCC runtime libraries. The combined program is licensed under the **GNU General Public License, version 2** (`switch/NX2PC/LICENSE`).
- The guest disk contains separate programs that keep their own licenses (GPL, LGPL, MPL, and others). They are listed with version, license, and notice location in `PACKAGE_MANIFEST.txt` and `switch/NX2PC/licenses/GUEST-LICENSES.tsv`.
- The companion source bundle covers the program, the browser and the guest packages. `SOURCE_ACCESS.md` lists every source archive with its SHA-256 checksum and the binary components it covers.
- Third-party credits and license conditions: `switch/NX2PC/THIRD_PARTY_NOTICES.md` and `switch/NX2PC/licenses/`.

## Trademarks

Linux® is the registered trademark of Linus Torvalds in the U.S. and other countries. The project name NX2PC does not contain the Linux® mark; "Linux®" is used only to describe the software. Arch Linux and the Arch Linux logo are trademarks of the Arch Linux project; NX2PC is based on Arch Linux ARM and is not an official Arch Linux or Arch Linux ARM product. LibreWolf is the name of the LibreWolf project. Firefox® and Mozilla® are trademarks of the Mozilla Foundation. KDE® is a registered trademark of KDE e.V. Nintendo Switch is a trademark of Nintendo. Sid Meier's Civilization VII and Mario Kart World are trademarks of their respective owners. All other names are the property of their respective owners and are used only to identify the corresponding software or products.
