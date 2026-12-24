#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# KDE Plasma (Wayland) on NX2PC's display, started from the console's
# Plus menu ("Start KDE Plasma"): the session services of nx2-desktop.sh,
# then Plasma's own start program. Its output goes to /tmp/nx2-plasma.log.
exec /usr/lib/nx2linux/nx2-desktop.sh startplasma-wayland >>/tmp/nx2-plasma.log 2>&1
