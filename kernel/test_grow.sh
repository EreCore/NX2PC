#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# A small disk (segments of 64 MiB, or NX2_GROW_SEGMENT) grows until something
# stops it; the file system must be clean afterwards.
#   test_grow.sh <dir> <segments> <MiB to write> <MiB largest disk> <test_grow with its emulator ...>
# NX2_GROW_BEFORE=<command> runs in <dir> before the start.
set -eu
dir=$1; segments=$2; write=$3; largest=$4; shift 4
command -v mke2fs >/dev/null || { echo "mke2fs is missing"; exit 77; }
disk=$dir/switch/NX2PC/disk
rm -rf "$dir"; mkdir -p "$disk"
size=${NX2_GROW_SEGMENT:-64}
truncate -s $((segments * size))M "$dir/img"
mke2fs -q -t ext4 -b 4096 "$dir/img"
split -b "${size}M" -d -a 3 "$dir/img" "$disk/root."
if [ -n "${NX2_GROW_BEFORE:-}" ]; then (cd "$dir" && sh -ec "$NX2_GROW_BEFORE"); fi
if [ -n "${NX2_GROW_RESTORE:-}" ]; then
	# an old copy of the disk comes back, the segments it did not have stay:
	# they hold data of the same file system that looks valid
	cp -r "$disk" "$dir/copy"
	NX2SIM_SD=$dir "$@" fill "$write" "$largest" | grep files
	cp "$dir"/copy/root.??? "$disk/"
fi
if [ -n "${NX2_GROW_CRASH:-}" ]; then   # ends in the middle of growing, then starts again
	rc=0; env $NX2_GROW_CRASH NX2SIM_SD="$dir" "$@" fill "$write" "$largest" > "$dir/out" 2>&1 || rc=$?
	[ $rc = 9 ] || { cat "$dir/out"; echo "did not end at the right moment ($rc)"; exit 1; }
	grep 'new size' "$dir/out" | tail -1
fi
if [ -n "${NX2_GROW_WAIT:-}" ]; then   # a game takes the card's space, and gives it back when Linux is full
	head -c "${NX2_GROW_WAIT}M" /dev/zero > "$dir/game"
	(for i in $(seq 200); do grep -q waiting "$dir/out" && break; sleep 0.2; done; sleep 1; rm "$dir/game") 2>/dev/null &
	NX2SIM_SD=$dir "$@" fill "$write" "$largest" > "$dir/out" 2>&1 || { cat "$dir/out"; exit 1; }
	grep -E '^full|files|blk 1105' "$dir/out"; grep -q '^full' "$dir/out"
else
	NX2SIM_SD=$dir "$@" fill "$write" "$largest"
fi
cat "$disk"/root.??? > "$dir/img"
rc=0; e2fsck -fn "$dir/img" || rc=$?
ls "$disk" | tail -1
rm -rf "$dir"
exit $rc
