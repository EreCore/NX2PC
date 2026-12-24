# NX2PC hardware test scope (0.5.5)

Only runs on physical Nintendo Switch 2 hardware (firmware `23.0.1`) are listed. PC and QEMU simulator runs are not hardware validation. The hardware test status of the final release package is stated in the GitHub release notes of `v0.5.5`.

| Host title | Title ID | Observed on hardware |
|---|---|---|
| **Sid Meier's Civilization VII** | `0100c3601518c000` | Terminal, network with `pacman`, and single KDE applications on the framebuffer (`linuxfb`) with builds 0.2.4–0.4.1. Full KDE Plasma is not available because of the host's ~2 MiB system-resource limit. GPU acceleration not verified. |
| **Mario Kart World** | `0400c3f00006e000` | Full KDE Plasma 6 with OunceVK-GL GPU compositing (60 FPS), speaker audio with sleep/wake recovery, video and audio in the earlier browser, several tabs, clean exit and relaunch, all with 0.5.5 development builds. |
