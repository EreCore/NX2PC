/* SPDX-License-Identifier: GPL-2.0-or-later
 * Address-space allocator for the two windows every process shares:
 *   data window   (Horizon alias region: svcMapPhysicalMemory, RW/R/none)
 *   image window  (Horizon code region: RO image mappings, and address
 *                  reservations that may later hold an image; up to two
 *                  more parts elsewhere hold huge reservations only)
 * Free ranges per window in a sorted array; first fit with alignment and an
 * optional "offset below alignment" for ld.so's reservation pattern. */
#include <stdlib.h>
#include <string.h>
#include "va.h"
#include "nx2diag.h"
#include "nx2host.h"
#include "../sync/sync.h"

#define MAXR 8192
struct win { uint64_t lo, hi; uint64_t s[MAXR], e[MAXR]; int n; uint64_t used; };
enum { PARTS = 2, WINDOWS = 4 };   /* W[PARTS...]: the image window's parts for huge reservations */
static struct win W[WINDOWS];
static struct nx2_mutex lock;

static void window(struct win *w, uint64_t lo, uint64_t hi)
{
	w->lo = w->s[0] = lo;
	w->hi = w->e[0] = hi;
	w->n = hi > lo;
	w->used = 0;
}

void nx2_va_init(uint64_t data_lo, uint64_t data_hi, uint64_t image_lo, uint64_t image_hi)
{
	nx2_mutex_init(&lock, 0);
	window(&W[NX2_VA_DATA], data_lo, data_hi);
	window(&W[NX2_VA_IMAGE], image_lo, image_hi);
	for (int i = PARTS; i < WINDOWS; i++)
		window(&W[i], nx2h_info()->huge_lo[i - PARTS], nx2h_info()->huge_hi[i - PARTS]);
}

int nx2_va_window_of(uint64_t addr)
{
	for (int w = 0; w < WINDOWS; w++)
		if (addr >= W[w].lo && addr < W[w].hi)
			return w < PARTS ? w : NX2_VA_IMAGE;
	return -1;
}

/* what holds a: the window or one of its parts */
static struct win *part(int win, uint64_t a)
{
	for (int i = PARTS; win == NX2_VA_IMAGE && i < WINDOWS; i++)
		if (a >= W[i].lo && a < W[i].hi)
			return &W[i];
	return &W[win];
}

static void remove_at(struct win *w, int i)
{
	memmove(&w->s[i], &w->s[i + 1], (size_t)(w->n - i - 1) * sizeof(uint64_t));
	memmove(&w->e[i], &w->e[i + 1], (size_t)(w->n - i - 1) * sizeof(uint64_t));
	w->n--;
}

static int insert_at(struct win *w, int i, uint64_t s, uint64_t e)
{
	if (w->n >= MAXR)
		return -1;
	memmove(&w->s[i + 1], &w->s[i], (size_t)(w->n - i) * sizeof(uint64_t));
	memmove(&w->e[i + 1], &w->e[i], (size_t)(w->n - i) * sizeof(uint64_t));
	w->s[i] = s;
	w->e[i] = e;
	w->n++;
	return 0;
}

/* take [a, a+len) out of free range i */
static int carve(struct win *w, int i, uint64_t a, uint64_t len)
{
	uint64_t s = w->s[i], e = w->e[i];
	if (a == s && a + len == e)
		remove_at(w, i);
	else if (a == s)
		w->s[i] = a + len;
	else if (a + len == e)
		w->e[i] = a;
	else {
		w->e[i] = a;
		if (insert_at(w, i + 1, a + len, e) < 0) {
			w->e[i] = e;
			return -1;
		}
	}
	w->used += len;
	return 0;
}

static uint64_t take(struct win *w, uint64_t len, uint64_t align, uint64_t below)
{
	for (int i = 0; i < w->n; i++) {
		uint64_t a = ((w->s[i] + below + align - 1) & ~(align - 1)) - below;
		if (a < w->s[i])
			a += align;
		if (a + len <= w->e[i] && a + len > a)
			return carve(w, i, a, len) < 0 ? 0 : a;
	}
	return 0;
}

uint64_t nx2_va_alloc(int win, uint64_t len, uint64_t align, uint64_t below)
{
	uint64_t a = 0;
	nx2_mutex_lock(&lock);
	for (int i = PARTS; win == NX2_VA_IMAGE && len >= NX2_VA_HUGE && i < WINDOWS && !a; i++)
		a = take(&W[i], len, align, below);
	if (!a)
		a = take(&W[win], len, align, below);
	nx2_mutex_unlock(&lock);
	if (!a)
		NX2_LOGE(MEM, 3001, "no %s address range of %llu KiB (align %llu)", win ? "image" : "data",
			 (unsigned long long)(len >> 10), (unsigned long long)align);
	return a;
}

/* First free interval whose start is >= a. */
static int lower_bound(const struct win *w, uint64_t a)
{
	int lo = 0, hi = w->n;
	while (lo < hi) {
		int mid = lo + (hi - lo) / 2;
		if (w->s[mid] < a)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

uint64_t nx2_va_near(int win, uint64_t a, uint64_t len)
{
	struct win *w = part(win, a);
	uint64_t best = 0, dist = UINT64_MAX;
	int at = -1;
	nx2_mutex_lock(&lock);
	for (int i = 0; i < w->n; i++) {
		if (w->e[i] - w->s[i] < len)
			continue;
		uint64_t last = w->e[i] - len, c = a < w->s[i] ? w->s[i] : a > last ? last : a;
		uint64_t d = c < a ? a - c : c - a;
		if (d < dist) {
			dist = d;
			best = c;
			at = i;
		}
	}
	if (at >= 0 && carve(w, at, best, len) < 0)
		best = 0;
	nx2_mutex_unlock(&lock);
	return best;
}

int nx2_va_claim(int win, uint64_t a, uint64_t len)
{
	struct win *w = part(win, a);
	int rc = -1;
	nx2_mutex_lock(&lock);
	int i = lower_bound(w, a);
	if (i == w->n || w->s[i] != a)
		i--;
	if (i >= 0 && len && a < w->e[i] && len <= w->e[i] - a)
		rc = carve(w, i, a, len);
	nx2_mutex_unlock(&lock);
	return rc;
}

void nx2_va_free(int win, uint64_t a, uint64_t len)
{
	struct win *w = part(win, a);
	nx2_mutex_lock(&lock);
	int i = lower_bound(w, a);
	if (!len || a < w->lo || a >= w->hi || len > w->hi - a ||
	    (i && w->e[i - 1] > a) || (i < w->n && w->s[i] < a + len)) {
		nx2_mutex_unlock(&lock);
		NX2_LOGE(MEM, 3003, "invalid or overlapping VA release %#llx+%llu",
			 (unsigned long long)a, (unsigned long long)len);
		return;
	}
	/* merge with neighbours */
	int merged = 0;
	if (i > 0 && w->e[i - 1] == a) {
		w->e[i - 1] += len;
		merged = 1;
		if (i < w->n && w->s[i] == a + len) {
			w->e[i - 1] = w->e[i];
			remove_at(w, i);
		}
	} else if (i < w->n && w->s[i] == a + len) {
		w->s[i] = a;
		merged = 1;
	}
	if (!merged && insert_at(w, i, a, a + len) < 0)
		NX2_LOGW(MEM, 3002, "address allocator full, %llu KiB lost", (unsigned long long)(len >> 10));
	w->used -= len;
	nx2_mutex_unlock(&lock);
}

void nx2_va_stats(int win, uint64_t *used, int *fragments)
{
	nx2_mutex_lock(&lock);
	*used = W[win].used;
	*fragments = W[win].n;
	for (int i = PARTS; win == NX2_VA_IMAGE && i < WINDOWS; i++) {
		*used += W[i].used;
		*fragments += W[i].n > 1 ? W[i].n - 1 : 0;
	}
	nx2_mutex_unlock(&lock);
}
