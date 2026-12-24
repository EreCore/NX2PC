/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "keys.h"

#include <string.h>

/* per usage 4..56 and 100: normal, shift, AltGr */
struct km { unsigned short n, s, g; };

static const struct km de[] = {
	[4] = { 'a', 'A', 0 }, [5] = { 'b', 'B', 0 }, [6] = { 'c', 'C', 0 }, [7] = { 'd', 'D', 0 },
	[8] = { 'e', 'E', 0x20ac }, [9] = { 'f', 'F', 0 }, [10] = { 'g', 'G', 0 }, [11] = { 'h', 'H', 0 },
	[12] = { 'i', 'I', 0 }, [13] = { 'j', 'J', 0 }, [14] = { 'k', 'K', 0 }, [15] = { 'l', 'L', 0 },
	[16] = { 'm', 'M', 0xb5 }, [17] = { 'n', 'N', 0 }, [18] = { 'o', 'O', 0 }, [19] = { 'p', 'P', 0 },
	[20] = { 'q', 'Q', '@' }, [21] = { 'r', 'R', 0 }, [22] = { 's', 'S', 0 }, [23] = { 't', 'T', 0 },
	[24] = { 'u', 'U', 0 }, [25] = { 'v', 'V', 0 }, [26] = { 'w', 'W', 0 }, [27] = { 'x', 'X', 0 },
	[28] = { 'z', 'Z', 0 }, [29] = { 'y', 'Y', 0 },   /* QWERTZ: Y and Z swapped */
	[30] = { '1', '!', 0 }, [31] = { '2', '"', 0xb2 }, [32] = { '3', 0xa7, 0xb3 }, [33] = { '4', '$', 0 },
	[34] = { '5', '%', 0 }, [35] = { '6', '&', 0 }, [36] = { '7', '/', '{' }, [37] = { '8', '(', '[' },
	[38] = { '9', ')', ']' }, [39] = { '0', '=', '}' },
	[44] = { ' ', ' ', ' ' }, [45] = { 0xdf, '?', '\\' }, [46] = { 0xb4, '`', 0 }, [47] = { 0xfc, 0xdc, 0 },
	[48] = { '+', '*', '~' }, [49] = { '#', '\'', 0 }, [50] = { '#', '\'', 0 }, [51] = { 0xf6, 0xd6, 0 },
	[52] = { 0xe4, 0xc4, 0 }, [53] = { '^', 0xb0, 0 }, [54] = { ',', ';', 0 }, [55] = { '.', ':', 0 },
	[56] = { '-', '_', 0 }, [100] = { '<', '>', '|' },
};

static const struct km us[] = {
	[4] = { 'a', 'A', 0 }, [5] = { 'b', 'B', 0 }, [6] = { 'c', 'C', 0 }, [7] = { 'd', 'D', 0 },
	[8] = { 'e', 'E', 0 }, [9] = { 'f', 'F', 0 }, [10] = { 'g', 'G', 0 }, [11] = { 'h', 'H', 0 },
	[12] = { 'i', 'I', 0 }, [13] = { 'j', 'J', 0 }, [14] = { 'k', 'K', 0 }, [15] = { 'l', 'L', 0 },
	[16] = { 'm', 'M', 0 }, [17] = { 'n', 'N', 0 }, [18] = { 'o', 'O', 0 }, [19] = { 'p', 'P', 0 },
	[20] = { 'q', 'Q', 0 }, [21] = { 'r', 'R', 0 }, [22] = { 's', 'S', 0 }, [23] = { 't', 'T', 0 },
	[24] = { 'u', 'U', 0 }, [25] = { 'v', 'V', 0 }, [26] = { 'w', 'W', 0 }, [27] = { 'x', 'X', 0 },
	[28] = { 'y', 'Y', 0 }, [29] = { 'z', 'Z', 0 },
	[30] = { '1', '!', 0 }, [31] = { '2', '@', 0 }, [32] = { '3', '#', 0 }, [33] = { '4', '$', 0 },
	[34] = { '5', '%', 0 }, [35] = { '6', '^', 0 }, [36] = { '7', '&', 0 }, [37] = { '8', '*', 0 },
	[38] = { '9', '(', 0 }, [39] = { '0', ')', 0 },
	[44] = { ' ', ' ', 0 }, [45] = { '-', '_', 0 }, [46] = { '=', '+', 0 }, [47] = { '[', '{', 0 },
	[48] = { ']', '}', 0 }, [49] = { '\\', '|', 0 }, [50] = { '\\', '|', 0 }, [51] = { ';', ':', 0 },
	[52] = { '\'', '"', 0 }, [53] = { '`', '~', 0 }, [54] = { ',', '<', 0 }, [55] = { '.', '>', 0 },
	[56] = { '/', '?', 0 }, [100] = { '\\', '|', 0 },
};

static size_t put(char *out, const char *s)
{
	size_t n = strlen(s);
	memcpy(out, s, n);
	return n;
}

size_t nx2_char_bytes(unsigned cp, int mods, char *out)
{
	size_t n = 0;
	if (mods & NX2KM_ALT)
		out[n++] = 0x1b;
	if ((mods & NX2KM_CTRL) && cp < 0x80) {
		if (cp >= 'a' && cp <= 'z')
			cp -= 0x20;
		if (cp >= '@' && cp <= '_')
			cp -= '@';
		else if (cp == ' ' || cp == '2')
			cp = 0;
		else if (cp == '?' || cp == '8')
			cp = 0x7f;
		else if (cp >= '3' && cp <= '7')
			cp = cp - '3' + 0x1b;   /* xterm: Ctrl-3..7 = ESC, FS, GS, RS, US */
	}
	if (cp < 0x80) {
		out[n++] = (char)cp;
	} else if (cp < 0x800) {
		out[n++] = (char)(0xc0 | cp >> 6);
		out[n++] = (char)(0x80 | (cp & 0x3f));
	} else {
		out[n++] = (char)(0xe0 | cp >> 12);
		out[n++] = (char)(0x80 | ((cp >> 6) & 0x3f));
		out[n++] = (char)(0x80 | (cp & 0x3f));
	}
	return n;
}

static int xmod(int mods)   /* xterm's modifier parameter, 1 = none */
{
	return 1 + ((mods & NX2KM_SHIFT) ? 1 : 0) + ((mods & NX2KM_ALT) ? 2 : 0) + ((mods & NX2KM_CTRL) ? 4 : 0);
}

size_t nx2_key_bytes(int usage, int mods, int layout, int app_cursor, char *out)
{
	static const char cur[] = "CDBA";   /* right, left, down, up */
	int m = xmod(mods & ~NX2KM_ALTGR);
	if (usage >= NX2K_RIGHT && usage <= NX2K_UP) {
		char f = cur[usage - NX2K_RIGHT];
		if (m > 1) {
			out[0] = 0x1b; out[1] = '['; out[2] = '1'; out[3] = ';'; out[4] = (char)('0' + m); out[5] = f;
			return 6;
		}
		out[0] = 0x1b; out[1] = app_cursor ? 'O' : '['; out[2] = f;
		return 3;
	}
	switch (usage) {
	case NX2K_ENTER: case NX2K_KP_ENTER: return nx2_char_bytes('\r', mods & NX2KM_ALT, out);
	case NX2K_ESC: return put(out, "\x1b");
	case NX2K_BACKSPACE: return nx2_char_bytes((mods & NX2KM_CTRL) ? 0x08 : 0x7f, mods & NX2KM_ALT, out);
	case NX2K_TAB: return (mods & NX2KM_SHIFT) ? put(out, "\x1b[Z") : put(out, "\t");
	case NX2K_HOME: return m > 1 ? (size_t)(out[0] = 0x1b, out[1] = '[', out[2] = '1', out[3] = ';', out[4] = (char)('0' + m), out[5] = 'H', 6)
				     : put(out, app_cursor ? "\x1bOH" : "\x1b[H");
	case NX2K_END: return m > 1 ? (size_t)(out[0] = 0x1b, out[1] = '[', out[2] = '1', out[3] = ';', out[4] = (char)('0' + m), out[5] = 'F', 6)
				    : put(out, app_cursor ? "\x1bOF" : "\x1b[F");
	case NX2K_INSERT: return put(out, "\x1b[2~");
	case NX2K_DELETE: return put(out, "\x1b[3~");
	case NX2K_PAGEUP: return put(out, "\x1b[5~");
	case NX2K_PAGEDOWN: return put(out, "\x1b[6~");
	default: break;
	}
	if (usage >= NX2K_F1 && usage <= NX2K_F12) {
		static const char *const fk[12] = { "\x1bOP", "\x1bOQ", "\x1bOR", "\x1bOS", "\x1b[15~", "\x1b[17~",
						    "\x1b[18~", "\x1b[19~", "\x1b[20~", "\x1b[21~", "\x1b[23~", "\x1b[24~" };
		return put(out, fk[usage - NX2K_F1]);
	}
	/* keypad digits and operators (NumLock assumed on) */
	if (usage >= 84 && usage <= 99) {
		static const char kp[] = "/*-+\n1234567890.";
		char ch = kp[usage - 84];
		return ch == '\n' ? put(out, "\r") : nx2_char_bytes((unsigned)ch, mods, out);
	}
	const struct km *t = layout == NX2_LAYOUT_US ? us : de;
	size_t tn = layout == NX2_LAYOUT_US ? sizeof(us) / sizeof(us[0]) : sizeof(de) / sizeof(de[0]);
	if (usage < 0 || (size_t)usage >= tn || !t[usage].n)
		return 0;
	unsigned cp;
	int shift = !!(mods & NX2KM_SHIFT);
	if (mods & NX2KM_ALTGR) {
		cp = t[usage].g;
		if (!cp)
			return 0;
	} else {
		if ((mods & NX2KM_CAPS) && ((usage >= NX2K_A && usage <= NX2K_Z) || t[usage].n == 0xe4 ||
					      t[usage].n == 0xf6 || t[usage].n == 0xfc))
			shift = !shift;
		cp = shift ? t[usage].s : t[usage].n;
	}
	return nx2_char_bytes(cp, mods & (NX2KM_CTRL | NX2KM_ALT), out);
}
