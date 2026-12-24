/* SPDX-License-Identifier: GPL-2.0-or-later
 * Key events (USB HID usage codes, as libnx HidKeyboardKey) to the bytes a
 * terminal sends: xterm sequences for cursor/function keys, German or US
 * layout for characters. Controller and on-screen keyboard use the same codes.
 */
#ifndef NX2_KEYS_H
#define NX2_KEYS_H
#include <stddef.h>

enum { NX2KM_SHIFT = 1, NX2KM_CTRL = 2, NX2KM_ALT = 4, NX2KM_ALTGR = 8, NX2KM_CAPS = 16 };
enum { NX2_LAYOUT_DE = 0, NX2_LAYOUT_US = 1 };

/* HID usages used directly */
enum {
	NX2K_A = 4, NX2K_Z = 29, NX2K_1 = 30, NX2K_0 = 39, NX2K_ENTER = 40, NX2K_ESC = 41, NX2K_BACKSPACE = 42,
	NX2K_TAB = 43, NX2K_SPACE = 44, NX2K_F1 = 58, NX2K_F12 = 69, NX2K_INSERT = 73, NX2K_HOME = 74,
	NX2K_PAGEUP = 75, NX2K_DELETE = 76, NX2K_END = 77, NX2K_PAGEDOWN = 78, NX2K_RIGHT = 79, NX2K_LEFT = 80,
	NX2K_DOWN = 81, NX2K_UP = 82, NX2K_KP_ENTER = 88,
};

/* bytes for a key press into out (at least 16 bytes); returns the count,
 * 0 for keys that send nothing (modifiers, unknown) */
size_t nx2_key_bytes(int usage, int mods, int layout, int app_cursor, char *out);
/* a Unicode code point as UTF-8 (with Alt: ESC prefix, Ctrl: control char) */
size_t nx2_char_bytes(unsigned cp, int mods, char *out);
#endif
