# SPDX-License-Identifier: GPL-2.0-or-later
# Sourced (no process of its own) by the shell that starts every graphical
# program (gfx/display.c), before that shell starts the session bus:
#  1. the caches of nx2-caches.sh, only when its stamp is not current (the
#     check uses builtins; the script runs as a process only when needed)
#  2. /run/nx2linux/dbus-session.conf (included by
#     /etc/dbus-1/session.d/nx2linux.conf): services that are switched off in
#     the user's settings are refused by the session bus instead of being
#     started for nothing:
#     - org.kde.KSplash while the splash screen is off (ksplashrc
#       Engine=none, NX2PC's default): Plasma's start programs, KWin and
#       plasmashell report their start stages to it, and D-Bus started
#       plasma_waitforname for each report, a Qt program that waited until
#       its timeout (twice per Plasma start in sandbox 0.5.1)
#     - org.a11y.Bus while the screen reader is off (kaccessrc): Xwayland's
#       start script 00-at-spi asked for it, which started at-spi-bus-launcher
#       and a third dbus-daemon (two processes, ~60 MiB) in every session
# Only bash builtins here (results in REPLY, no command substitution): every
# fork copies the shell's memory on NX2PC.

# Give each fresh installation its own D-Bus machine ID.
[[ -s /etc/machine-id ]] || dbus-uuidgen --ensure=/etc/machine-id

# The second on-screen keyboard (0.6.3 to 0.5.5+88fe9583) is gone: the overlay
# only adds files, so take what those builds left on the disk away, once.
if [[ -e /usr/lib/nx2linux/bin/nx2-osk ]]; then
	rm -f /usr/lib/nx2linux/bin/nx2-osk /usr/bin/nx2-osk /usr/local/bin/nx2-osk \
		/usr/share/applications/org.nx2linux.osk{,-im}.desktop
	[[ -r /usr/lib/gtk-3.0/3.0.0/immodules.cache ]] && read -r -d '' REPLY </usr/lib/gtk-3.0/3.0.0/immodules.cache
	[[ $REPLY == *NX2Linux:* ]] && rm -f /usr/lib/gtk-3.0/3.0.0/immodules.cache
	REPLY=
fi

# nx2_ini FILE GROUP KEY: REPLY = value of KEY in [GROUP] of a KConfig file
nx2_ini() {
	local line group=
	REPLY=
	[[ -r $1 ]] || return 1
	while IFS= read -r line || [[ -n $line ]]; do
		case $line in
		\[*) group=$line ;;
		"$3"=* | "$3[\$i]"=*) [[ $group == "[$2]" ]] && REPLY=${line#*=} ;;
		esac
	done <"$1"
	[[ -n $REPLY ]]
}

# nx2_setting FILE GROUP KEY DEFAULT: REPLY = the effective value (the user's
# file wins over Plasma's look-and-feel defaults and the system's file)
nx2_setting() {
	local v=$4 f
	for f in "/etc/xdg/$1" "${HOME:-/root}/.config/kdedefaults/$1" "${HOME:-/root}/.config/$1"; do
		nx2_ini "$f" "$2" "$3" && v=$REPLY
	done
	REPLY=$v
}

nx2_session_conf() {
	local deny= conf=/run/nx2linux/dbus-session.conf home=${HOME:-/root}
	# No splash screen while rendering is software-only: ksplashqml is a QML
	# scene with an animation that KWin composites in software during the
	# whole Plasma start. /etc/xdg/ksplashrc says so, but Plasma's
	# look-and-feel defaults (~/.config/kdedefaults/ksplashrc, written at the
	# first Plasma start) take precedence over /etc/xdg, so 0.5.x showed the
	# splash after all. As long as the user has not chosen anything, the
	# user's own file gets what System Settings > Splash Screen > "None" writes.
	if [[ ! -e $home/.config/ksplashrc ]] && { [[ -d $home/.config ]] || mkdir -p -m 700 "$home/.config"; }; then
		printf '[KSplash]\nEngine=none\nTheme=None\n' >"$home/.config/ksplashrc"
	fi
	nx2_setting ksplashrc KSplash Engine KSplashQML
	[[ $REPLY == KSplashQML ]] || deny+='    <deny send_destination="org.kde.KSplash"/>'$'\n'
	nx2_setting kaccessrc ScreenReader Enabled false
	# The deny rule does not cover StartServiceByName, which GDBusProxy users
	# send to the bus itself: Firefox's accessibility check still started
	# at-spi-bus-launcher and its dbus-daemon (7 threads of the 128). A
	# transient service file ($XDG_RUNTIME_DIR/dbus-1/services is searched
	# first) makes that start a /bin/false instead - while the screen
	# reader is off; switched on, the system's service file counts again.
	local a11y=${XDG_RUNTIME_DIR:-/run/user/0}/dbus-1/services/org.a11y.Bus.service
	if [[ $REPLY != true ]]; then
		deny+='    <deny send_destination="org.a11y.Bus"/>'$'\n'
		# GTK programs: no attempt to reach the accessibility bus
		export NO_AT_BRIDGE=1
		if [[ ! -e $a11y ]] && { [[ -d ${a11y%/*} ]] || mkdir -p "${a11y%/*}"; }; then
			printf '[D-BUS Service]\nName=org.a11y.Bus\nExec=/bin/false\n' >"$a11y"
		fi
	elif [[ -e $a11y ]]; then
		rm -f "$a11y"
	fi
	[[ -d /run/nx2linux ]] || mkdir -p /run/nx2linux || return
	printf '%s\n%s\n%s\n<busconfig>\n  <policy context="mandatory">\n%s  </policy>\n</busconfig>\n' \
		'<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"' \
		' "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">' \
		'<!-- written by /usr/lib/nx2linux/nx2-session-pre.sh before each graphical start -->' \
		"$deny" >"$conf"

	# One-time pre-trim of unavailable system tray applets (UPower/UDisks2/
	# PulseAudio/PipeWire/webcam/IME/dwellclicker) from existing appletsrc
	# BEFORE plasmashell starts so boot #1 skips loading ~30 unused .so libs
	# (~2.5 s and ~80 MiB saved). Re-enabling in Configure System Tray persists.
	local stamp=$home/.config/nx2linux/systray-trimmed-061
	local rc=$home/.config/plasma-org.kde.plasma.desktop-appletsrc
	if [[ ! -e $stamp && -r $rc && -w $rc ]]; then
		local -a drop_sec=()
		local cur= line item out= skip=0 d new_extra sep
		while IFS= read -r line || [[ -n $line ]]; do
			case $line in
			\[*) cur=$line ;;
			plugin=org.kde.plasma.battery|plugin=org.kde.plasma.brightness|plugin=org.kde.plasma.cameraindicator|plugin=org.kde.plasma.devicenotifier|plugin=org.kde.plasma.mediacontroller|plugin=org.kde.plasma.volume|plugin=org.kde.plasma.manage-inputmethod|plugin=org.kde.plasma.dwellclicker)
				[[ $cur == *"[Applets]["*"[Applets]["* ]] && drop_sec+=("$cur")
				;;
			esac
		done <"$rc"
		while IFS= read -r line || [[ -n $line ]]; do
			if [[ $line == \[* ]]; then
				skip=0
				for d in "${drop_sec[@]}"; do
					if [[ $line == "$d" || $line == "$d"[* ]]; then
						skip=1
						break
					fi
				done
			fi
			(( skip )) && continue
			if [[ $line == extraItems=* ]]; then
				new_extra=
				sep=
				IFS=',' read -ra _items <<< "${line#extraItems=}"
				for item in "${_items[@]}"; do
					case $item in
					org.kde.plasma.battery|org.kde.plasma.brightness|org.kde.plasma.cameraindicator|org.kde.plasma.devicenotifier|org.kde.plasma.mediacontroller|org.kde.plasma.volume|org.kde.plasma.manage-inputmethod|org.kde.plasma.dwellclicker) ;;
					?*) new_extra+="${sep}${item}"; sep=, ;;
					esac
				done
				line="extraItems=$new_extra"
			fi
			out+="$line"$'\n'
		done <"$rc"
		printf '%s' "$out" >"$rc"
		mkdir -p "$home/.config/nx2linux" 2>/dev/null || true
		printf '1\n' >"$stamp" 2>/dev/null || true
	fi
}

# the caches script, sourced, only answers whether its stamp is current
. /usr/lib/nx2linux/nx2-caches.sh || /usr/lib/nx2linux/nx2-caches.sh
nx2_session_conf
unset -f nx2_ini nx2_setting nx2_session_conf
