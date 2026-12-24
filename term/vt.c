/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2vt - terminal emulator core, see vt.h. Sequences follow xterm's
 * ctlseqs (the subset xterm-256color's terminfo, readline, ncurses, less,
 * nano, vim and top use).
 */
#include "vt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { S_GROUND, S_ESC, S_ESC_INTER, S_CSI, S_OSC, S_OSC_ESC, S_STR, S_STR_ESC, S_CHARSET };

#define MAXV(a, b) ((a) > (b) ? (a) : (b))
#define MINV(a, b) ((a) < (b) ? (a) : (b))

uint32_t nx2vt_palette(int i)
{
	static const uint32_t base[16] = {
		0x1d1f21, 0xcc4444, 0x44aa44, 0xccaa33, 0x4477cc, 0xaa55aa, 0x33aaaa, 0xc5c8c6,
		0x666666, 0xff6666, 0x77dd77, 0xffdd55, 0x77aaff, 0xdd88dd, 0x66dddd, 0xffffff,
	};
	if (i < 16)
		return base[i < 0 ? 0 : i];
	if (i < 232) {
		static const int lv[6] = { 0, 95, 135, 175, 215, 255 };
		i -= 16;
		return (uint32_t)(lv[i / 36] << 16 | lv[(i / 6) % 6] << 8 | lv[i % 6]);
	}
	if (i < 256) {
		int g = 8 + (i - 232) * 10;
		return (uint32_t)(g << 16 | g << 8 | g);
	}
	return 0xc5c8c6;
}

static struct nx2vt_cell blank(const struct nx2vt *vt)
{
	/* erase uses the current background (xterm's back-colour erase) */
	struct nx2vt_cell b = { ' ', NX2VT_DEFAULT, vt->c.bg, 0 };
	return b;
}

static struct nx2vt_cell *cell(struct nx2vt *vt, int x, int y) { return &vt->screen[y * vt->cols + x]; }

static void fill(struct nx2vt *vt, int y, int x0, int x1)
{
	struct nx2vt_cell b = blank(vt);
	for (int x = x0; x < x1; x++)
		*cell(vt, x, y) = b;
}

static void changed(struct nx2vt *vt) { vt->changes++; }

static void reset_tabs(struct nx2vt *vt)
{
	for (int x = 0; x < vt->cols; x++)
		vt->tabs[x] = x && x % 8 == 0;
}

static void reset_state(struct nx2vt *vt)
{
	memset(&vt->c, 0, sizeof(vt->c));
	vt->c.fg = vt->c.bg = NX2VT_DEFAULT;
	vt->saved_main = vt->saved_alt = vt->c;
	vt->top = 0;
	vt->bot = vt->rows - 1;
	vt->autowrap = 1;
	vt->insert = vt->lnm = vt->app_cursor = vt->app_keypad = vt->bracketed_paste = vt->reverse_video = 0;
	vt->cursor_visible = 1;
	vt->state = S_GROUND;
	vt->u8_need = 0;
	reset_tabs(vt);
}

int nx2vt_init(struct nx2vt *vt, int cols, int rows, int scrollback)
{
	memset(vt, 0, sizeof(*vt));
	vt->cols = cols;
	vt->rows = rows;
	vt->main = calloc((size_t)cols * rows, sizeof(struct nx2vt_cell));
	vt->alt = calloc((size_t)cols * rows, sizeof(struct nx2vt_cell));
	vt->tabs = calloc((size_t)cols, 1);
	vt->sb_cap = scrollback;
	vt->sb = scrollback ? calloc((size_t)cols * scrollback, sizeof(struct nx2vt_cell)) : NULL;
	if (!vt->main || !vt->alt || !vt->tabs || (scrollback && !vt->sb)) {
		nx2vt_free(vt);
		return -1;
	}
	vt->screen = vt->main;
	reset_state(vt);
	for (int y = 0; y < rows; y++) {
		fill(vt, y, 0, cols);
		vt->screen = vt->alt;
		fill(vt, y, 0, cols);
		vt->screen = vt->main;
	}
	return 0;
}

void nx2vt_free(struct nx2vt *vt)
{
	free(vt->main);
	free(vt->alt);
	free(vt->tabs);
	free(vt->sb);
	vt->main = vt->alt = vt->screen = vt->sb = NULL;
	vt->tabs = NULL;
}

void nx2vt_set_reply(struct nx2vt *vt, nx2vt_reply_fn fn, void *ctx)
{
	vt->reply = fn;
	vt->reply_ctx = ctx;
}

static void reply(struct nx2vt *vt, const char *s)
{
	if (vt->reply)
		vt->reply(vt->reply_ctx, s, strlen(s));
}

void nx2vt_reset(struct nx2vt *vt)
{
	vt->alt_active = 0;
	vt->screen = vt->main;
	reset_state(vt);
	for (int y = 0; y < vt->rows; y++)
		fill(vt, y, 0, vt->cols);
	vt->title[0] = 0;
	vt->view = 0;
	changed(vt);
}

/* ---- scrolling ---- */
static void sb_push(struct nx2vt *vt, const struct nx2vt_cell *line)
{
	if (!vt->sb_cap)
		return;
	int slot;
	if (vt->sb_len < vt->sb_cap) {
		slot = (vt->sb_head + vt->sb_len) % vt->sb_cap;
		vt->sb_len++;
	} else {
		slot = vt->sb_head;
		vt->sb_head = (vt->sb_head + 1) % vt->sb_cap;
	}
	memcpy(&vt->sb[(size_t)slot * vt->cols], line, sizeof(*line) * vt->cols);
	if (vt->view && vt->view < vt->sb_len)
		vt->view++;   /* keep the scrolled-back view where it is */
}

static void scroll_up(struct nx2vt *vt, int top, int bot, int n)
{
	if (n <= 0)
		return;
	n = MINV(n, bot - top + 1);
	if (top == 0 && !vt->alt_active)
		for (int i = 0; i < n; i++)
			sb_push(vt, cell(vt, 0, i));
	memmove(cell(vt, 0, top), cell(vt, 0, top + n), sizeof(struct nx2vt_cell) * vt->cols * (bot - top + 1 - n));
	for (int y = bot - n + 1; y <= bot; y++)
		fill(vt, y, 0, vt->cols);
	changed(vt);
}

static void scroll_down(struct nx2vt *vt, int top, int bot, int n)
{
	if (n <= 0)
		return;
	n = MINV(n, bot - top + 1);
	memmove(cell(vt, 0, top + n), cell(vt, 0, top), sizeof(struct nx2vt_cell) * vt->cols * (bot - top + 1 - n));
	for (int y = top; y < top + n; y++)
		fill(vt, y, 0, vt->cols);
	changed(vt);
}

static void linefeed(struct nx2vt *vt)
{
	if (vt->c.y == vt->bot)
		scroll_up(vt, vt->top, vt->bot, 1);
	else if (vt->c.y < vt->rows - 1)
		vt->c.y++;
}

static void reverse_index(struct nx2vt *vt)
{
	if (vt->c.y == vt->top)
		scroll_down(vt, vt->top, vt->bot, 1);
	else if (vt->c.y > 0)
		vt->c.y--;
}

/* ---- cursor ---- */
static void move_to(struct nx2vt *vt, int x, int y)
{
	int lo = vt->c.origin ? vt->top : 0, hi = vt->c.origin ? vt->bot : vt->rows - 1;
	vt->c.x = MAXV(0, MINV(x, vt->cols - 1));
	vt->c.y = MAXV(lo, MINV(y, hi));
	vt->c.wrapnext = 0;
}

static void move_abs(struct nx2vt *vt, int x, int y)   /* CUP: y relative to origin */
{
	move_to(vt, x, y + (vt->c.origin ? vt->top : 0));
}

static void save_cursor(struct nx2vt *vt)
{
	if (vt->alt_active)
		vt->saved_alt = vt->c;
	else
		vt->saved_main = vt->c;
}

static void restore_cursor(struct nx2vt *vt)
{
	vt->c = vt->alt_active ? vt->saved_alt : vt->saved_main;
	vt->c.x = MINV(vt->c.x, vt->cols - 1);
	vt->c.y = MINV(vt->c.y, vt->rows - 1);
}

static void set_alt(struct nx2vt *vt, int on, int clear)
{
	if (on == vt->alt_active)
		return;
	vt->alt_active = on;
	vt->screen = on ? vt->alt : vt->main;
	if (on && clear)
		for (int y = 0; y < vt->rows; y++)
			fill(vt, y, 0, vt->cols);
	vt->view = 0;
	changed(vt);
}

/* ---- printing ---- */
static uint32_t dec_graphics(uint32_t ch)
{
	static const uint16_t g[32] = {   /* 0x5f .. 0x7e */
		0x00a0, 0x25c6, 0x2592, 0x2409, 0x240c, 0x240d, 0x240a, 0x00b0, 0x00b1, 0x2424, 0x240b,
		0x2518, 0x2510, 0x250c, 0x2514, 0x253c, 0x23ba, 0x23bb, 0x2500, 0x23bc, 0x23bd, 0x251c,
		0x2524, 0x2534, 0x252c, 0x2502, 0x2264, 0x2265, 0x03c0, 0x2260, 0x00a3, 0x00b7,
	};
	return ch >= 0x5f && ch <= 0x7e ? g[ch - 0x5f] : ch;
}

static int zero_width(uint32_t ch)
{
	return (ch >= 0x300 && ch <= 0x36f) || (ch >= 0x200b && ch <= 0x200f) || ch == 0xfeff ||
	       (ch >= 0xfe00 && ch <= 0xfe0f);
}

static void put_char(struct nx2vt *vt, uint32_t ch)
{
	if (vt->c.g[vt->c.gl] == 1)
		ch = dec_graphics(ch);
	if (zero_width(ch))
		return;
	if (vt->c.wrapnext && vt->autowrap) {
		vt->c.x = 0;
		linefeed(vt);
	}
	vt->c.wrapnext = 0;
	if (vt->insert && vt->c.x < vt->cols - 1)
		memmove(cell(vt, vt->c.x + 1, vt->c.y), cell(vt, vt->c.x, vt->c.y),
			sizeof(struct nx2vt_cell) * (vt->cols - vt->c.x - 1));
	struct nx2vt_cell *p = cell(vt, vt->c.x, vt->c.y);
	p->ch = ch;
	p->fg = vt->c.fg;
	p->bg = vt->c.bg;
	p->attr = vt->c.attr;
	vt->last_ch = ch;
	if (vt->c.x == vt->cols - 1)
		vt->c.wrapnext = 1;
	else
		vt->c.x++;
	changed(vt);
}

/* ---- SGR ---- */
static int sgr_colour(struct nx2vt *vt, int *i, uint32_t *out)
{
	/* 38;5;n or 38;2;r;g;b (colon sub-parameters arrive as plain parameters) */
	int k = *i;
	if (k + 1 < vt->nparams && vt->params[k + 1] == 5 && k + 2 < vt->nparams) {
		*out = (uint32_t)(vt->params[k + 2] & 255);
		*i = k + 2;
		return 1;
	}
	if (k + 1 < vt->nparams && vt->params[k + 1] == 2 && k + 4 < vt->nparams) {
		*out = NX2VT_RGB(vt->params[k + 2] & 255, vt->params[k + 3] & 255, vt->params[k + 4] & 255);
		*i = k + 4;
		return 1;
	}
	*i = vt->nparams;
	return 0;
}

static void sgr(struct nx2vt *vt)
{
	if (!vt->nparams) {
		vt->params[0] = 0;
		vt->nparams = 1;
	}
	for (int i = 0; i < vt->nparams; i++) {
		int p = vt->params[i];
		uint32_t col;
		switch (p) {
		case 0: vt->c.attr = 0; vt->c.fg = vt->c.bg = NX2VT_DEFAULT; break;
		case 1: vt->c.attr |= NX2VT_BOLD; break;
		case 2: vt->c.attr |= NX2VT_DIM; break;
		case 3: vt->c.attr |= NX2VT_ITALIC; break;
		case 4: vt->c.attr |= NX2VT_UNDERLINE; break;
		case 5: case 6: vt->c.attr |= NX2VT_BLINK; break;
		case 7: vt->c.attr |= NX2VT_REVERSE; break;
		case 8: vt->c.attr |= NX2VT_HIDDEN; break;
		case 9: vt->c.attr |= NX2VT_STRIKE; break;
		case 21: case 22: vt->c.attr &= ~(NX2VT_BOLD | NX2VT_DIM); break;
		case 23: vt->c.attr &= ~NX2VT_ITALIC; break;
		case 24: vt->c.attr &= ~NX2VT_UNDERLINE; break;
		case 25: vt->c.attr &= ~NX2VT_BLINK; break;
		case 27: vt->c.attr &= ~NX2VT_REVERSE; break;
		case 28: vt->c.attr &= ~NX2VT_HIDDEN; break;
		case 29: vt->c.attr &= ~NX2VT_STRIKE; break;
		case 38: if (sgr_colour(vt, &i, &col)) vt->c.fg = col; break;
		case 39: vt->c.fg = NX2VT_DEFAULT; break;
		case 48: if (sgr_colour(vt, &i, &col)) vt->c.bg = col; break;
		case 49: vt->c.bg = NX2VT_DEFAULT; break;
		default:
			if (p >= 30 && p <= 37) vt->c.fg = (uint32_t)(p - 30);
			else if (p >= 40 && p <= 47) vt->c.bg = (uint32_t)(p - 40);
			else if (p >= 90 && p <= 97) vt->c.fg = (uint32_t)(p - 90 + 8);
			else if (p >= 100 && p <= 107) vt->c.bg = (uint32_t)(p - 100 + 8);
		}
	}
}

/* ---- modes ---- */
static void set_mode(struct nx2vt *vt, int on)
{
	for (int i = 0; i < MAXV(vt->nparams, 1); i++) {
		int p = vt->nparams ? vt->params[i] : 0;
		if (vt->priv == '?') {
			switch (p) {
			case 1: vt->app_cursor = on; break;
			case 5: vt->reverse_video = on; changed(vt); break;
			case 6: vt->c.origin = on; move_abs(vt, 0, 0); break;
			case 7: vt->autowrap = on; break;
			case 25: vt->cursor_visible = on; changed(vt); break;
			case 47: case 1047: set_alt(vt, on, on); break;
			case 1048: if (on) save_cursor(vt); else restore_cursor(vt); break;
			case 1049:
				if (on) {
					save_cursor(vt);   /* saved for the main screen */
					set_alt(vt, 1, 1);
				} else {
					set_alt(vt, 0, 0);
					restore_cursor(vt);
				}
				break;
			case 2004: vt->bracketed_paste = on; break;
			default: break;   /* mouse modes, blinking cursor, ... ignored */
			}
		} else if (!vt->priv) {
			if (p == 4)
				vt->insert = on;
			else if (p == 20)
				vt->lnm = on;
		}
	}
}

static int P(struct nx2vt *vt, int i, int dflt)
{
	return i < vt->nparams && vt->params[i] > 0 ? vt->params[i] : dflt;
}

static void erase_display(struct nx2vt *vt, int mode)
{
	if (mode == 0) {
		fill(vt, vt->c.y, vt->c.x, vt->cols);
		for (int y = vt->c.y + 1; y < vt->rows; y++)
			fill(vt, y, 0, vt->cols);
	} else if (mode == 1) {
		fill(vt, vt->c.y, 0, vt->c.x + 1);
		for (int y = 0; y < vt->c.y; y++)
			fill(vt, y, 0, vt->cols);
	} else if (mode == 2) {
		for (int y = 0; y < vt->rows; y++)
			fill(vt, y, 0, vt->cols);
	} else if (mode == 3) {
		vt->sb_len = vt->sb_head = vt->view = 0;
	}
	changed(vt);
}

static void csi(struct nx2vt *vt, char f)
{
	int n = P(vt, 0, 1);
	char buf[64];
	if (vt->inter == ' ' || vt->inter == '"' || vt->inter == '$' || vt->inter == '!') {
		if (vt->inter == '!' && f == 'p')   /* DECSTR soft reset */
			reset_state(vt);
		return;   /* DECSCUSR (cursor style) and others: ignored */
	}
	if (vt->priv == '>' || vt->priv == '=') {
		if (f == 'c' && vt->priv == '>')
			reply(vt, "\x1b[>0;95;0c");   /* secondary DA: an old xterm, so programs stay conservative */
		return;
	}
	switch (f) {
	case '@': {   /* ICH */
		n = MINV(n, vt->cols - vt->c.x);
		memmove(cell(vt, vt->c.x + n, vt->c.y), cell(vt, vt->c.x, vt->c.y),
			sizeof(struct nx2vt_cell) * (vt->cols - vt->c.x - n));
		fill(vt, vt->c.y, vt->c.x, vt->c.x + n);
		break;
	}
	case 'A': move_to(vt, vt->c.x, MAXV(vt->c.y - n, vt->c.y >= vt->top ? vt->top : 0)); break;
	case 'B': case 'e': move_to(vt, vt->c.x, MINV(vt->c.y + n, vt->c.y <= vt->bot ? vt->bot : vt->rows - 1)); break;
	case 'C': case 'a': move_to(vt, vt->c.x + n, vt->c.y); break;
	case 'D': move_to(vt, vt->c.x - n, vt->c.y); break;
	case 'E': move_to(vt, 0, vt->c.y + n); break;
	case 'F': move_to(vt, 0, vt->c.y - n); break;
	case 'G': case '`': move_to(vt, n - 1, vt->c.y); break;
	case 'H': case 'f': move_abs(vt, P(vt, 1, 1) - 1, P(vt, 0, 1) - 1); break;
	case 'I':
		while (n-- > 0) {
			int x = vt->c.x + 1;
			while (x < vt->cols - 1 && !vt->tabs[x])
				x++;
			vt->c.x = MINV(x, vt->cols - 1);
		}
		break;
	case 'J': erase_display(vt, vt->nparams ? vt->params[0] : 0); break;
	case 'K': {
		int m = vt->nparams ? vt->params[0] : 0;
		if (m == 0) fill(vt, vt->c.y, vt->c.x, vt->cols);
		else if (m == 1) fill(vt, vt->c.y, 0, vt->c.x + 1);
		else fill(vt, vt->c.y, 0, vt->cols);
		break;
	}
	case 'L': if (vt->c.y >= vt->top && vt->c.y <= vt->bot) { scroll_down(vt, vt->c.y, vt->bot, n); vt->c.x = 0; } break;
	case 'M':
		if (vt->c.y >= vt->top && vt->c.y <= vt->bot) {
			int save = vt->alt_active;
			vt->alt_active = 1;   /* deleted lines never go to the scrollback */
			scroll_up(vt, vt->c.y, vt->bot, n);
			vt->alt_active = save;
			vt->c.x = 0;
		}
		break;
	case 'P': {   /* DCH */
		n = MINV(n, vt->cols - vt->c.x);
		memmove(cell(vt, vt->c.x, vt->c.y), cell(vt, vt->c.x + n, vt->c.y),
			sizeof(struct nx2vt_cell) * (vt->cols - vt->c.x - n));
		fill(vt, vt->c.y, vt->cols - n, vt->cols);
		break;
	}
	case 'S': scroll_up(vt, vt->top, vt->bot, n); break;
	case 'T': scroll_down(vt, vt->top, vt->bot, n); break;
	case 'X': fill(vt, vt->c.y, vt->c.x, MINV(vt->c.x + n, vt->cols)); break;
	case 'Z':
		while (n-- > 0) {
			int x = vt->c.x - 1;
			while (x > 0 && !vt->tabs[x])
				x--;
			vt->c.x = MAXV(x, 0);
		}
		break;
	case 'b': for (int i = 0; i < MINV(n, 65535) && vt->last_ch; i++) put_char(vt, vt->last_ch); break;
	case 'c': if (!vt->priv) reply(vt, "\x1b[?62;22c"); break;   /* VT220 with ANSI colour */
	case 'd': move_abs(vt, vt->c.x, n - 1); break;
	case 'g':
		if (!vt->nparams || vt->params[0] == 0) vt->tabs[vt->c.x] = 0;
		else if (vt->params[0] == 3) memset(vt->tabs, 0, (size_t)vt->cols);
		break;
	case 'h': set_mode(vt, 1); break;
	case 'l': set_mode(vt, 0); break;
	case 'm': if (!vt->priv) sgr(vt); break;
	case 'n':
		if (vt->priv)
			break;
		if (P(vt, 0, 0) == 5)
			reply(vt, "\x1b[0n");
		else if (P(vt, 0, 0) == 6) {
			snprintf(buf, sizeof(buf), "\x1b[%d;%dR", vt->c.y + 1 - (vt->c.origin ? vt->top : 0), vt->c.x + 1);
			reply(vt, buf);
		}
		break;
	case 'r':
		if (!vt->priv) {
			int t = P(vt, 0, 1) - 1, b = P(vt, 1, vt->rows) - 1;
			if (b > vt->rows - 1) b = vt->rows - 1;
			if (t < b) {
				vt->top = t;
				vt->bot = b;
				move_abs(vt, 0, 0);
			}
		}
		break;
	case 's': if (!vt->priv) save_cursor(vt); break;
	case 'u': if (!vt->priv) restore_cursor(vt); break;
	case 't':
		if (P(vt, 0, 0) == 18) {   /* text area size in characters */
			snprintf(buf, sizeof(buf), "\x1b[8;%d;%dt", vt->rows, vt->cols);
			reply(vt, buf);
		}
		break;
	default: break;
	}
	changed(vt);
}

static void esc(struct nx2vt *vt, char f)
{
	switch (f) {
	case '7': save_cursor(vt); break;
	case '8': restore_cursor(vt); break;
	case 'D': linefeed(vt); break;
	case 'E': vt->c.x = 0; linefeed(vt); break;
	case 'M': reverse_index(vt); break;
	case 'H': vt->tabs[vt->c.x] = 1; break;
	case 'c': nx2vt_reset(vt); break;
	case '=': vt->app_keypad = 1; break;
	case '>': vt->app_keypad = 0; break;
	default: break;
	}
	vt->c.wrapnext = vt->c.wrapnext && (f == '7' || f == '8' || f == 'H' || f == '=' || f == '>');
	changed(vt);
}

static void osc_done(struct nx2vt *vt)
{
	vt->osc[vt->osc_len] = 0;
	if ((vt->osc[0] == '0' || vt->osc[0] == '2') && vt->osc[1] == ';') {
		snprintf(vt->title, sizeof(vt->title), "%s", vt->osc + 2);
		changed(vt);
	}
}

static void control(struct nx2vt *vt, uint32_t ch)
{
	switch (ch) {
	case 7: vt->bells++; break;
	case 8: if (vt->c.x > 0) vt->c.x--; vt->c.wrapnext = 0; break;
	case 9: {
		int x = vt->c.x + 1;
		while (x < vt->cols - 1 && !vt->tabs[x])
			x++;
		vt->c.x = MINV(x, vt->cols - 1);
		break;
	}
	case 10: case 11: case 12:
		linefeed(vt);
		if (vt->lnm)
			vt->c.x = 0;
		break;
	case 13: vt->c.x = 0; vt->c.wrapnext = 0; break;
	case 14: vt->c.gl = 1; break;
	case 15: vt->c.gl = 0; break;
	default: break;
	}
	changed(vt);
}

static void feed(struct nx2vt *vt, uint32_t ch)
{
	/* C0 controls act in every state except strings (as xterm) */
	if (ch == 0x18 || ch == 0x1a) {   /* CAN, SUB: abort */
		vt->state = S_GROUND;
		return;
	}
	if (ch == 0x1b && vt->state != S_OSC && vt->state != S_STR) {
		vt->state = S_ESC;
		vt->inter = 0;
		return;
	}
	switch (vt->state) {
	case S_GROUND:
		if (ch < 0x20 || ch == 0x7f) {
			if (ch != 0x7f)
				control(vt, ch);
		} else {
			put_char(vt, ch);
		}
		return;
	case S_ESC:
		if (ch < 0x20) {
			control(vt, ch);
			return;
		}
		switch (ch) {
		case '[':
			vt->state = S_CSI;
			vt->nparams = 0;
			vt->have_param = 0;
			vt->priv = vt->inter = 0;
			memset(vt->params, 0, sizeof(vt->params));
			return;
		case ']': vt->state = S_OSC; vt->osc_len = 0; return;
		case 'P': case '_': case '^': case 'X': vt->state = S_STR; return;
		case '(': case ')': case '*': case '+': vt->inter = (char)ch; vt->state = S_CHARSET; return;
		case '#': case '%': case ' ': vt->inter = (char)ch; vt->state = S_ESC_INTER; return;
		default:
			vt->state = S_GROUND;
			esc(vt, (char)ch);
			return;
		}
	case S_ESC_INTER:
		if (vt->inter == '#' && ch == '8') {   /* DECALN: screen of E */
			for (int y = 0; y < vt->rows; y++)
				for (int x = 0; x < vt->cols; x++) {
					struct nx2vt_cell *p = cell(vt, x, y);
					p->ch = 'E';
					p->fg = p->bg = NX2VT_DEFAULT;
					p->attr = 0;
				}
			changed(vt);
		}
		vt->state = S_GROUND;
		return;
	case S_CHARSET:
		if (vt->inter == '(' || vt->inter == ')')
			vt->c.g[vt->inter == ')'] = ch == '0' ? 1 : 0;
		vt->state = S_GROUND;
		return;
	case S_CSI:
		if (ch >= '0' && ch <= '9') {
			if (!vt->nparams)
				vt->nparams = 1;
			int *p = &vt->params[vt->nparams - 1];
			if (*p < 100000)
				*p = *p * 10 + (int)(ch - '0');
			vt->have_param = 1;
		} else if (ch == ';' || ch == ':') {
			if (!vt->nparams)
				vt->nparams = 1;
			if (vt->nparams < 16)
				vt->params[vt->nparams++] = 0;
		} else if (ch == '?' || ch == '>' || ch == '=' || ch == '<') {
			vt->priv = (char)ch;
		} else if (ch >= 0x20 && ch <= 0x2f) {
			vt->inter = (char)ch;
		} else if (ch >= 0x40 && ch <= 0x7e) {
			vt->state = S_GROUND;
			csi(vt, (char)ch);
		} else if (ch < 0x20) {
			control(vt, ch);
		} else {
			vt->state = S_GROUND;
		}
		return;
	case S_OSC:
		if (ch == 7) {
			osc_done(vt);
			vt->state = S_GROUND;
		} else if (ch == 0x1b) {
			vt->state = S_OSC_ESC;
		} else if (vt->osc_len < (int)sizeof(vt->osc) - 1 && ch >= 0x20) {
			vt->osc[vt->osc_len++] = (char)(ch < 0x80 ? ch : '?');
		}
		return;
	case S_OSC_ESC:   /* ST = ESC \ */
		osc_done(vt);
		vt->state = ch == '\\' ? S_GROUND : S_ESC;
		return;
	case S_STR:
		if (ch == 0x1b)
			vt->state = S_STR_ESC;
		return;
	case S_STR_ESC:
		vt->state = ch == '\\' ? S_GROUND : S_STR;
		return;
	}
}

void nx2vt_write(struct nx2vt *vt, const char *data, size_t len)
{
	const unsigned char *s = (const unsigned char *)data;
	for (size_t i = 0; i < len; i++) {
		unsigned char b = s[i];
		if (vt->u8_need) {
			if ((b & 0xc0) == 0x80) {
				vt->u8_cp = (vt->u8_cp << 6) | (b & 0x3f);
				if (--vt->u8_need == 0)
					feed(vt, vt->u8_cp);
				continue;
			}
			vt->u8_need = 0;
			feed(vt, 0xfffd);   /* broken sequence; this byte is handled normally */
		}
		if (b < 0x80)
			feed(vt, b);
		else if ((b & 0xe0) == 0xc0) { vt->u8_cp = b & 0x1f; vt->u8_need = 1; }
		else if ((b & 0xf0) == 0xe0) { vt->u8_cp = b & 0x0f; vt->u8_need = 2; }
		else if ((b & 0xf8) == 0xf0) { vt->u8_cp = b & 0x07; vt->u8_need = 3; }
		else feed(vt, 0xfffd);
	}
}

/* ---- view ---- */
int nx2vt_scroll_view(struct nx2vt *vt, int lines)
{
	int v = vt->view + lines;
	if (vt->alt_active)
		v = 0;
	vt->view = MAXV(0, MINV(v, vt->sb_len));
	changed(vt);
	return vt->view;
}

const struct nx2vt_cell *nx2vt_view_cell(const struct nx2vt *vt, int x, int y)
{
	int line = y - vt->view;   /* < 0: from the scrollback */
	if (line >= 0)
		return &vt->screen[line * vt->cols + x];
	int idx = vt->sb_len + line;   /* 0 = oldest */
	return &vt->sb[(size_t)((vt->sb_head + idx) % vt->sb_cap) * vt->cols + x];
}

size_t nx2vt_row_text(const struct nx2vt *vt, int y, char *out, size_t size)
{
	size_t n = 0, keep = 0;
	for (int x = 0; x < vt->cols && n + 5 < size; x++) {
		uint32_t c = nx2vt_view_cell(vt, x, y)->ch;
		if (c < 0x80) {
			out[n++] = (char)c;
		} else if (c < 0x800) {
			out[n++] = (char)(0xc0 | c >> 6);
			out[n++] = (char)(0x80 | (c & 0x3f));
		} else if (c < 0x10000) {
			out[n++] = (char)(0xe0 | c >> 12);
			out[n++] = (char)(0x80 | ((c >> 6) & 0x3f));
			out[n++] = (char)(0x80 | (c & 0x3f));
		} else {
			out[n++] = (char)(0xf0 | c >> 18);
			out[n++] = (char)(0x80 | ((c >> 12) & 0x3f));
			out[n++] = (char)(0x80 | ((c >> 6) & 0x3f));
			out[n++] = (char)(0x80 | (c & 0x3f));
		}
		if (c != ' ')
			keep = n;
	}
	out[keep] = 0;
	return keep;
}
