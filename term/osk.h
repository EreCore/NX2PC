/* SPDX-License-Identifier: GPL-2.0-or-later
 * On-screen keyboard for controller and touch: German layout with a shift
 * and a symbol layer, sticky Ctrl/Alt. Produces the same bytes as the USB
 * keyboard path (keys.c).
 */
#ifndef NX2_OSK_H
#define NX2_OSK_H
#include <stddef.h>
#include "font.h"
#include "render.h"

struct nx2_osk {
	int row, col;          /* selection */
	int shift, sym, ctrl, alt;   /* sticky: shift and Ctrl/Alt for one key */
	int caps;              /* shift held as caps lock (Shift pressed twice) */
	int x, y, w, h;        /* placement, set by nx2_osk_layout */
	int key_w, key_h;
};

void nx2_osk_init(struct nx2_osk *k);
/* places the keyboard at the bottom of a screen of sw x sh pixels */
void nx2_osk_layout(struct nx2_osk *k, int sw, int sh);
void nx2_osk_move(struct nx2_osk *k, int dx, int dy);
/* presses the selected key: bytes for the terminal into out (>= 16 bytes),
 * returns the count (0: a modifier or layer key changed state; -1: hide) */
int nx2_osk_press(struct nx2_osk *k, int app_cursor, char *out);
/* touch at (px, py): selects the key there and presses it; -2 if outside */
int nx2_osk_touch(struct nx2_osk *k, int px, int py, int app_cursor, char *out);
void nx2_osk_draw(const struct nx2_osk *k, const struct nx2_canvas *c, const struct nx2_font *f);
#endif
