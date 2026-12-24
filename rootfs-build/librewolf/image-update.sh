#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# NX2PC 0.5.5: turns the previous guest image into the NX2PC disk.
# Runs inside the guest as root (sandbox: nx2run). Package versions stay as
# they are except firefox -> librewolf (its dependencies stay installed).
set -euo pipefail
log() { printf 'nx2pc-image: %s\n' "$*"; }
pkg=/tmp/librewolf-162.0.1-1-aarch64.pkg.tar.zst
pacman_opts=(--noconfirm --disable-sandbox)
pacman --help 2>&1 | grep -q -- --disable-sandbox || pacman_opts=(--noconfirm)
log "remove firefox (dependencies stay)"
pacman -Rdd "${pacman_opts[@]}" firefox
log "install librewolf"
pacman -U "${pacman_opts[@]}" "$pkg"
log "remove Firefox configuration left outside the package"
rm -rf /usr/lib/firefox /usr/lib/mozilla/managed-storage/uBlock0@raymondhill.net.json
rm -f /usr/lib/nx2linux/bin/firefox
rm -rf /usr/lib/nx2linux/firefox
log "NX2PC files on top of the packages (rootfs-build/overlay, as tools/make-disk.sh)"
rm -f /etc/os-release   # a symlink to ../usr/lib/os-release (filesystem): NX2PC's own file instead
tar -xf /tmp/nx2pc-overlay.tar -C / --no-overwrite-dir
log "clean up"
rm -rf /var/cache/pacman   # not on the previous disk either (pacman creates it again)
rm -f "$pkg" /tmp/nx2pc-overlay.tar /tmp/image-update.sh
pacman -Q librewolf
! pacman -Q firefox 2>/dev/null
pacman -Qdtq || true
log "done"
