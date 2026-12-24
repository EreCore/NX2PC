/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2vt - terminal emulator core (xterm subset, as TERM=xterm-256color is
 * used by ncurses/readline): UTF-8, CSI/OSC/ESC parsing, scroll regions,
 * alternate screen, 16/256/true colours, scrollback. No libnx: the same code
 * runs in the sandbox tests and on the console.
 */
#ifndef NX2_VT_H
#define NX2_VT_H
#include <stddef.h>
#include <stdint.h>

/* colours: 0..255 palette, NX2VT_DEFAULT, or NX2VT_RGB(r,g,b) */
#define NX2VT_DEFAULT 0x100u
#define NX2VT_RGB(r, g, b) (0x1000000u | ((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b))

enum {
	NX2VT_BOLD = 1, NX2VT_DIM = 2, NX2VT_ITALIC = 4, NX2VT_UNDERLINE = 8, NX2VT_BLINK = 16,
	NX2VT_REVERSE = 32, NX2VT_HIDDEN = 64, NX2VT_STRIKE = 128,
};

struct nx2vt_cell {
	uint32_t ch;
	uint32_t fg, bg;
	uint16_t attr;
};

struct nx2vt_cursor {
	int x, y;
	uint32_t fg, bg;
	uint16_t attr;
	int origin, wrapnext;
	int g[2], gl;   /* charsets: 0 = ASCII, 1 = DEC line drawing */
};

typedef void (*nx2vt_reply_fn)(void *ctx, const char *data, size_t len);

struct nx2vt {
	int cols, rows;
	struct nx2vt_cell *screen;      /* the active screen (main or alt) */
	struct nx2vt_cell *main, *alt;
	int alt_active;
	/* scrollback of the main screen: a ring of sb_cap lines */
	struct nx2vt_cell *sb;
	int sb_cap, sb_len, sb_head;   /* sb_head: index of the oldest line */
	int view;                       /* lines scrolled back in the view (0: live) */

	struct nx2vt_cursor c, saved_main, saved_alt;
	int top, bot;                   /* scroll region, inclusive */
	int autowrap, insert, lnm, app_cursor, app_keypad, cursor_visible, bracketed_paste, reverse_video;
	unsigned char *tabs;

	/* parser */
	int state;
	int params[16], nparams, have_param;
	char priv, inter;
	char osc[256]; int osc_len;
	uint32_t u8_cp; int u8_need;
	uint32_t last_ch;               /* for REP */

	char title[128];
	nx2vt_reply_fn reply; void *reply_ctx;
	unsigned changes;               /* bumped on every change (render when it moves) */
	uint64_t bells;
};

int nx2vt_init(struct nx2vt *vt, int cols, int rows, int scrollback);
void nx2vt_free(struct nx2vt *vt);
void nx2vt_set_reply(struct nx2vt *vt, nx2vt_reply_fn fn, void *ctx);
void nx2vt_write(struct nx2vt *vt, const char *data, size_t len);
void nx2vt_reset(struct nx2vt *vt);
/* scroll the view through the scrollback: + older, - newer; returns the view */
int nx2vt_scroll_view(struct nx2vt *vt, int lines);
/* the cell shown at (x, y) of the view (scrollback lines when scrolled) */
const struct nx2vt_cell *nx2vt_view_cell(const struct nx2vt *vt, int x, int y);
/* row y of the view as UTF-8 text without trailing blanks (tests, logs) */
size_t nx2vt_row_text(const struct nx2vt *vt, int y, char *out, size_t size);
/* the 256-colour palette as 0xRRGGBB */
uint32_t nx2vt_palette(int index);

#endif
