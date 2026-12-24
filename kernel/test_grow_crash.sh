#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The program ends before the n-th write after the disk got a new segment, for
# every n asked for. Then the next start must mount the disk, find the files
# that were synced before, and let it grow on; e2fsck must have nothing to
# repair. The disk is built like a real one, 32 times smaller: eight segments
# of eight block groups, whose 64 descriptions fill one block, so that the
# first step of growth needs another.
#   test_grow_crash.sh <dir> <first> <last> <step> <keep> <test_grow with its emulator ...>
# <keep> percent of what was written since the last flush is on the card: 100
# is a crash of the program, 0 and 50 are power failures.
set -u
dir=${1:?}; first=$2; last=$3; step=$4; keep=$5; shift 5
command -v mke2fs >/dev/null || { echo "mke2fs is missing"; exit 77; }
export LC_ALL=C
good=0; bad=0; late=0; twice=0
mkdir -p "$dir/old"; head -c 150M /dev/urandom > "$dir/old/file"
truncate -s 256M "$dir/new"
mke2fs -q -t ext4 -b 4096 -g 1024 -J size=8 -d "$dir/old" "$dir/new" || exit 1
rm -r "$dir/old"
n=$first
while [ "$n" -le "$last" ]; do
	d=$dir/$keep-$n; disk=$d/switch/NX2PC/disk
	mkdir -p "$disk"; echo 1 > "$d/switch/NX2PC/disk-limit.txt"
	split -b 32M -d -a 3 "$dir/new" "$disk/root."
	NX2_GROW_SYNC=2 NX2SIM_CRASH_WRITE=$n NX2SIM_CRASH_KEEP=$keep NX2SIM_SD=$d "$@" fill 60 1024 > "$d/out1" 2>&1; ended=$?
	if [ $ended = 0 ]; then late=$((late + 1)); rm -rf "${d:?}"; n=$((n + step)); continue; fi
	cat "$disk"/root.??? > "$d/img"; e2fsck -fy "$d/img" > "$d/fsck1" 2>&1; repaired=$?
	# ext4 does not journal these two counters: wrong after every crash
	found=$(grep -E 'wrong|FIXED|CLEARED|SALVAGED|RELOCATED|error|invalid|orrupt|differences|bad' "$d/fsck1" | grep -vcE '^Free (blocks|inodes) count wrong \(')
	NX2_GROW_SYNCED=2 NX2SIM_SD=$d "$@" fill 120 1024 > "$d/out2" 2>&1; next=$?
	cat "$disk"/root.??? > "$d/img"; e2fsck -fn "$d/img" > "$d/fsck2" 2>&1; clean=$?
	grep -q 'blk 11038' "$d/out2" && twice=$((twice + 1))
	if [ $ended = 9 ] && [ $repaired -le 1 ] && [ "$found" = 0 ] && [ $next = 0 ] && [ $clean = 0 ] && grep -q 'blk 11051' "$d/out2"; then
		good=$((good + 1)); rm -rf "${d:?}"
	else
		bad=$((bad + 1)); echo "write $n, keep $keep: ended $ended, e2fsck $repaired with $found repairs, next start $next, e2fsck $clean; kept: $d"
	fi
	n=$((n + step))
done
echo "keep $keep, writes $first to $last: $good good, $bad bad, $late not reached; $twice mounted twice"
rm -f "$dir/new"; rmdir "$dir" 2>/dev/null
[ $bad = 0 ] && [ $good -gt 0 ]
