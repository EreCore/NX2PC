/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2_FRAMES_H
#define NX2_FRAMES_H
#include <stdio.h>
#include <stdint.h>

/* Bounded storage. Report overflow and suppress quantiles on partial data. */
struct frame_window {
	uint64_t start, end, first, last, flips;
	uint64_t delta[65536];
};
void frame_add(struct frame_window *w, uint64_t ns);
void frame_summary(struct frame_window *w, FILE *out);
#endif
