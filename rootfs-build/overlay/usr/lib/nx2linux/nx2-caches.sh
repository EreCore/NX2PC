#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Caches that pacman's hooks build after an installation but which could not
# be built while NX2PC's disk was made on a PC (the tools are aarch64
# programs): GSettings schemas (xdg-desktop-portal aborts without them), the
# MIME database (without it every Qt/KDE program parses the 2 MB XML source at
# start), icon theme caches, the desktop file database, fontconfig's cache
# and (VERSION 2) KDE's service database with Plasma's application menu.
# Runs once before the first graphical program (gfx/display.c through
# nx2-session-pre.sh); a new VERSION runs it again.
# Output: /var/log/nx2linux-caches.log
#
# Sourced, the script only answers whether the caches are current (status 0)
# with builtins, without starting a process: nx2-session-pre.sh does that
# before every graphical start and runs the script only when needed.
VERSION=3
STAMP=/var/lib/nx2linux/caches.done
if [[ ${BASH_SOURCE[0]} != "$0" ]]; then
	read -r REPLY 2>/dev/null <"$STAMP" && [[ $REPLY == "$VERSION" ]]
	REPLY=$?
	unset VERSION STAMP
	return "$REPLY"
fi
read -r done 2>/dev/null <"$STAMP" || done=0
[[ $done == "$VERSION" ]] && exit 0
mkdir -p /var/lib/nx2linux /var/log
exec >>/var/log/nx2linux-caches.log 2>&1
echo "== $(date -u +%FT%TZ) Caches, version $VERSION"
errors=0
run() {
	local s=$EPOCHREALTIME
	"$@"
	local rc=$?
	if (( rc )); then
		errors=$((errors + 1))
	fi
	awk -v a="$s" -v b="$EPOCHREALTIME" -v rc=$rc -v c="$*" 'BEGIN { printf "rc=%d %.1f s: %s\n", rc, b - a, c }'
}
# the caches of VERSION 1, unless a disk has them already
if [[ $done != 1 && $done != 2 ]]; then
	run glib-compile-schemas /usr/share/glib-2.0/schemas
	run update-mime-database /usr/share/mime
	for t in hicolor breeze breeze-dark; do
		[ -f "/usr/share/icons/$t/index.theme" ] && run gtk-update-icon-cache -q -t -f "/usr/share/icons/$t"
	done
	run fc-cache -s
fi
# VERSION 2/3: desktop database + KDE service database (ksycoca) with
# /etc/xdg/menus/plasma-applications.menu.
run update-desktop-database -q /usr/share/applications
rm -f "${HOME:-/root}"/.cache/ksycoca6_*
run env XDG_MENU_PREFIX=plasma- kbuildsycoca6 --noincremental
if (( errors )); then
	echo "== $errors cache errors, will retry on next launch"
	exit 1
fi
printf '%s\n' "$VERSION" > "$STAMP.new" && mv -f "$STAMP.new" "$STAMP" || exit 1
echo "== $(date -u +%FT%TZ) done"
