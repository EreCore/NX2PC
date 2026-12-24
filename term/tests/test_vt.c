/* SPDX-License-Identifier: GPL-2.0-or-later
 * Unit tests of the terminal emulator, keys and on-screen keyboard (host). */
#include <stdio.h>
#include <string.h>
#include "keys.h"
#include "osk.h"
#include "render.h"
#include "vt.h"

static int fails, n;
static char replies[256];
static size_t nrep;

#define CHECK(c, ...) do { n++; if (!(c)) { fails++; printf("ERROR %s:%d ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void rep(void *ctx, const char *d, size_t len)
{
	if (nrep + len < sizeof(replies)) {
		memcpy(replies + nrep, d, len);
		nrep += len;
		replies[nrep] = 0;
	}
}

static const char *row(struct nx2vt *vt, int y)
{
	static char b[1024];
	nx2vt_row_text(vt, y, b, sizeof(b));
	return b;
}

static void w(struct nx2vt *vt, const char *s) { nx2vt_write(vt, s, strlen(s)); }

int main(void)
{
	struct nx2vt vt;
	nx2vt_init(&vt, 20, 5, 50);
	nx2vt_set_reply(&vt, rep, NULL);

	w(&vt, "hallo\r\nwelt");
	CHECK(!strcmp(row(&vt, 0), "hallo") && !strcmp(row(&vt, 1), "welt"), "CR LF: '%s' '%s'", row(&vt, 0), row(&vt, 1));
	CHECK(vt.c.x == 4 && vt.c.y == 1, "cursor %d,%d", vt.c.x, vt.c.y);

	w(&vt, "\x1b[2J\x1b[3;5HX");
	CHECK(!strcmp(row(&vt, 2), "    X") && !strcmp(row(&vt, 0), ""), "CUP/ED: '%s'", row(&vt, 2));

	/* autowrap: the 21st character goes to the next line */
	w(&vt, "\x1b[H\x1b[2J" "abcdefghijklmnopqrstU");
	CHECK(!strcmp(row(&vt, 0), "abcdefghijklmnopqrst") && !strcmp(row(&vt, 1), "U"), "wrap '%s' '%s'", row(&vt, 0), row(&vt, 1));

	/* scrolling into the scrollback */
	w(&vt, "\x1b[H\x1b[2J1\r\n2\r\n3\r\n4\r\n5\r\n6");
	CHECK(!strcmp(row(&vt, 0), "2") && !strcmp(row(&vt, 4), "6") && vt.sb_len >= 1, "scroll '%s' sb %d", row(&vt, 0), vt.sb_len);
	nx2vt_scroll_view(&vt, 1);
	CHECK(!strcmp(row(&vt, 0), "1"), "scrollback view '%s'", row(&vt, 0));
	nx2vt_scroll_view(&vt, -10);

	/* scroll region: lines 2-4, LF at the bottom of it scrolls only them */
	w(&vt, "\x1b[H\x1b[2Ja\r\nb\r\nc\r\nd\r\ne\x1b[2;4r\x1b[4;1H\n");
	CHECK(!strcmp(row(&vt, 0), "a") && !strcmp(row(&vt, 1), "c") && !strcmp(row(&vt, 3), "") && !strcmp(row(&vt, 4), "e"),
	      "DECSTBM: %s|%s|%s|%s|%s", row(&vt, 0), row(&vt, 1), row(&vt, 2), row(&vt, 3), row(&vt, 4));
	w(&vt, "\x1b[r");

	/* insert/delete lines and characters */
	w(&vt, "\x1b[H\x1b[2J" "12345\x1b[1;2H\x1b[2P");
	CHECK(!strcmp(row(&vt, 0), "145"), "DCH '%s'", row(&vt, 0));
	w(&vt, "\x1b[2@");
	CHECK(!strcmp(row(&vt, 0), "1  45"), "ICH '%s'", row(&vt, 0));
	w(&vt, "\x1b[1;3HZ\x1b[K");
	CHECK(!strcmp(row(&vt, 0), "1 Z"), "EL '%s'", row(&vt, 0));
	w(&vt, "\x1b[H\x1b[2Jl1\r\nl2\r\nl3\x1b[2;1H\x1b[L");
	CHECK(!strcmp(row(&vt, 1), "") && !strcmp(row(&vt, 2), "l2"), "IL '%s' '%s'", row(&vt, 1), row(&vt, 2));
	w(&vt, "\x1b[M");
	CHECK(!strcmp(row(&vt, 1), "l2"), "DL '%s'", row(&vt, 1));

	/* alternate screen keeps the main screen */
	w(&vt, "\x1b[H\x1b[2Jmain\x1b[?1049h");
	CHECK(vt.alt_active && !strcmp(row(&vt, 0), ""), "alt on");
	w(&vt, "ALT");
	w(&vt, "\x1b[?1049l");
	CHECK(!vt.alt_active && !strcmp(row(&vt, 0), "main") && vt.c.x == 4, "alt off '%s' x %d", row(&vt, 0), vt.c.x);

	/* UTF-8 and DEC line drawing */
	w(&vt, "\x1b[H\x1b[2Jäß€\x1b(0qx\x1b(B");
	CHECK(!strcmp(row(&vt, 0), "äß€─│"), "UTF-8/ACS '%s'", row(&vt, 0));

	/* colours */
	w(&vt, "\x1b[H\x1b[2J\x1b[1;31mA\x1b[38;5;200mB\x1b[38;2;1;2;3mC\x1b[0mD");
	const struct nx2vt_cell *c = nx2vt_view_cell(&vt, 0, 0);
	CHECK(c[0].fg == 1 && (c[0].attr & NX2VT_BOLD) && c[1].fg == 200 && c[2].fg == NX2VT_RGB(1, 2, 3) &&
	      c[3].fg == NX2VT_DEFAULT && !c[3].attr, "SGR");

	/* replies: cursor position, device attributes */
	nrep = 0;
	w(&vt, "\x1b[2;3H\x1b[6n\x1b[c");
	CHECK(!strcmp(replies, "\x1b[2;3R\x1b[?62;22c"), "DSR/DA '%s'", replies + 1);

	/* backspace, tab, title */
	w(&vt, "\x1b[H\x1b[2Jab\bX\tY\x1b]0;Titel\x07");
	CHECK(!strcmp(row(&vt, 0), "aX      Y") && !strcmp(vt.title, "Titel"), "BS/TAB/OSC '%s' '%s'", row(&vt, 0), vt.title);

	/* a sequence split over two writes */
	w(&vt, "\x1b[H\x1b[2J\x1b[3");
	w(&vt, "1mR\xc3");
	w(&vt, "\xa4");
	CHECK(nx2vt_view_cell(&vt, 0, 0)->fg == 1 && nx2vt_view_cell(&vt, 1, 0)->ch == 0xe4, "split");

	/* keys */
	char k[16];
	size_t kn = nx2_key_bytes(NX2K_UP, 0, NX2_LAYOUT_DE, 0, k);
	CHECK(kn == 3 && !memcmp(k, "\x1b[A", 3), "up");
	kn = nx2_key_bytes(NX2K_UP, 0, NX2_LAYOUT_DE, 1, k);
	CHECK(kn == 3 && !memcmp(k, "\x1bOA", 3), "up app");
	kn = nx2_key_bytes(28, 0, NX2_LAYOUT_DE, 0, k);   /* US 'y' key = 'z' in QWERTZ */
	CHECK(kn == 1 && k[0] == 'z', "qwertz");
	kn = nx2_key_bytes(6, NX2KM_CTRL, NX2_LAYOUT_DE, 0, k);
	CHECK(kn == 1 && k[0] == 3, "ctrl-c");
	kn = nx2_key_bytes(20, NX2KM_ALTGR, NX2_LAYOUT_DE, 0, k);
	CHECK(kn == 1 && k[0] == '@', "altgr-q");
	kn = nx2_key_bytes(100, NX2KM_ALTGR, NX2_LAYOUT_DE, 0, k);
	CHECK(kn == 1 && k[0] == '|', "altgr-<");
	kn = nx2_key_bytes(52, 0, NX2_LAYOUT_DE, 0, k);
	CHECK(kn == 2 && !memcmp(k, "ä", 2), "ä");
	kn = nx2_key_bytes(NX2K_RIGHT, NX2KM_CTRL, NX2_LAYOUT_DE, 0, k);
	CHECK(kn == 6 && !memcmp(k, "\x1b[1;5C", 6), "ctrl-right");
	kn = nx2_key_bytes(NX2K_BACKSPACE, 0, NX2_LAYOUT_DE, 0, k);
	CHECK(kn == 1 && k[0] == 0x7f, "backspace");

	/* on-screen keyboard: row 2 col 1 = 'a'; Strg then 'c' = ^C */
	struct nx2_osk o;
	nx2_osk_init(&o);
	nx2_osk_layout(&o, 1280, 720);
	int r = nx2_osk_press(&o, 0, k);
	CHECK(r == 1 && k[0] == 'a', "osk a");
	o.col = 0;   /* Ctrl */
	CHECK(nx2_osk_press(&o, 0, k) == 0 && o.ctrl, "osk ctrl");
	o.row = 3; o.col = 4;   /* c */
	r = nx2_osk_press(&o, 0, k);
	CHECK(r == 1 && k[0] == 3 && !o.ctrl, "osk ctrl-c %d %d", r, k[0]);
	nx2_osk_move(&o, 0, 1);   /* down to the bottom row keeps the column roughly */
	CHECK(o.row == 4, "osk move");

	o.row = 1; o.col = 6;
	CHECK(nx2_osk_press(&o, 0, k) == 1 && k[0] == 'y', "US Y");
	o.row = 3; o.col = 2;
	CHECK(nx2_osk_press(&o, 0, k) == 1 && k[0] == 'z', "US Z");
	o.row = 0; o.col = 2; o.shift = 1;
	CHECK(nx2_osk_press(&o, 0, k) == 1 && k[0] == '@', "US Shift+2");

	/* drawing does not write outside the canvas */
	static uint32_t px[300 * 120 + 64];
	for (int i = 0; i < 64; i++) px[300 * 120 + i] = 0xdeadbeef;
	struct nx2_canvas cv = { px, 300, 300, 120 };
	nx2_render_vt(&cv, &nx2_font_12x22, &vt, 250, 100, 1);
	int intact = 1;
	for (int i = 0; i < 64; i++) intact &= px[300 * 120 + i] == 0xdeadbeef;
	CHECK(intact, "render clipping");

	printf("test_vt: %d of %d passed\n", n - fails, n);
	nx2vt_free(&vt);
	return fails ? 1 : 0;
}
