/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <stdint.h>

/* Time only the independent watch thread's 200 ms sleep. Long frames,
 * message handling or a guest stuck in a syscall must not count as sleep. */
static inline int nx2_resume_gap(uint64_t before, uint64_t after)
{
	return after > before && after - before >= 2000000000ULL;
}
