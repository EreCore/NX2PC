# NX2PC

**Arch Linux ARM with the KDE Plasma desktop on Nintendo Switch 2. Formerly *NX2Linux* ([why?](#a-new-name-and-a-new-browser)).**

NX2PC is a homebrew application. It runs a complete Linux® environment on the console itself, with a desktop, a web browser, a terminal and a package manager. Nothing is streamed, the system software stays as it is, and the microSD card needs no extra partition.

> [!IMPORTANT]
> **You only need one file: [`NX2PC-0.5.5.zip`](https://github.com/EreCore/NX2PC/releases/download/v0.5.5/NX2PC-0.5.5.zip).** Extract it to your microSD card and start. The complete Linux system is inside. You no longer need a PC with Arch Linux. → [Step by step](#download-and-installation)

[What's new](#whats-new--performance-boosts-051--055) · [Installation](#download-and-installation) · [What works](#what-works) · [Known limits](#known-limits) · [Manual](docs/MANUAL.md) · [All releases](https://github.com/EreCore/NX2PC/releases) · [Building from source](BUILDING.md)

![The Plasma desktop on the console with the performance display switched on](docs/images/desktop-on-console.png)

*Taken on the console, development build of 24 December 2026. The performance display in the corner is off by default. It shows 0 FPS here because a desktop that stands still draws nothing new.*

| Start menu | File manager | Browser |
|---|---|---|
| ![Start menu](docs/images/start-menu.png) | ![Dolphin, the file manager](docs/images/dolphin.png) | ![LibreWolf with its start page](docs/images/librewolf.png) |

*Taken in the simulator on a PC. They show the release as it looks on a new installation. The [photos of earlier builds](https://github.com/EreCore/NX2PC/tree/v0.5.1-beta.1/screenshots/hardware) stay available.*

## What's new & performance boosts (0.5.1 → 0.5.5)

| | NX2Linux 0.5.1 | NX2PC 0.5.5 |
|---|---|---|
| **Setup** | an installer on an x86-64 PC with Arch Linux, 32 GB free there | **extract one ZIP file**, any computer |
| **Graphics** | drawn by the processor | **graphics chip**, through OunceVK and Zink |
| **Desktop** | slow, 30 frames per second at most | **60 frames per second** |
| **Processor** | Linux used one core | **six cores** |
| **Games** | no graphics acceleration | **60 frames per second** in SuperTuxKart (3D), SuperTux and OpenTTD |
| **Video** | no graphics acceleration, no sound | **1080p in `mpv`** without dropped pictures, 15 % of the processor |
| **Sound** | none | **yes**, through PipeWire, PulseAudio and ALSA |
| **Web browser** | none included | **LibreWolf** with uBlock Origin, 32 heavy tabs without a crash |
| **Linux disk** | always 8 GB | **grows while you use it**, from 8 up to 256 GB, and never fills the card |
| **`pacman`** | set up its keys at the first start and could hang there | **ready to use**, nothing to set up |
| **Closing** | closing the desktop could hang | **returns cleanly** to the homebrew menu |

### Measured on the console

| Version 0.5.5 | Opens in | Frames per second |
|---|---:|---:|
| KDE Plasma | 6.3 s to the first picture | 60 |
| LibreWolf | 4.2 s, or 7.2 s with nothing in memory yet | 60 while scrolling |
| SuperTuxKart, 3D at 1024×576 | 3.2 s | 60 in a race |
| SuperTux | 7.6 s | 60 |
| OpenTTD | 2.7 s | 60 |
| mpv with a 1080p video | 3.5 s | 30 of 30 |
| Dolphin, Konsole, Kate, KCalc | 1.3 to 3.3 s | – |

- **Memory comes back.** With 32 heavy web pages in 32 tabs the whole system used 6.2 GiB at most. After everything was closed, it was back at 1.7 GiB.
- **The disk grows during use.** It grew five times while Linux was running, from 8 to 13 GiB, in 0.9 to 6 seconds each. During one of these steps SuperTuxKart was running, and it kept its 60 frames per second.

*Measured on 23 and 24 December 2026 with Mario Kart World as the host title.*

### The same test with both versions

No times were taken on a console for 0.5.1. So here are both versions in our PC simulator. It has no graphics chip, the processor draws everything in both columns:

| PC simulator | 0.5.1 | 0.5.5 (early development build) |
|---|---:|---:|
| Start of KDE Plasma | 76.9 s | **15.9 s** |
| Frames per second on the desktop | 1.95 | **16.5 to 18.2** |
| Most memory in use | 2554 MiB | **2029 MiB** |

<details>
<summary><b>More faults that are gone</b> (some of them only existed in development builds)</summary>

- Closed programs end at once. Zombie processes, and a file manager that kept running for 60 seconds, are gone.
- Downloads no longer slow the desktop down, and network stalls of up to 30 seconds are gone.
- Programs see how much memory is really free, so the browser can unload tabs in time.
- Sound no longer leaves memory behind, and a program with 44.1 kHz sound no longer slows all others down.
- Pictures in GIMP are no longer black.

All details are in the [release notes](https://github.com/EreCore/NX2PC/releases/tag/v0.5.5).

</details>

## Download and installation

**No Arch Linux on your PC, no installer, no key ring to set up.** Version 0.5.1 needed an x86-64 PC with Arch Linux, where an installer downloaded all packages and built the Linux disk. Now the finished system is in the ZIP file. Any computer that can open a ZIP file will do.

**You need**

- a Nintendo Switch 2 that can already start homebrew applications. NX2PC does not include or explain any tool for this.
- **Mario Kart World** as the title through which you open the homebrew menu. The desktop needs its large memory. Other titles are not tested with this version.
- a FAT32 or exFAT microSD card with at least 10 GB of free space

### 1. Download

Download **[`NX2PC-0.5.5.zip`](https://github.com/EreCore/NX2PC/releases/download/v0.5.5/NX2PC-0.5.5.zip)** (1.4 GB). You do not need any other file from the release page, and not "Source code (zip)" either.

### 2. Put it on the microSD card

Switch the console off and put its microSD card into your computer. Extract the ZIP to the **top level of the card**, not into a new folder:

- **Windows:** right-click the ZIP and choose **Extract All**. Windows suggests a folder that ends in `NX2PC-0.5.5`. Replace the whole path with the drive letter of the card, for example `E:\`.
- **macOS:** open the ZIP. In the new folder, open `switch` and copy the folder `NX2PC` into the `switch` folder on the card. If the card has no `switch` folder yet, copy the whole `switch` folder.
- **Linux:** `unzip NX2PC-0.5.5.zip -d /path/to/the/card`

This takes a few minutes, because the Linux disk has 8 GB. Other homebrew on the card stays as it is.

### 3. Check that it is in the right place

```text
sdmc:/                     the top level of the microSD card
└── switch/
    └── NX2PC/
        ├── NX2PC.nro      the program
        ├── disk/
        │   ├── root.000   the Linux disk, eight files
        │   ├── ...
        │   └── root.007
        └── licenses/
```

| | |
|---|---|
| ✅ right | `sdmc:/switch/NX2PC/NX2PC.nro` |
| ❌ one folder too many | `sdmc:/NX2PC-0.5.5/switch/NX2PC/NX2PC.nro` |
| ❌ one folder too many | `sdmc:/switch/switch/NX2PC/NX2PC.nro` |

If there is a folder too many, move the folder `NX2PC` to `sdmc:/switch/`.

### 4. Start

1. Eject the card safely, put it back into the console and switch the console on.
2. Open the homebrew menu through Mario Kart World and start **NX2PC**. The first start takes about seven seconds longer, because NX2PC prepares its Linux disk. It does that by itself. Then a terminal appears.
3. If the console is not online yet, press **Plus** and choose **Choose a Wi-Fi network**.
4. Press **Plus** and choose **Start KDE Plasma**. The very first start of the desktop also takes a little longer.

### 5. Quit

Choose **Plus → Close application** to leave the desktop, then **Plus → Exit NX2PC**. Wait for the homebrew menu before you switch the console off.

**Buttons:** the left stick moves the pointer, **A** and **B** are the mouse buttons, **Y** opens the keyboard, **X** is Enter.

### Installing programs

Open **Konsole** on the desktop. Update the system once, then install what you like:

```bash
pacman -Syu
pacman -S supertux
```

New programs appear in the start menu. The first time, `pacman` makes its key ring by itself, which takes about ten seconds.

### If you already have an installation

NX2PC uses its own folder. An old `switch/NX2Linux` folder is left alone, and its programs and files do not move over. If the card already has a `switch/NX2PC/disk` folder, back up all its `root.*` files together and delete them before you extract the ZIP, there may be more than eight.

## What works

Tested on the console: everything in the table [above](#measured-on-the-console), and

- **with a window:** Pingus (41 frames per second, the game's own limit), DOSBox, GIMP (opens in about 20 s), Audacity (plays, cannot record), System Settings
- **without a window:** Git, Python with NumPy, Clang, CMake, nginx, Valkey, and Node.js with `--jitless`

| Does not work yet | Why |
|---|---|
| LibreOffice, Java, Box64, Node.js without `--jitless` | They create program code while they run. The console does not allow that in the way they do it. |
| VLC and other programs that need X11 | There is no X11. Use `mpv` for videos. |
| GCC, Go | They are built for a fixed memory address. Clang works. |
| Luanti, Chromium B.S.U. | They need older desktop OpenGL. |
| vkQuake and other programs with Vulkan windows | There are no Vulkan windows yet. |

## Known limits

- **Security:** everything runs as root, and the browser runs without its process sandbox. Do not sign in to sensitive accounts or open websites you do not trust.
- **Network:** programs on the console can reach other devices, but other devices cannot connect to a server on the console.
- **Controller:** it works as a mouse and keyboard. Games do not see a gamepad.
- **Microphone:** there is none, so programs cannot record.
- **Linux disk:** it does not shrink again. **Plus → Linux storage** sets a limit. Part of the microSD card always stays free (2 to 8 GB, depending on its size).
- **Not tested with this version:** USB mouse and keyboard, touch, full-screen games, sleep mode, wired network.
- **One unexplained stop:** one of nine test sessions ended without a message while a program was starting. It has not happened again, and the Linux disk was not damaged. Save your work, as on any computer.

## A new name and a new browser

**NX2Linux is now NX2PC.** Linux® is a registered trademark of Linus Torvalds. Using it in the name of a product takes a [license from the Linux Foundation](https://www.linuxfoundation.org/legal/the-linux-mark), and this project has none. The new name does without the mark. We still use the word to describe what the software runs.

**LibreWolf takes the place of Firefox.** Firefox® is a trademark of Mozilla. Whoever changes Firefox, even just its start page or settings, may pass it on under that name only with [Mozilla's permission](https://www.mozilla.org/en-US/foundation/trademarks/distribution-policy/). NX2PC has to change such settings, because the browser would otherwise need more memory and threads than the console has. Development builds after 0.5.1 included Firefox. This release includes [LibreWolf](https://librewolf.net) instead, an independent browser based on Firefox, with uBlock Origin.

These are the reasons of this project, not legal advice.

## Next: 0.5.6

In progress, without a date:

- connections from other devices, for example to a game server or SSH on the console
- the controller as a real gamepad in games
- perhaps X11 programs and older desktop OpenGL

## Reporting a problem

Open an [issue](https://github.com/EreCore/NX2PC/issues) with your firmware version, the title you started from and what you did last. NX2PC writes its logs to `NX2Diagnostics/NX2PC/` on the microSD card. **Look through a log before you upload it: it can contain the name of your Wi-Fi network.** NX2PC never sends anything by itself.

## Development and AI assistance

NX2PC was initiated and is maintained by **EreCore**.

The project is developed through human-directed engineering and AI-assisted software development. AI tools used during development include Anthropic Claude Code, OpenAI Codex, OpenAI ChatGPT, and Google Antigravity / Gemini. They have assisted with implementation, debugging, performance optimization, testing, technical research, and documentation. EreCore oversees project direction, architectural decisions, hardware validation, and release management.

The source code of the release is at the tag [`v0.5.5`](https://github.com/EreCore/NX2PC/tree/v0.5.5). See [BUILDING.md](BUILDING.md). The code of 0.5.1 stays in the history of this repository.

## License and credits

The console program is licensed under the **GNU GPL, version 2** ([LICENSE](LICENSE)). The programs on the Linux disk keep their own licenses. The release includes the sources of all parts; `SOURCE_ACCESS.md` lists them. Credits and terms of third-party parts are in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

NX2PC is built on the work of the developers of Linux and LKL, Arch Linux ARM, KDE, Qt, Mesa, OunceVK, Wayland, PipeWire, LibreWolf, uBlock Origin, devkitPro, libounce, libnx and many others.

NX2PC is an independent project. It is not affiliated with or endorsed by Nintendo, the Linux Foundation, Linus Torvalds, Arch Linux, Arch Linux ARM, KDE, LibreWolf, Mozilla or the makers of the games named here. Linux® is the registered trademark of Linus Torvalds in the U.S. and other countries. Firefox® is a trademark of the Mozilla Foundation. All other names belong to their owners. The software is experimental and comes without any warranty.
