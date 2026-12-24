#!/bin/bash
# Builds the Arch Linux ARM guest root (rootfs/) with the real pacman as a
# fake root (user namespace). Install scriptlets and hooks cannot run here
# (aarch64 programs): they are recorded in rootfs/var/lib/nx2linux/pending-hooks
# and run on the first start inside NX2PC (or in the sandbox).
# Usage: build-rootfs.sh <package>...
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
R=$ROOT/rootfs
CONF=$ROOT/rootfs-build/pacman-alarm.conf
KEYS=$ROOT/toolchain/alarm/keyring-root/usr/share/pacman/keyrings
mkdir -p "$R/var/lib/pacman" "$R/etc/pacman.d" "$ROOT/cache/pkg-aarch64" "$R/var/lib/nx2linux"
unshare -r bash -s "$R" "$CONF" "$KEYS" "$ROOT/cache/pkg-aarch64" "$@" <<'INNER'
set -euo pipefail
R=$1; CONF=$2; KEYS=$3; CACHE=$4; shift 4
G=$R/etc/pacman.d/gnupg
if [ ! -f "$G/pubring.gpg" ] && [ ! -f "$G/pubring.kbx" ]; then
  pacman-key --gpgdir "$G" --config "$CONF" --init >/dev/null 2>&1
  pacman-key --gpgdir "$G" --config "$CONF" --populate-from "$KEYS" --populate archlinuxarm
fi
pacman --root "$R" --config "$CONF" --dbpath "$R/var/lib/pacman" --gpgdir "$G" \
  --cachedir "$CACHE" --hookdir "$(dirname "$CONF")/nohooks" --noconfirm --needed -Sy "$@" 2>&1 \
  | tee -a "$R/var/lib/nx2linux/host-install.log" | grep -v -E "^\s*$" | tail -40
INNER
