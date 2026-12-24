/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../buttons.h"
#define CHECK(c) do { if (!(c)) return __LINE__; } while (0)
int main(void)
{
	struct nx2_buttons s = {0};
	CHECK(nx2_buttons_set(&s, NX2_PAD, 1) == 1);
	CHECK(nx2_buttons_set(&s, NX2_TOUCH, 1) == 1);
	CHECK(nx2_buttons_set(&s, NX2_PAD, 0) == 1);
	CHECK(nx2_buttons_set(&s, NX2_MOUSE, 6) == 7);
	CHECK(nx2_buttons_set(&s, NX2_MOUSE, 0) == 1);
	/* the bridge holds a button while the idle mouse reports none */
	CHECK(nx2_buttons_set(&s, NX2_REMOTE, 2) == 3);
	CHECK(nx2_buttons_set(&s, NX2_MOUSE, 0) == 3);
	CHECK(nx2_buttons_set(&s, NX2_REMOTE, 0) == 1);
	nx2_buttons_cancel(&s);
	CHECK(nx2_buttons_set(&s, NX2_PAD, 1) == 0);
	CHECK(nx2_buttons_set(&s, NX2_TOUCH, 1) == 0);
	CHECK(nx2_buttons_set(&s, NX2_PAD, 0) == 0);
	CHECK(nx2_buttons_set(&s, NX2_PAD, 1) == 1);
	CHECK(nx2_buttons_set(&s, NX2_PAD, 0) == 0);
	return 0;
}
