/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <stdint.h>
#include <string.h>

/* Page-aligned, non-overlapping fallback for fragmented application heaps.
 * No headers in guest pages. Caller serializes access under the host lock.
 * 192 MiB: LibreWolf's libxul.so needs 183 in one piece. With 96, no browser
 * process started any more once the memory was in pieces, with 1.2 GiB free
 * (Switch 2, 32 tabs): every new tab said that it had crashed. */
#define STAGE_UNIT 65536U
#define STAGE_UNITS 3072U
#define STAGE_BYTES (STAGE_UNIT * STAGE_UNITS)
struct stage_reserve {
	unsigned char *base;
	unsigned char busy[STAGE_UNITS];
	unsigned used;
};

static inline void *stage_take(struct stage_reserve *r, uint64_t len)
{
	if (!r->base || !len || len > STAGE_BYTES)
		return NULL;
	unsigned n = (len + STAGE_UNIT - 1) / STAGE_UNIT;
	if (n > STAGE_UNITS - r->used)
		return NULL;
	unsigned run = 0;
	for (unsigned i = 0; i < STAGE_UNITS; i++) {
		run = r->busy[i] ? 0 : run + 1;
		if (run != n)
			continue;
		unsigned first = i + 1 - n;
		memset(r->busy + first, 1, n);
		r->used += n;
		return r->base + first * STAGE_UNIT;
	}
	return NULL;
}

static inline int stage_return(struct stage_reserve *r, void *p, uint64_t len)
{
	uintptr_t off = (uintptr_t)p - (uintptr_t)r->base;
	if (!r->base || off >= STAGE_BYTES)
		return 0;
	if (!len || len > STAGE_BYTES - off || off % STAGE_UNIT)
		return -1;
	unsigned n = (len + STAGE_UNIT - 1) / STAGE_UNIT;
	unsigned char *slots = r->busy + off / STAGE_UNIT;
	if (memchr(slots, 0, n))
		return -1;
	memset(slots, 0, n);
	r->used -= n;
	return 1;
}
