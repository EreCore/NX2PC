/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2_BUTTONS_H
#define NX2_BUTTONS_H
/* Three physical sources and the development bridge share one uinput pointer. Ignore held buttons after
 * an overlay transition until each source has reported a release. */
enum nx2_source { NX2_PAD, NX2_MOUSE, NX2_TOUCH, NX2_REMOTE, NX2_SOURCES };
struct nx2_buttons { unsigned held[NX2_SOURCES], blocked[NX2_SOURCES], sent; };

static inline unsigned nx2_buttons_set(struct nx2_buttons *s, enum nx2_source src, unsigned raw)
{
	s->blocked[src] &= raw;
	s->held[src] = raw & ~s->blocked[src] & 7;
	unsigned all = 0;
	for (int i = 0; i < NX2_SOURCES; i++)
		all |= s->held[i];
	return all;
}

static inline void nx2_buttons_cancel(struct nx2_buttons *s)
{
	for (int i = 0; i < NX2_SOURCES; i++) {
		s->held[i] = 0;
		s->blocked[i] = 7;
	}
}
#endif
