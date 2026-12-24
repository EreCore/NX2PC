#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# NX2PC 0.6.2: Konsole among the favorites of Plasma's launcher (Kickoff),
# once per user; started in the background by bin/startplasma-wayland.
#
# Plasma keeps Kickoff's favorites in kactivitymanagerd as links of the agent
# org.kde.plasma.favorites.applications. The applet's default list is only
# used for a user who has no favorites yet, so users of earlier versions
# never got Konsole there. LinkResourceToActivity adds the link for new and
# existing users alike (for all activities: ":global"); Kickoff watches the
# links and shows Konsole at once. A link that exists already stays as it is.
#
# gdbus waits until plasmashell has started kactivitymanagerd (no polling, no
# earlier start of the service than Plasma's own). The stamp is written only
# after a successful call: a failed attempt is repeated at the next start,
# and Konsole removed from the favorites by the user stays removed.
set -u
stamp_konsole=${HOME:-/root}/.config/nx2linux/kickoff-konsole-062
stamp_extra=${HOME:-/root}/.config/nx2linux/kickoff-extra
need_konsole=0
need_extra=0
[[ ! -e $stamp_konsole ]] && need_konsole=1
if [[ ! -e $stamp_extra && -r /usr/lib/nx2linux/favorite.desktop-id ]]; then
	read -r extra </usr/lib/nx2linux/favorite.desktop-id
	[[ -r /usr/share/applications/$extra ]] && need_extra=1
fi
(( need_konsole || need_extra )) || exit 0
gdbus wait --session --timeout 600 org.kde.ActivityManager || exit 1
mkdir -p "${stamp_konsole%/*}"
if (( need_konsole )); then
	dbus-send --session --print-reply --dest=org.kde.ActivityManager /ActivityManager/Resources/Linking \
		org.kde.ActivityManager.ResourcesLinking.LinkResourceToActivity \
		string:org.kde.plasma.favorites.applications string:applications:org.kde.konsole.desktop \
		string::global && printf '1\n' >"$stamp_konsole"
fi
if (( need_extra )); then
	dbus-send --session --print-reply --dest=org.kde.ActivityManager /ActivityManager/Resources/Linking \
		org.kde.ActivityManager.ResourcesLinking.LinkResourceToActivity \
		string:org.kde.plasma.favorites.applications "string:applications:$extra" \
		string::global && printf '1\n' >"$stamp_extra"
fi
