#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Fallback session entrypoint for kwin_wayland -- /usr/lib/nx2linux/nx2-plasma-session.sh
# when NX2_PLASMA_PARALLEL=0 is requested. Starts real KDE Plasma 6 plasmashell
# immediately; kded6 stays on-demand via D-Bus unless NX2_PLASMA_KDED=1.
set -u

export WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-0}"
export QT_QPA_PLATFORM="wayland;xcb"
export QT_QPA_PLATFORMTHEME=KDE
export KDE_FULL_SESSION=true
export KDE_SESSION_VERSION=6
export XDG_CURRENT_DESKTOP=KDE
export XDG_SESSION_DESKTOP=KDE
export XDG_MENU_PREFIX=plasma-
if [[ ${NX2_GPU_ACTIVE:-0} != 1 ]]; then
	export QT_QUICK_BACKEND=software
	export GALLIUM_DRIVER=softpipe
fi
unset MESA_LOADER_DRIVER_OVERRIDE

if [[ ${NX2_PLASMA_KDED:-0} == 1 && -x /usr/bin/kded6 ]]; then
	( sleep 30; exec /usr/bin/kded6 ) >/dev/null 2>&1 &
fi

exec /usr/bin/plasmashell --no-respawn
