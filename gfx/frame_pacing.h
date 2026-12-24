/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2_FRAME_PACING_H
#define NX2_FRAME_PACING_H
#include <stdint.h>

/* Zero means present now. Keep the 2 ms input poll on idle displays.
 * A late poll must not shift every later frame. After a stall or an idle
 * period start a fresh interval instead of trying to catch up. */
static inline uint64_t nx2_blit_wait(uint64_t *next, uint64_t now, int dirty)
{
	const uint64_t poll = 2000000, period = 16666667;
	if (!dirty)
		return poll;
	if (now < *next)
		return *next - now < poll ? *next - now : poll;
	*next = (!*next || now - *next > poll ? now : *next) + period;
	return 0;
}

#endif
