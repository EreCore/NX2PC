/* SPDX-License-Identifier: GPL-2.0-or-later
 * One large block of memory, handed out in pages.
 *
 * The console's allocator (mimalloc in libounce) spreads its 64 KiB pages
 * over the whole heap. A minute of Firefox later no block of 96 MiB was left
 * with 2.3 GiB free (session 54): JavaScript saw "out of memory", and a
 * library of that size could not have been loaded either. Guest memory has a
 * block of its own since: small pieces come from the bottom (best fit),
 * pieces from 1 MiB on from the top, and a freed piece joins its neighbours.
 *
 * Not locked: the caller does that.
 */
#ifndef NX2_EXTENTS_H
#define NX2_EXTENTS_H
#include <stdint.h>
#include <string.h>
#include "holds.h"

#define NX2_EXTENTS_MAX 16384
#define NX2_EXTENTS_LARGE (1ULL << 20)

struct nx2_extents {
	uint64_t base, len, free;
	int n;   /* free pieces, by address, never adjacent */
	struct { uint64_t a, len; } f[NX2_EXTENTS_MAX];
};

static inline void nx2_extents_init(struct nx2_extents *x, uint64_t base, uint64_t len)
{
	x->base = base;
	x->len = x->free = len;
	x->n = len ? 1 : 0;
	x->f[0].a = base;
	x->f[0].len = len;
}

static inline int nx2_extents_has(const struct nx2_extents *x, uint64_t a)
{
	return a - x->base < x->len;
}

/* Takes [a, a + len) out of free piece i. 0, or -1 when the table is full. */
static inline int nx2_extents_cut(struct nx2_extents *x, int i, uint64_t a, uint64_t len)
{
	uint64_t s = x->f[i].a, e = s + x->f[i].len;
	if (a > s && a + len < e) {
		if (x->n >= NX2_EXTENTS_MAX)
			return -1;
		memmove(&x->f[i + 1], &x->f[i], (size_t)(x->n - i) * sizeof(x->f[0]));
		x->n++;
		x->f[i].len = a - s;
		x->f[i + 1].a = a + len;
		x->f[i + 1].len = e - (a + len);
	} else if (a > s) {
		x->f[i].len = a - s;
	} else if (a + len < e) {
		x->f[i].a = a + len;
		x->f[i].len = e - (a + len);
	} else {
		x->n--;
		memmove(&x->f[i], &x->f[i + 1], (size_t)(x->n - i) * sizeof(x->f[0]));
	}
	x->free -= len;
	return 0;
}

/* len bytes at a multiple of align (a power of two); 0 when there is none. */
static inline uint64_t nx2_extents_pick(struct nx2_extents *x, uint64_t len, uint64_t align,
					const struct nx2h_hold *holds, int pid)
{
	if (!len || len > x->free)
		return 0;
	int high = len >= NX2_EXTENTS_LARGE;
	int best_i = -1;
	uint64_t best_a = 0;
	uint64_t best_len = UINT64_MAX;
	for (int j = 0; j < x->n; j++) {
		int i = high ? x->n - 1 - j : j;
		uint64_t flen = x->f[i].len;
		if (flen < len || flen >= best_len)
			continue;
		uint64_t s = x->f[i].a;
		uint64_t a = nx2_place(holds, pid, s, s + flen, len, align, high);
		if (!a || (x->n >= NX2_EXTENTS_MAX && a > s && a + len < s + flen))
			continue;
		best_i = i;
		best_a = a;
		best_len = flen;
		if (best_len == len)
			break;
	}
	if (best_i < 0)
		return 0;
	return nx2_extents_cut(x, best_i, best_a, len) ? 0 : best_a;
}

static inline uint64_t nx2_extents_take(struct nx2_extents *x, uint64_t len, uint64_t align)
{
	return nx2_extents_pick(x, len, align, NULL, 0);
}

static inline int nx2_extents_claim(struct nx2_extents *x, uint64_t a, uint64_t len)
{
	for (int i = 0; i < x->n && x->f[i].a <= a; i++) {
		uint64_t offset = a - x->f[i].a;
		if (offset < x->f[i].len && len && len <= x->f[i].len - offset)
			return nx2_extents_cut(x, i, a, len);
	}
	return -1;
}

/* Gives [a, a + len) back. -1: not from here, free already, or (table full,
 * no neighbour to join) kept as used. */
static inline int nx2_extents_give(struct nx2_extents *x, uint64_t a, uint64_t len)
{
	if (!len || !nx2_extents_has(x, a) || len > x->base + x->len - a)
		return -1;
	int lo = 0, hi = x->n;   /* the first free piece behind a */
	while (lo < hi) {
		int m = (lo + hi) / 2;
		if (x->f[m].a <= a)
			lo = m + 1;
		else
			hi = m;
	}
	int before = lo - 1, after = lo;
	if (before >= 0 && x->f[before].a + x->f[before].len > a)
		return -1;
	if (after < x->n && a + len > x->f[after].a)
		return -1;
	int joins_b = before >= 0 && x->f[before].a + x->f[before].len == a;
	int joins_a = after < x->n && a + len == x->f[after].a;
	if (joins_b && joins_a) {
		x->f[before].len += len + x->f[after].len;
		x->n--;
		memmove(&x->f[after], &x->f[after + 1], (size_t)(x->n - after) * sizeof(x->f[0]));
	} else if (joins_b) {
		x->f[before].len += len;
	} else if (joins_a) {
		x->f[after].a = a;
		x->f[after].len += len;
	} else {
		if (x->n >= NX2_EXTENTS_MAX)
			return -1;
		memmove(&x->f[after + 1], &x->f[after], (size_t)(x->n - after) * sizeof(x->f[0]));
		x->n++;
		x->f[after].a = a;
		x->f[after].len = len;
	}
	x->free += len;
	return 0;
}

static inline uint64_t nx2_extents_largest(const struct nx2_extents *x)
{
	uint64_t m = 0;
	for (int i = 0; i < x->n; i++)
		if (x->f[i].len > m)
			m = x->f[i].len;
	return m;
}
#endif
