/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../horizon/boot_mouse.h"
int main(void)
{
	struct nx2_mouse_packet p;
	const uint8_t sample[] = { 0x85, 0x81, 127, 0xff };
	if (!nx2_mouse_decode(sample, 2, &p) || !nx2_mouse_decode(sample, 65, &p))
		return 1;
	if (nx2_mouse_decode(sample, 3, &p) || p.buttons != 5 || p.dx != -127 || p.dy != 127 || p.wheel)
		return 2;
	return nx2_mouse_decode(sample, 4, &p) || p.wheel != -1;
}
