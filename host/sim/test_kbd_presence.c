/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../horizon/kbd_presence.h"
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define S 1000000000ULL

int main(void)
{
	struct nx2_kbd_presence k = { 0 };
	/* the console without a keyboard: samples come, no key ever changes */
	for (uint64_t t = 5 * S; t < 4000 * S; t += S)
		CHECK(!nx2_kbd_update(&k, 0, t));
	/* one key is enough, and it stays while somebody types now and then */
	CHECK(nx2_kbd_update(&k, 1, 4000 * S));
	for (uint64_t t = 4001 * S; t < 6000 * S; t += S)
		CHECK(nx2_kbd_update(&k, t % (500 * S) == 0, t));
	/* unplugged: gone after ten minutes, back with the next key */
	uint64_t last = 5500 * S;
	CHECK(k.last_key == last);
	CHECK(nx2_kbd_update(&k, 0, last + NX2_KBD_IDLE_NS));
	CHECK(!nx2_kbd_update(&k, 0, last + NX2_KBD_IDLE_NS + 1));
	CHECK(!nx2_kbd_update(&k, 0, last + NX2_KBD_IDLE_NS + 2 * S));
	CHECK(nx2_kbd_update(&k, 2, last + NX2_KBD_IDLE_NS + 3 * S));
	return 0;
}
