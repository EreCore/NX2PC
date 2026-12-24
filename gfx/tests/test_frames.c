/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdlib.h>
#include <string.h>
#include "frames.h"
#include "../frame_pacing.h"

static struct frame_window w = { .start = 10000000, .end = 90000000 };

static int contains(const char *text)
{
	char *s = NULL;
	size_t n = 0;
	FILE *f = open_memstream(&s, &n);
	if (!f)
		return 0;
	frame_summary(&w, f);
	fclose(f);
	int ok = strstr(s, text) != NULL;
	if (!ok)
		fprintf(stderr, "%s missing in %s\n", text, s);
	free(s);
	return ok;
}

static int pacing(void)
{
	uint64_t next = 0, now = 1000000000;
	if (nx2_blit_wait(&next, now, 0) != 2000000 || next)
		return 0;
	/* A 1.75 ms swap and 50 us scheduler latency on each input poll. */
	for (int i = 0; i < 601; i++) {
		for (int poll = 0; ; poll++) {
			uint64_t wait = nx2_blit_wait(&next, now, 1);
			if (!wait)
				break;
			if (wait > 2000000 || now + wait > next || poll >= 10)
				return 0;
			now += wait + 50000;
		}
		uint64_t expected = 1000000000ULL + i * 16666667ULL;
		if (now < expected || now > expected + 50000)
			return 0;
		now += 1750000;
	}
	now += 10000000000ULL;
	return nx2_blit_wait(&next, now, 0) == 2000000 &&
	       !nx2_blit_wait(&next, now, 1) && next == now + 16666667 &&
	       nx2_blit_wait(&next, now, 1) == 2000000;
}

int main(void)
{
	if (!pacing()) {
		fprintf(stderr, "display pacing drift or invalid wait\n");
		return 1;
	}
	frame_add(&w, 9999999);
	frame_add(&w, 10000000);
	frame_add(&w, 10000000);
	if (!contains("\"flips\":1") || !contains("\"fps\":null"))
		return 1;
	frame_add(&w, 20000000);
	frame_add(&w, 40000000);
	frame_add(&w, 80000000);
	frame_add(&w, 90000000);
	return !(contains("\"window_fps\":50.000000") &&
		 contains("\"fps\":{\"min\":25.000000,\"avg\":42.857143,\"p95\":100.000000,\"max\":100.000000}") &&
		 contains("\"frame_ms\":{\"min\":10.000000,\"avg\":23.333333,\"p95\":40.000000,\"max\":40.000000}"));
}
