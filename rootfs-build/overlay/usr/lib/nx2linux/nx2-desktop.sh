#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Starts what a graphical KDE session needs on NX2PC - the system bus and
# the login session (nx2-login1) - and then runs the given command in it,
# e.g. "startplasma-wayland" (nx2-plasma.sh) or "kwin_wayland --drm konsole".
#
# Every fork costs a copy of the shell's writable memory on NX2PC, so this
# script avoids external programs: bash's loadable builtins for mkdir/rm,
# readiness of the two services through a pipe (no dbus-send polling, no
# sleep loops), process liveness through kill -0 and /proc.
set -u
enable -f /usr/lib/bash/mkdir mkdir 2>/dev/null
enable -f /usr/lib/bash/rm rm 2>/dev/null
# /tmp is mounted fresh for each boot. KWin's Xwayland wrapper expects the
# socket directory normally made by the distro's tmpfiles rules.
mkdir -p /run/dbus /run/nx2linux /run/user/0 && mkdir -p -m 1777 /tmp/.X11-unix || exit 1

# the service started from the pid file $1 still runs as program $2
running() {
	local pid comm
	read -r pid 2>/dev/null <"$1" || return 1
	[[ $pid =~ ^[0-9]+$ ]] && kill -0 "$pid" 2>/dev/null || return 1
	read -r comm 2>/dev/null <"/proc/$pid/comm" && [[ $comm == "$2" ]]
}

# start_ready PIDFILE NAME COMMAND...: COMMAND runs in the background with
# descriptor 3 on a pipe and writes one line there once it serves requests.
# Not as a --fork daemon: a fork that goes on without exec is the one pattern
# NX2PC's runtime handles badly.
start_ready() {
	local pidfile=$1 name=$2 fd line pid
	shift 2
	exec {fd}< <(exec "$@" 3>&1 1>&2)
	pid=$!
	if ! read -r -t 30 -u "$fd" line || [[ -z $line ]]; then
		exec {fd}<&-
		echo "nx2-desktop: $name did not start" >&2
		kill "$pid" 2>/dev/null
		return 1
	fi
	exec {fd}<&-
	printf '%s\n' "$pid" >"$pidfile"
}

# A session that was ended (Plus > end) leaves the socket of its system bus
# behind: start a new bus unless the old one still runs.
if ! running /run/nx2linux/system-bus.pid dbus-daemon; then
	rm -f /run/dbus/system_bus_socket
	start_ready /run/nx2linux/system-bus.pid "system bus" \
		dbus-daemon --system --nofork --nopidfile --print-address=3 || exit 1
fi
if ! running /run/nx2linux/login1.pid nx2-login1; then
	start_ready /run/nx2linux/login1.pid login1 /usr/lib/nx2linux/nx2-login1 --ready-fd=3 || exit 1
fi
if read -r name 2>/dev/null </etc/hostname && [[ -n $name ]]; then
	printf '%s' "$name" >/proc/sys/kernel/hostname 2>/dev/null
fi
export XDG_RUNTIME_DIR=/run/user/0 XDG_SESSION_ID=1 XDG_SEAT=seat0 XDG_VTNR=1 XDG_SESSION_TYPE=wayland \
	XDG_SESSION_CLASS=user XDG_CURRENT_DESKTOP=KDE XDG_SESSION_DESKTOP=KDE KDE_FULL_SESSION=true
# Plasma's application menu: Plasma installs /etc/xdg/menus/plasma-applications.menu
# only (no applications.menu), which KDE's service database (kbuildsycoca6,
# in every KDE program) finds with this prefix. Without it the launcher had
# no categories: Konsole and most programs were missing (hardware 0.6.1).
# Plasma's own start program sets it; NX2PC's fast start does not run that.
export XDG_MENU_PREFIX=plasma-
# Mesa without GPU and without JIT (the host allows no executable anonymous
# memory): softpipe for KWin's compositing. Qt Quick programs (Plasma's shell,
# System Settings) draw with Qt's software renderer, which is much faster
# than OpenGL on softpipe.
export GALLIUM_DRIVER=softpipe KWIN_DRM_DEVICES=/dev/dri/card0 QT_QUICK_BACKEND=software
if [[ -r /usr/lib/nx2linux/nx2-gpu-env.sh ]]; then
	# Activates native Switch 2 T239 OunceVK-GL GPU for KWin & Qt/QML when available;
	# otherwise preserves the safe LLVMpipe/Softpipe + QT_QUICK_BACKEND=software path.
	. /usr/lib/nx2linux/nx2-gpu-env.sh
fi
# Always put NX2PC's session wrappers (kwin_wayland, startplasma-wayland,
# librewolf, net, nx2-audio, nx2-wifi, nx2-bt) ahead of /usr/bin.
export PATH=/usr/lib/nx2linux/bin:$PATH
# two malloc arenas per process: every further arena reserves 128 MiB of the
# image window (see gfx/display.c in NX2PC's sources)
export MALLOC_ARENA_MAX=2
# thread stacks of 2 MiB instead of 8 (NX2PC backs all writable memory at once)
ulimit -s 2048 2>/dev/null
# NX2PC's session defaults first (/etc/xdg/nx2linux: autostart entries not
# needed on the console), then the system's; no desktop portal (Qt programs
# would start four portal services for nothing); in-process KIO threads avoid
# spawning ~120 MiB kioworker processes for every folder view / Dolphin tab.
export XDG_CONFIG_DIRS=/etc/xdg/nx2linux:/etc/xdg QT_NO_XDG_DESKTOP_PORTAL=1 KIO_ENABLE_WORKER_THREADS=1
# GTK programs: no connection attempt to the accessibility bus (it is not
# started on the console, see /etc/dbus-1/session.d/nx2linux.conf)
export NO_AT_BRIDGE=1
# Start Switch 2 audio bridge (ALSA + PipeWire/PulseAudio) asynchronously (non-blocking)
if [[ -x /usr/lib/nx2linux/nx2-audio-start.sh ]]; then
	(/usr/lib/nx2linux/nx2-audio-start.sh &)   # this shell becomes KWin, which waits for no child
fi
[[ -x /usr/lib/nx2linux/bin/nx2-prof ]] && /usr/lib/nx2linux/bin/nx2-prof mark desktop_exec "${1:-session}" 2>/dev/null || true
unset QT_QPA_PLATFORM QT_QPA_FB_FORCE_FULLSCREEN
exec "$@"
