/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "font.h"

int nx2_font_glyph(const struct nx2_font *f, uint32_t cp)
{
	int lo = 0, hi = f->nmap - 1;
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		if (f->map[mid].cp == cp)
			return f->map[mid].glyph;
		if (f->map[mid].cp < cp)
			lo = mid + 1;
		else
			hi = mid - 1;
	}
	if (cp != 0xfffd)
		return nx2_font_glyph(f, 0xfffd);
	return nx2_font_glyph(f, '?');
}
