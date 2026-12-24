/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "frames.h"
#include <inttypes.h>
#include <stdlib.h>

#define CAPACITY(w) (sizeof((w)->delta) / sizeof((w)->delta[0]))

void frame_add(struct frame_window *w, uint64_t ns)
{
	if (ns < w->start || ns >= w->end || ns <= w->last)
		return;
	if (!w->flips)
		w->first = ns;
	else if (w->flips <= CAPACITY(w))
		w->delta[w->flips - 1] = ns - w->last;
	w->last = ns;
	w->flips++;
}

static int cmp_ns(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return (x > y) - (x < y);
}

/* Nearest-rank p95. FPS reverses the order of the frame intervals.
 * window_fps includes leading/trailing idle time, fps.avg covers the
 * intervals between the first and last observed flip. */
void frame_summary(struct frame_window *w, FILE *out)
{
	uint64_t n = w->flips ? w->flips - 1 : 0;
	uint64_t duration = w->end > w->start ? w->end - w->start : 0;
	fprintf(out, "\"window_ms\":%.3f,\"flips\":%" PRIu64 ",\"intervals\":%" PRIu64
		",\"window_fps\":%.6f,\"overflow\":%s,", duration / 1e6, w->flips, n,
		duration ? w->flips * 1e9 / duration : 0, n > CAPACITY(w) ? "true" : "false");
	if (!n || n > CAPACITY(w)) {
		fputs("\"fps\":null,\"frame_ms\":null", out);
		return;
	}
	qsort(w->delta, n, sizeof(*w->delta), cmp_ns);
	size_t rank = (95 * n + 99) / 100;
	double avg = (double)(w->last - w->first) / n;
	fprintf(out, "\"fps\":{\"min\":%.6f,\"avg\":%.6f,\"p95\":%.6f,\"max\":%.6f},"
		"\"frame_ms\":{\"min\":%.6f,\"avg\":%.6f,\"p95\":%.6f,\"max\":%.6f}",
		1e9 / w->delta[n - 1], 1e9 / avg, 1e9 / w->delta[n - rank], 1e9 / w->delta[0],
		w->delta[0] / 1e6, avg / 1e6, w->delta[rank - 1] / 1e6, w->delta[n - 1] / 1e6);
}
