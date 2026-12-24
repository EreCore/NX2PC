/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2_KBD_PRESENCE_H
#define NX2_KBD_PRESENCE_H
#include <stdint.h>

/* Is somebody typing on a USB keyboard? While one is in use the desktop's
 * on-screen keyboard stays away (/run/nx2linux/usb-kbd, tools/nx2osk).
 *
 * Horizon does not tell a game whether a keyboard is attached: usb:hs is
 * closed to it (0xf601), and HidKeyboardState counts samples without one.
 * Its modifier word is no sign either, it also holds the lock lights. In
 * every session with a desktop on the console (28 to 73) that word alone
 * reported a keyboard 15 ms after the start, not one key was ever pressed,
 * and so no text field ever brought up the on-screen keyboard. Only a key
 * that changes proves a keyboard (Shift and Ctrl are keys as well).
 *
 * Nor does anything tell that it was unplugged: after ten minutes without
 * a key the on-screen keyboard may come back, and the next key hides it. */
#define NX2_KBD_IDLE_NS (600ULL * 1000000000ULL)

struct nx2_kbd_presence {
	int present;
	uint64_t last_key;
};

static inline int nx2_kbd_update(struct nx2_kbd_presence *k, unsigned changed_keys, uint64_t now)
{
	if (changed_keys) {
		k->present = 1;
		k->last_key = now;
	} else if (k->present && now - k->last_key > NX2_KBD_IDLE_NS) {
		k->present = 0;
	}
	return k->present;
}
#endif
