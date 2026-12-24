/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "render.h"

void nx2_fill_rect(const struct nx2_canvas *c, int x, int y, int w, int h, uint32_t rgb)
{
	uint32_t p = nx2_px(rgb);
	for (int j = y < 0 ? 0 : y; j < y + h && j < c->h; j++)
		for (int i = x < 0 ? 0 : x; i < x + w && i < c->w; i++)
			c->px[j * c->stride + i] = p;
}

void nx2_shade_rect(const struct nx2_canvas *c, int x, int y, int w, int h, uint32_t rgb, int a)
{
	uint32_t r = rgb >> 16 & 255, g = rgb >> 8 & 255, b = rgb & 255;
	for (int j = y < 0 ? 0 : y; j < y + h && j < c->h; j++)
		for (int i = x < 0 ? 0 : x; i < x + w && i < c->w; i++) {
			uint32_t *q = &c->px[j * c->stride + i];
			uint32_t qr = *q & 255, qg = *q >> 8 & 255, qb = *q >> 16 & 255;
			qr = (qr * (255 - a) + r * a) / 255;
			qg = (qg * (255 - a) + g * a) / 255;
			qb = (qb * (255 - a) + b * a) / 255;
			*q = 0xff000000u | qb << 16 | qg << 8 | qr;
		}
}

void nx2_draw_glyph(const struct nx2_canvas *c, const struct nx2_font *f, int x, int y, uint32_t cp,
		    uint32_t fg, long bg, int bold)
{
	const unsigned char *g = f->bits + (size_t)nx2_font_glyph(f, cp) * f->h * f->row_bytes;
	uint32_t pf = nx2_px(fg), pb = bg >= 0 ? nx2_px((uint32_t)bg) : 0;
	for (int j = 0; j < f->h; j++, g += f->row_bytes) {
		int yy = y + j;
		if (yy < 0 || yy >= c->h)
			continue;
		uint32_t bits = 0;
		for (int k = 0; k < f->row_bytes; k++)
			bits = bits << 8 | g[k];
		bits <<= 32 - 8 * f->row_bytes;   /* MSB = leftmost pixel */
		if (bold)
			bits |= bits >> 1;
		uint32_t *row = &c->px[yy * c->stride];
		for (int i = 0; i < f->w; i++) {
			int xx = x + i;
			if (xx < 0 || xx >= c->w)
				continue;
			if (bits & (0x80000000u >> i))
				row[xx] = pf;
			else if (bg >= 0)
				row[xx] = pb;
		}
	}
}

static uint32_t next_cp(const char **s)
{
	const unsigned char *p = (const unsigned char *)*s;
	uint32_t c = *p++;
	int n = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
	if (n)
		c &= 0x3f >> n;
	while (n-- > 0 && (*p & 0xc0) == 0x80)
		c = c << 6 | (*p++ & 0x3f);
	*s = (const char *)p;
	return c;
}

int nx2_text_cells(const char *s)
{
	int n = 0;
	while (*s) {
		next_cp(&s);
		n++;
	}
	return n;
}

int nx2_draw_text(const struct nx2_canvas *c, const struct nx2_font *f, int x, int y, const char *s, uint32_t fg,
		  long bg)
{
	int x0 = x;
	while (*s) {
		nx2_draw_glyph(c, f, x, y, next_cp(&s), fg, bg, 0);
		x += f->w;
	}
	return x - x0;
}

static uint32_t resolve(uint32_t col, uint32_t dflt)
{
	if (col == NX2VT_DEFAULT)
		return dflt;
	if (col & 0x1000000u)
		return col & 0xffffff;
	return nx2vt_palette((int)col);
}

void nx2_render_vt(const struct nx2_canvas *c, const struct nx2_font *f, const struct nx2vt *vt, int x0, int y0,
		   int show_cursor)
{
	uint32_t dfg = vt->reverse_video ? NX2_BG : NX2_FG, dbg = vt->reverse_video ? NX2_FG : NX2_BG;
	for (int y = 0; y < vt->rows; y++) {
		for (int x = 0; x < vt->cols; x++) {
			const struct nx2vt_cell *p = nx2vt_view_cell(vt, x, y);
			uint32_t fgc = p->fg;
			if ((p->attr & NX2VT_BOLD) && fgc < 8)
				fgc += 8;
			uint32_t fg = resolve(fgc, dfg), bg = resolve(p->bg, dbg);
			if (p->attr & NX2VT_DIM)
				fg = ((fg >> 1) & 0x7f7f7f) + ((bg >> 1) & 0x7f7f7f);
			int rev = !!(p->attr & NX2VT_REVERSE);
			if (show_cursor && vt->cursor_visible && !vt->view && x == vt->c.x && y == vt->c.y)
				rev = !rev;
			if (rev) {
				uint32_t t = fg;
				fg = bg;
				bg = t;
			}
			int px = x0 + x * f->w, py = y0 + y * f->h;
			uint32_t ch = (p->attr & NX2VT_HIDDEN) ? ' ' : p->ch;
			nx2_draw_glyph(c, f, px, py, ch ? ch : ' ', fg, bg, !!(p->attr & NX2VT_BOLD));
			if (p->attr & NX2VT_UNDERLINE)
				nx2_fill_rect(c, px, py + f->h - 2, f->w, 1, fg);
			if (p->attr & NX2VT_STRIKE)
				nx2_fill_rect(c, px, py + f->h / 2, f->w, 1, fg);
		}
	}
	if (vt->view) {   /* scrolled back: a marker in the top right corner */
		char m[40];
		int n = 0, v = vt->view;
		char d[12];
		int k = 0;
		do d[k++] = (char)('0' + v % 10); while ((v /= 10) && k < 11);
		m[n++] = '[';
		m[n++] = '-';
		while (k)
			m[n++] = d[--k];
		m[n++] = ']';
		m[n] = 0;
		int w = n * f->w;
		nx2_draw_text(c, f, x0 + vt->cols * f->w - w, y0, m, 0x101214, 0xffdd55);
	}
}
