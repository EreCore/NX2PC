/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <stdint.h>
struct nx2_mouse_packet { int dx, dy, wheel; unsigned buttons; };

static inline int nx2_mouse_decode(const uint8_t *p, unsigned n, struct nx2_mouse_packet *m)
{
	if (!p || n < 3 || n > 64)
		return -1;
	m->buttons = p[0] & 7;
	m->dx = (int8_t)p[1];
	m->dy = (int8_t)p[2];
	m->wheel = n == 4 ? (int8_t)p[3] : 0;
	return 0;
}
#ifdef NX2_SWITCH2
int nx2_boot_mouse_read(struct nx2_mouse_packet *packets, int hid_active);
void nx2_boot_mouse_close(void);
#endif
