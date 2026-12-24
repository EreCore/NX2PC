#!/bin/bash
# Builds the NX2PC root disk from rootfs/: an ext4 file system (made with
# mke2fs -d inside a user namespace, so every file belongs to root as pacman
# installed it), split into 1 GiB segment files root.000, root.001, ...
# Usage: make-disk.sh <output dir> [size in GiB, default 8]
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=${1:?output directory}
SIZE=${2:-8}
mkdir -p "$OUT"
# NX2PC's own files on top of the packages (rootfs-build/overlay)
cp -a "$ROOT/rootfs-build/overlay/." "$ROOT/rootfs/"
TMP=$OUT/.root.img.part
rm -f "$TMP"
truncate -s "${SIZE}G" "$TMP"
# 4 KiB blocks, journal, no lazy init (the card is written once, completely)
unshare -r mke2fs -q -t ext4 -b 4096 -L nx2root -E lazy_itable_init=0,lazy_journal_init=0 \
  -d "$ROOT/rootfs" "$TMP"
e2fsck -fn "$TMP" >/dev/null 2>&1 && echo "e2fsck: clean" || { echo "e2fsck reported errors"; exit 1; }
rm -f "$OUT"/root.[0-9][0-9][0-9]
split -b 1G -d -a 3 "$TMP" "$OUT/root."
rm -f "$TMP"
ls -la "$OUT"
