/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdio.h>
#include <string.h>
#include "keys.h"
#include "menu.h"

const char nx2_host_warning[] =
	"Limited host resources. For full KDE Plasma, launch via a native Switch 2 title "
	"with a large memory/GPU budget (e.g. Mario Kart World, Zelda: Ocarina of Time, "
	"or another large Switch 2 game).";

const struct nx2_menu_item nx2_menu[] = {
	{ "Back to terminal", M_BACK, NULL },
	/* the whole desktop: KWin on the KMS device nx2drm + Plasma's session
	 * (rootfs-build/overlay/usr/lib/nx2linux/nx2-plasma.sh, gfxmode.c) */
	{ "Start KDE Plasma", M_GFX, "/usr/lib/nx2linux/nx2-plasma.sh" },
	/* graphical programs (Qt linuxfb on /dev/fb0, gfxmode.c) */
	{ "Konsole (terminal)", M_GFX, "konsole --nofork -qwindowgeometry 1280x720+0+0" },
	{ "Kate (text editor)", M_GFX, "kate --new -qwindowgeometry 1280x720+0+0" },
	{ "Dolphin (file manager)", M_GFX, "dolphin --new-window -qwindowgeometry 1280x720+0+0 /root" },
	{ "System Settings", M_GFX, "systemsettings -qwindowgeometry 1280x720+0+0" },
	{ "Enable network / check status", M_NET, NULL },
	{ "Choose a Wi-Fi network", M_WIFI, NULL },
	{ "Linux storage", M_DISK, NULL },   /* kernel/grow.c */
	{ "Switch keyboard layout", M_LAYOUT, NULL },
	{ "Toggle controls guide", M_HELP, NULL },
	{ "Exit NX2PC", M_EXIT, NULL },
};
const int nx2_menu_count = sizeof(nx2_menu) / sizeof(nx2_menu[0]);

/* Fixed-width font. Split long words too, but never split a UTF-8 character. */
static const char *wrap(const char *msg, char *line, int cols)
{
	const char *end = msg, *space = NULL;
	while (*end && cols-- > 0) {
		if (*end == ' ')
			space = end;
		end++;
		while (((unsigned char)*end & 0xc0) == 0x80)
			end++;
	}
	if (*end && *end != ' ' && space && space != msg)
		end = space;
	memcpy(line, msg, end - msg);
	line[end - msg] = 0;
	while (*end == ' ')
		end++;
	return end;
}

void nx2_menu_draw(const struct nx2_canvas *c, int selected, int layout, const char *msg, const char *bridge,
		   const char *disk)
{
	int w = 944, h = 60 + nx2_menu_count * 36 + 148, x = (c->w - w) / 2, y = (c->h - h) / 2;
	nx2_shade_rect(c, 0, 0, c->w, c->h, 0x000000, 140);
	nx2_fill_rect(c, x, y, w, h, 0x1b1f26);
	nx2_fill_rect(c, x, y, w, 2, 0x3d7ad6);
	nx2_draw_text(c, &nx2_font_12x22, x + 24, y + 18, "NX2PC " NX2_VERSION " · Menu", 0xffffff, -1);
	for (int i = 0; i < nx2_menu_count; i++) {
		int iy = y + 60 + i * 36;
		if (i == selected)
			nx2_fill_rect(c, x + 12, iy - 6, w - 24, 34, 0x3d7ad6);
		char line[120];
		if (nx2_menu[i].act == M_LAYOUT)
			snprintf(line, sizeof(line), "%s (current: %s)", nx2_menu[i].label, layout == NX2_LAYOUT_DE ? "German" : "US");
		else if (nx2_menu[i].act == M_DISK && disk && *disk)
			snprintf(line, sizeof(line), "%s", disk);
		else
			snprintf(line, sizeof(line), "%s", nx2_menu[i].label);
		nx2_draw_text(c, &nx2_font_12x22, x + 28, iy, line, 0xe8eaed, -1);
	}
	int iy = y + 60 + nx2_menu_count * 36 + 12;
	/* Allow four UTF-8 bytes per cell plus a terminator. */
	enum { cols = (944 - 56) / 12 };
	char text[4 * cols + 1];
	(void)bridge;
	for (int row = 0; *msg && row < 3; row++) {
		msg = wrap(msg, text, cols);
		nx2_draw_text(c, &nx2_font_12x22, x + 28, iy + row * 24, text, 0xffdd55, -1);
	}
	nx2_draw_text(c, &nx2_font_12x22, x + 28, y + h - 36, "A: Select    B: Back", 0x9aa3ad, -1);
}
