/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "osk.h"

#include <string.h>
#include "keys.h"

enum { K_CHAR, K_USAGE, K_SHIFT, K_SYM, K_CTRL, K_ALT, K_HIDE };

struct okey {
	int kind;
	const char *lab[3];    /* normal, shift, symbol layer (UTF-8, also the character sent) */
	int usage;             /* K_USAGE */
	int width;             /* in key units */
	const char *name;      /* label of special keys */
};

#define C(a, b, c) { K_CHAR, { a, b, c }, 0, 1, NULL }
#define U(u, n, w) { K_USAGE, { NULL, NULL, NULL }, u, w, n }
#define S(k, n, w) { k, { NULL, NULL, NULL }, 0, w, n }

static const struct okey row0[] = {
	U(NX2K_ESC, "Esc", 1), C("1", "!", "F1"), C("2", "@", "²"), C("3", "#", "³"), C("4", "$", "¼"), C("5", "%", "½"),
	C("6", "^", "#"), C("7", "&", "{"), C("8", "*", "["), C("9", "(", "]"), C("0", ")", "}"), C("-", "_", "\\"),
	C("=", "+", "="), U(NX2K_BACKSPACE, "Back", 1),
};
static const struct okey row1[] = {
	U(NX2K_TAB, "Tab", 1), C("q", "Q", "@"), C("w", "W", "~"), C("e", "E", "€"), C("r", "R", "`"), C("t", "T", "^"),
	C("y", "Y", "'"), C("u", "U", "\""), C("i", "I", "|"), C("o", "O", "<"), C("p", "P", ">"), C("[", "{", "°"),
	C("]", "}", "~"), U(NX2K_DELETE, "Del", 1),
};
static const struct okey row2[] = {
	S(K_CTRL, "Ctrl", 1), C("a", "A", "!"), C("s", "S", "$"), C("d", "D", "%"), C("f", "F", "&"), C("g", "G", "*"),
	C("h", "H", "("), C("j", "J", ")"), C("k", "K", "-"), C("l", "L", "_"), C(";", ":", "="), C("'", "\"", "+"),
	C("\\", "|", ";"), U(NX2K_ENTER, "Enter", 1),
};
static const struct okey row3[] = {
	S(K_SHIFT, "Shift", 1), C("\x60", "~", "|"), C("z", "Z", "µ"), C("x", "X", "÷"), C("c", "C", "©"), C("v", "V", "\\"),
	C("b", "B", "{"), C("n", "N", "}"), C("m", "M", "["), C(",", "<", "]"), C(".", ">", "…"), C("/", "?", "·"),
	U(NX2K_HOME, "Home", 1), U(NX2K_UP, "↑", 1),
};
static const struct okey row4[] = {
	S(K_SYM, "Sym", 1), S(K_ALT, "Alt", 1), U(NX2K_PAGEUP, "PgUp", 1), C(" ", " ", " "), U(NX2K_PAGEDOWN, "PgDn", 1),
	U(NX2K_END, "End", 1), U(NX2K_LEFT, "←", 1), U(NX2K_DOWN, "↓", 1), U(NX2K_RIGHT, "→", 1), S(K_HIDE, "Hide", 1),
};

static const struct { const struct okey *k; int n; } rows[5] = {
	{ row0, sizeof(row0) / sizeof(row0[0]) }, { row1, sizeof(row1) / sizeof(row1[0]) },
	{ row2, sizeof(row2) / sizeof(row2[0]) }, { row3, sizeof(row3) / sizeof(row3[0]) },
	{ row4, sizeof(row4) / sizeof(row4[0]) },
};
#define UNITS 14   /* key units per row */

static int key_width(int r, int i)
{
	const struct okey *k = &rows[r].k[i];
	if (r == 4 && k->kind == K_CHAR)   /* the space bar takes what the row leaves */
		return UNITS - (rows[4].n - 1);
	return k->width;
}

void nx2_osk_init(struct nx2_osk *k)
{
	memset(k, 0, sizeof(*k));
	k->row = 2;
	k->col = 1;
}

void nx2_osk_layout(struct nx2_osk *k, int sw, int sh)
{
	k->key_w = (sw - 16) / UNITS;
	k->key_h = 46;
	k->w = k->key_w * UNITS;
	k->h = k->key_h * 5 + 12;
	k->x = (sw - k->w) / 2;
	k->y = sh - k->h;
}

static int key_x(const struct nx2_osk *k, int r, int i)
{
	int u = 0;
	for (int j = 0; j < i; j++)
		u += key_width(r, j);
	return k->x + u * k->key_w;
}

void nx2_osk_move(struct nx2_osk *k, int dx, int dy)
{
	if (dy) {
		/* keep the horizontal position: the key under the same x */
		int cx = key_x(k, k->row, k->col) + key_width(k->row, k->col) * k->key_w / 2;
		k->row = (k->row + dy + 5) % 5;
		k->col = rows[k->row].n - 1;
		for (int i = 0; i < rows[k->row].n; i++)
			if (cx < key_x(k, k->row, i) + key_width(k->row, i) * k->key_w) {
				k->col = i;
				break;
			}
	}
	if (dx)
		k->col = (k->col + dx + rows[k->row].n) % rows[k->row].n;
}

static unsigned utf8_cp(const char *s)
{
	const unsigned char *p = (const unsigned char *)s;
	if (p[0] < 0x80)
		return p[0];
	if ((p[0] & 0xe0) == 0xc0)
		return (p[0] & 0x1fu) << 6 | (p[1] & 0x3f);
	return (p[0] & 0x0fu) << 12 | (p[1] & 0x3fu) << 6 | (p[2] & 0x3f);
}

int nx2_osk_press(struct nx2_osk *k, int app_cursor, char *out)
{
	const struct okey *key = &rows[k->row].k[k->col];
	int mods = (k->ctrl ? NX2KM_CTRL : 0) | (k->alt ? NX2KM_ALT : 0);
	size_t n = 0;
	switch (key->kind) {
	case K_SHIFT:
		if (k->caps)
			k->caps = k->shift = 0;
		else if (k->shift)
			k->caps = 1;
		else
			k->shift = 1;
		return 0;
	case K_SYM: k->sym = !k->sym; return 0;
	case K_CTRL: k->ctrl = !k->ctrl; return 0;
	case K_ALT: k->alt = !k->alt; return 0;
	case K_HIDE: return -1;
	case K_USAGE:
		n = nx2_key_bytes(key->usage, mods | (k->shift ? NX2KM_SHIFT : 0), NX2_LAYOUT_US, app_cursor, out);
		break;
	case K_CHAR: {
		const char *lab = key->lab[k->sym ? 2 : k->shift ? 1 : 0];
		if (k->sym && !strcmp(lab, "F1"))
			n = nx2_key_bytes(NX2K_F1, 0, NX2_LAYOUT_US, app_cursor, out);
		else
			n = nx2_char_bytes(utf8_cp(lab), mods, out);
		break;
	}
	}
	/* one-shot modifiers end with the key (caps lock stays) */
	k->ctrl = k->alt = 0;
	if (!k->caps)
		k->shift = 0;
	return (int)n;
}

int nx2_osk_touch(struct nx2_osk *k, int px, int py, int app_cursor, char *out)
{
	if (px < k->x || px >= k->x + k->w || py < k->y + 6 || py >= k->y + 6 + 5 * k->key_h)
		return -2;
	int r = (py - k->y - 6) / k->key_h;
	for (int i = 0; i < rows[r].n; i++)
		if (px < key_x(k, r, i) + key_width(r, i) * k->key_w) {
			k->row = r;
			k->col = i;
			return nx2_osk_press(k, app_cursor, out);
		}
	return -2;
}

void nx2_osk_draw(const struct nx2_osk *k, const struct nx2_canvas *c, const struct nx2_font *f)
{
	nx2_shade_rect(c, 0, k->y, c->w, k->h, 0x05070a, 215);
	for (int r = 0; r < 5; r++) {
		for (int i = 0; i < rows[r].n; i++) {
			const struct okey *key = &rows[r].k[i];
			int x = key_x(k, r, i) + 2, y = k->y + 6 + r * k->key_h + 2;
			int w = key_width(r, i) * k->key_w - 4, h = k->key_h - 4;
			int sel = r == k->row && i == k->col;
			int on = (key->kind == K_SHIFT && (k->shift || k->caps)) || (key->kind == K_SYM && k->sym) ||
				 (key->kind == K_CTRL && k->ctrl) || (key->kind == K_ALT && k->alt);
			uint32_t bg = sel ? 0x3d7ad6 : on ? 0x5a6a2a : key->kind == K_CHAR ? 0x2a2e35 : 0x1f2329;
			nx2_fill_rect(c, x, y, w, h, bg);
			const char *lab = key->kind == K_CHAR ? key->lab[k->sym ? 2 : (k->shift || k->caps) ? 1 : 0] : key->name;
			if (key->kind == K_SHIFT && k->caps)
				lab = "SHIFT";
			if (key->kind == K_CHAR && !strcmp(lab, " "))
				lab = "Space";
			int tw = nx2_text_cells(lab) * f->w;
			nx2_draw_text(c, f, x + (w - tw) / 2, y + (h - f->h) / 2, lab, sel ? 0xffffff : 0xd8dbe0, -1);
		}
	}
}
