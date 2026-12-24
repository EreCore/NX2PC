#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Reads what LibreWolf starts with (about 300 MB) from the SD card while the
# desktop is idle. A first start needed 16.9 s until its window was there, a
# second one 6.2 s (Switch 2, session 55): the difference is the card, at
# 69 MB/s. The files stay in NX2PC's disk cache (640 MiB, kernel/blk.c).
# Reading never stops the desktop (kernel/vblk.c has a thread of its own);
# the pauses leave the card to a program that is started meanwhile.
ff=/usr/lib/librewolf
sleep "${1:-20}"
for f in "$ff"/libxul.so "$ff"/omni.ja "$ff"/browser/omni.ja "$ff"/libgkcodecs.so "$ff"/libmozsqlite3.so \
	/usr/lib/libgtk-3.so.0 /usr/lib/libgdk-3.so.0 /usr/lib/libglycin-2.so.0 /usr/lib/libnss3.so \
	/usr/lib/libasound.so.2; do
	[[ -r $f ]] || continue
	# a running LibreWolf has read them already, and its pages matter more
	pgrep -x librewolf >/dev/null && exit 0
	cat "$f" >/dev/null
	sleep 0.3
done
