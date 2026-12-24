#!/bin/bash
# NX2PC first start: what pacman's install scriptlets and hooks did not do
# while the image was built on a PC (they are aarch64 programs). Runs once,
# inside NX2PC; every step is logged, failures do not stop the others.
set -u
LOG=/var/log/nx2linux-firstboot.log
mkdir -p /var/log /var/lib/nx2linux
# (no process substitution: a fork child that keeps running without exec
# holds its parent in NX2PC, see docs/AUFGABEN.md P2-16)
exec >>"$LOG" 2>&1
step() { echo "[firstboot] $*"; }
run() { "$@"; step "  rc=$?: $*"; return 0; }

step "Start $(date -u +%FT%TZ)"
run systemd-sysusers
run systemd-tmpfiles --create -E --exclude-prefix=/dev --exclude-prefix=/proc --exclude-prefix=/sys
run ldconfig
run update-ca-trust
step "Package install scripts"
for d in /var/lib/pacman/local/*/; do
  [ -f "$d/install" ] || continue
  name=${d%/}; name=${name##*/}; ver=${name#*-}
  ( . "$d/install"; if declare -F post_install >/dev/null; then post_install "$ver"; fi ) >/dev/null 2>&1
  step "  $name $ver: rc=$?"
done
step "Caches"
command -v glib-compile-schemas >/dev/null && run glib-compile-schemas /usr/share/glib-2.0/schemas
command -v gio-querymodules >/dev/null && run gio-querymodules /usr/lib/gio/modules
command -v gdk-pixbuf-query-loaders >/dev/null && run gdk-pixbuf-query-loaders --update-cache
command -v update-mime-database >/dev/null && run update-mime-database /usr/share/mime
command -v update-desktop-database >/dev/null && run update-desktop-database -q
for t in /usr/share/icons/*/; do [ -f "$t/index.theme" ] && command -v gtk-update-icon-cache >/dev/null && run gtk-update-icon-cache -q -t -f "$t"; done
command -v fc-cache >/dev/null && run fc-cache -s
touch /var/lib/nx2linux/firstboot.done
step "End $(date -u +%FT%TZ)"
