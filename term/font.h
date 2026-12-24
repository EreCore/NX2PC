/* SPDX-License-Identifier: GPL-2.0-or-later
 * Bitmap font for the terminal (PSF2 converted by tools/psf2c.py). */
#ifndef NX2_FONT_H
#define NX2_FONT_H
#include <stdint.h>

struct nx2_font_map { uint32_t cp; uint16_t glyph; };
struct nx2_font {
	int w, h, row_bytes, nglyphs;
	const unsigned char *bits;           /* nglyphs * h * row_bytes, MSB first */
	const struct nx2_font_map *map;      /* sorted by cp */
	int nmap;
};
extern const struct nx2_font nx2_font_12x22;
/* glyph index for a code point; the replacement glyph if the font has none */
int nx2_font_glyph(const struct nx2_font *f, uint32_t cp);
#endif
