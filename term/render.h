/* SPDX-License-Identifier: GPL-2.0-or-later
 * Draws the terminal, text and boxes into a 32-bit framebuffer
 * (memory order R, G, B, A: libnx PIXEL_FORMAT_RGBA_8888). */
#ifndef NX2_RENDER_H
#define NX2_RENDER_H
#include <stdint.h>
#include "font.h"
#include "vt.h"

struct nx2_canvas {
	uint32_t *px;
	int stride, w, h;   /* stride in pixels */
};

#define NX2_BG 0x101214u
#define NX2_FG 0xc5c8c6u

static inline uint32_t nx2_px(uint32_t rgb)   /* 0xRRGGBB -> pixel */
{
	return 0xff000000u | (rgb & 0xff) << 16 | (rgb & 0xff00) | (rgb >> 16 & 0xff);
}
void nx2_fill_rect(const struct nx2_canvas *c, int x, int y, int w, int h, uint32_t rgb);
/* blends rgb over the rectangle, alpha 0..255 */
void nx2_shade_rect(const struct nx2_canvas *c, int x, int y, int w, int h, uint32_t rgb, int alpha);
/* one glyph; bg < 0: transparent */
void nx2_draw_glyph(const struct nx2_canvas *c, const struct nx2_font *f, int x, int y, uint32_t cp,
		    uint32_t fg, long bg, int bold);
/* UTF-8 text in one line, returns the width in pixels */
int nx2_draw_text(const struct nx2_canvas *c, const struct nx2_font *f, int x, int y, const char *utf8,
		  uint32_t fg, long bg);
int nx2_text_cells(const char *utf8);
/* the whole terminal at (x0, y0); cursor drawn when show_cursor */
void nx2_render_vt(const struct nx2_canvas *c, const struct nx2_font *f, const struct nx2vt *vt, int x0, int y0,
		   int show_cursor);
#endif
