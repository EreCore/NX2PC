/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2_MENU_H
#define NX2_MENU_H
#include "render.h"

enum { M_BACK, M_NET, M_WIFI, M_BRIDGE_ON, M_BRIDGE_REVOKE, M_LAYOUT, M_HELP, M_EXIT, M_GFX, M_DISK };
struct nx2_menu_item { const char *label; int act; const char *cmd; };
extern const struct nx2_menu_item nx2_menu[];
extern const int nx2_menu_count;
extern const char nx2_host_warning[];
void nx2_menu_draw(const struct nx2_canvas *c, int selected, int layout, const char *msg, const char *bridge,
		   const char *disk);   /* disk: the line of M_DISK */
#endif
