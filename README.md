# NX2PC

**Arch Linux ARM with the KDE Plasma desktop on Nintendo Switch 2. Formerly *NX2Linux*.**

NX2PC is a homebrew application. It runs a complete Linux® environment on the console itself, with a desktop, a web browser, a terminal and a package manager. Nothing is streamed, the system software stays as it is, and the microSD card needs no extra partition.

[Download](https://github.com/EreCore/NX2PC/releases) · [Installation](#installation) · [What works](#what-works) · [New since 0.5.1](#new-since-051) · [Manual](docs/MANUAL.md) · [Building from source](BUILDING.md)

> **Version 0.5.5** is the first release under the new name. If it is not in the [list of releases](https://github.com/EreCore/NX2PC/releases) yet, it is still being checked. The 0.5.1 pre-releases stay available there.

![The Plasma desktop on the console with the performance display switched on](docs/images/desktop-on-console.png)

*Taken on the console, development build of 24 December 2026. The performance display in the corner is off by default. It shows 0 FPS here because a desktop that stands still draws nothing new.*

| Start menu | File manager | Browser |
|---|---|---|
| ![Start menu](docs/images/start-menu.png) | ![Dolphin, the file manager](docs/images/dolphin.png) | ![LibreWolf with its start page](docs/images/librewolf.png) |

*Taken in the simulator on a PC. They show the release as it looks on a new installation. The [photos of earlier builds](https://github.com/EreCore/NX2PC/tree/v0.5.1-beta.1/screenshots/hardware) stay available.*

## A new name and a new browser

**NX2Linux is now NX2PC.** Linux® is a registered trademark of Linus Torvalds. Using it in the name of a product takes a [license from the Linux Foundation](https://www.linuxfoundation.org/legal/the-linux-mark), and this project has none. The new name does without the mark. We still use the word to describe what the software runs.

**LibreWolf takes the place of Firefox.** Firefox® is a trademark of Mozilla. Whoever changes Firefox, even just its start page or settings, may pass it on under that name only with [Mozilla's permission](https://www.mozilla.org/en-US/foundation/trademarks/distribution-policy/). NX2PC has to change such settings, because the browser would otherwise need more memory and threads than the console has. Development builds after 0.5.1 included Firefox. This release includes [LibreWolf](https://librewolf.net) instead, an independent browser based on Firefox, with uBlock Origin.

These are the reasons of this project, not legal advice.

## Installation

**You need**

- a Nintendo Switch 2 that can already start homebrew applications. NX2PC does not include or explain any tool for this.
- a FAT32 or exFAT microSD card with at least 10 GB of free space
- **Mario Kart World** as the title through which you open the homebrew menu. The desktop needs its large memory. Other titles are not tested with this version.

**Step by step**

1. Switch the console off and put its microSD card into your computer.
2. Download **`NX2PC-0.5.5.zip`** from the [releases](https://github.com/EreCore/NX2PC/releases) (1.4 GB).
3. Extract the ZIP straight into the top folder of the card. If your computer asks whether to merge the `switch` folder, say yes. The card then looks like this:

   ```text
   switch/
   └── NX2PC/
       ├── NX2PC.nro
       └── disk/
           ├── root.000
           ├── ...
           └── root.007
   ```

4. Eject the card safely, put it back into the console and switch the console on.
5. Open the homebrew menu through Mario Kart World and start **NX2PC**. The first start takes about seven seconds longer, because NX2PC brings its Linux disk up to date.
6. Press **Plus** and choose **Choose a Wi-Fi network**.
7. Press **Plus** again and choose **Start KDE Plasma**. The first start of the desktop also takes a little longer.

**To quit,** choose **Plus → Close application** and then **Plus → Exit NX2PC**. Wait for the homebrew menu before you switch the console off.

**If you already have an installation:** NX2PC uses its own folder. An old `switch/NX2Linux` folder is left alone, and its programs and files do not move over. If the card already has a `switch/NX2PC/disk` folder, back up all its `root.*` files together and delete them before you extract the ZIP, there may be more than eight.

**Buttons:** the left stick moves the pointer, **A** and **B** are the mouse buttons, **Y** opens the keyboard, **X** is Enter.

### Installing programs

Open **Konsole** on the desktop. Update the system once, then install what you like:

```bash
pacman -Syu
pacman -S supertux
```

New programs appear in the start menu. The Linux disk starts with 8 GB and grows by itself when it gets full.

## New since 0.5.1

| | 0.5.1 | 0.5.5 |
|---|---|---|
| Installation | an installer on an Arch Linux PC | extract one ZIP file |
| Graphics | drawn by the processor | graphics chip, through OunceVK and Zink |
| Desktop | usable, but slow | 60 frames per second |
| 3D games | no | yes, SuperTuxKart at 60 frames per second |
| Sound | no | yes |
| Web browser | none included | LibreWolf with uBlock Origin |
| Linux disk | always 8 GB | starts with 8 GB, grows up to 256 GB |

**Graphics chip.** The desktop, video in `mpv` and 3D games are drawn by the graphics chip. A 1080p video in `mpv` takes 15 % of the processor.

**Speed.** Moving windows, scrolling and switching tabs stay at 60 frames per second on the console. LibreWolf opens in about 4 seconds, or 7 seconds when nothing is in memory yet. Downloads no longer slow the desktop down.

**Memory.** 32 heavy web pages stayed open in 32 tabs without a crash. Programs now see how much memory is really free, so the browser can unload tabs in time, and memory that is no longer used is given back.

**A disk that grows.** It starts with 8 GB and grows in steps of 1 GB while Linux is running. Part of the microSD card always stays free (2 to 8 GB, depending on its size), so small cards do not fill up. **Plus → Linux storage** sets a limit. The disk does not shrink again.

**Fixed on the way.** Some of these faults only existed in development builds:

- NX2PC returns cleanly to the homebrew menu, even if a program left something running.
- Closed programs end at once. Zombie processes, and a file manager that kept running for 60 seconds, are gone.
- Network stalls of up to 30 seconds are gone.
- Sound no longer leaves memory behind, and a program with 44.1 kHz sound no longer slows all others down.
- Pictures in GIMP are no longer black.
- `pacman` creates its key ring when it is first used. It no longer happens while NX2PC starts, where 0.5.1 could hang.

## What works

Tested on 24 December 2026 on a console, with Mario Kart World as the host title:

| Program | Start | Frames per second | Notes |
|---|---:|---:|---|
| KDE Plasma | 6 s to the first picture | 60 | Dolphin, Konsole, Kate, KCalc, System Settings |
| LibreWolf | 4 s | 60 while scrolling | video with sound |
| SuperTuxKart | 3 s | 60 in a race | 3D at 1024×576 |
| SuperTux | 8 s | 60 | |
| OpenTTD | 3 s | 60 | |
| Pingus | 6 s | 41 | the game's own limit |
| DOSBox | 1 s | – | draws only changes |
| mpv, 720p and 1080p | 4 s | 30 of 30 | sound in sync |
| GIMP | 20 s | 37 while painting | |
| Audacity | 13 s | – | plays, cannot record |

Without a window: Git, Python with NumPy, Clang, CMake, nginx, Valkey, and Node.js with `--jitless`.

| Does not work yet | Why |
|---|---|
| LibreOffice, Java, Box64, Node.js without `--jitless` | They create program code while they run. The console does not allow that in the way they do it. |
| VLC and other programs that need X11 | There is no X11. Use `mpv` for videos. |
| GCC, Go | They are built for a fixed memory address. Clang works. |
| Luanti, Chromium B.S.U. | They need older desktop OpenGL. |
| vkQuake and other programs with Vulkan windows | There are no Vulkan windows yet. |

More details are in the [release notes](https://github.com/EreCore/NX2PC/releases).

## Known limits

- **Security:** everything runs as root, and the browser runs without its process sandbox. Do not sign in to sensitive accounts or open websites you do not trust.
- **Network:** programs on the console can reach other devices, but other devices cannot connect to a server on the console.
- **Controller:** it works as a mouse and keyboard. Games do not see a gamepad.
- **Microphone:** there is none, so programs cannot record.
- **Not tested with this version:** USB mouse and keyboard, touch, full-screen games, sleep mode, wired network.
- **One unexplained stop:** one of nine test sessions ended without a message while a program was starting. It has not happened again, and the Linux disk was not damaged. Save your work, as on any computer.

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
