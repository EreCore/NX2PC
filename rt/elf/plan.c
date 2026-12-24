/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Process-wide LRU of immutable, position-independent rewrite plans.
 * Copy out on hit: no LKL or host mapping calls while holding this lock,
 * and eviction never races a loader using a plan. */
#include <stdlib.h>
#include <string.h>
#include <lkl.h>
#include "plan.h"
#include "../sync/sync.h"
#ifdef NX2_SIM
#include "../tests/metrics.h"
#endif

#define PLAN_LIMIT (2U << 20)
struct entry {
	struct entry *prev, *next;
	struct nx2_file_key key;
	uint64_t hash;
	size_t bytes;
	struct nx2_plan plan;
	struct nx2_site sites[];
};

static struct nx2_mutex lock;
static struct entry *first, *last;
static size_t used;

int nx2_file_key(int fd, struct nx2_file_key *key)
{
	struct lkl_stat st;
	if (lkl_sys_fstat(fd, &st) || (st.st_mode & 0170000) != 0100000 || !st.st_ino || st.st_size <= 0)
		return 0;
	extern uint64_t nx2_rewrite_cntfrq;
	*key = (struct nx2_file_key){st.st_dev, st.st_ino, st.st_size, st.lkl_st_mtime, st.st_mtime_nsec,
				     st.lkl_st_ctime, st.st_ctime_nsec, nx2_rewrite_cntfrq};
	return 1;
}

/* Additional change detector for files modified within one timestamp tick.
 * Mix four independent words at a time, including unaligned section starts. */
uint64_t nx2_fingerprint(uint64_t seed, const void *buf, uint64_t len)
{
	const uint8_t *p = buf;
	const uint64_t k = 0x9e3779b185ebca87ULL;
	uint64_t a = seed ^ len, b = k, c = ~seed, d = len;
	while (len >= 32) {
		/* Separate unaligned loads avoid a vector-to-stack round trip
		 * with the AArch64 compiler. Keep the four hash lanes unchanged. */
		uint64_t w0, w1, w2, w3;
		memcpy(&w0, p, 8);
		memcpy(&w1, p + 8, 8);
		memcpy(&w2, p + 16, 8);
		memcpy(&w3, p + 24, 8);
		a = (a ^ w0) * k;
		b = (b ^ w1) * k;
		c = (c ^ w2) * k;
		d = (d ^ w3) * k;
		p += 32;
		len -= 32;
	}
	a = (((((a ^ b) * k) ^ c) * k) ^ d) * k;
	while (len--)
		a = (a ^ *p++) * k;
	return a;
}

static void detach(struct entry *e)
{
	if (e->prev) e->prev->next = e->next;
	else first = e->next;
	if (e->next) e->next->prev = e->prev;
	else last = e->prev;
}

static void prepend(struct entry *e)
{
	e->prev = NULL;
	e->next = first;
	if (first) first->prev = e;
	else last = e;
	first = e;
}

static void discard(struct entry *e)
{
	detach(e);
	used -= e->bytes;
	free(e);
}

int nx2_plan_lookup(const struct nx2_file_key *key, uint64_t hash, struct nx2_plan *plan)
{
	int hit = 0;
	nx2_mutex_lock(&lock);
	for (struct entry *e = first; e; e = e->next) {
		if (e->hash != hash || memcmp(key, &e->key, sizeof(*key)))
			continue;
		size_t bytes = e->plan.count * sizeof(*plan->sites);
		struct nx2_site *v = bytes ? malloc(bytes) : NULL;
		if (bytes && !v)
			break;
		if (bytes)
			memcpy(v, e->sites, bytes);
		*plan = e->plan;
		plan->sites = v;
		detach(e);
		prepend(e);
		hit = 1;
		break;
	}
	nx2_mutex_unlock(&lock);
	return hit;
}

void nx2_plan_store(const struct nx2_file_key *key, uint64_t hash, const struct nx2_plan *plan)
{
	size_t bytes = sizeof(struct entry) + plan->count * sizeof(*plan->sites);
	if (bytes > PLAN_LIMIT)
		return;
	nx2_mutex_lock(&lock);
	/* Replace stale versions, including a concurrent fill. */
	for (struct entry *e = first; e; e = e->next) {
		if (e->key.ino == key->ino && e->key.dev == key->dev) {
			discard(e);
			break;
		}
	}
	while (used + bytes > PLAN_LIMIT)
		discard(last);
	struct entry *e = malloc(bytes);
	if (e) {
		e->bytes = bytes;
		e->key = *key;
		e->hash = hash;
		e->plan = *plan;
		e->plan.sites = NULL;
		if (plan->count)
			memcpy(e->sites, plan->sites, plan->count * sizeof(*plan->sites));
		used += bytes;
		prepend(e);
	}
#ifdef NX2_SIM
	nx2_load.plan_bytes = used;
#endif
	nx2_mutex_unlock(&lock);
}

void nx2_image_cache_clear(void)
{
	nx2_mutex_lock(&lock);
	while (last)
		discard(last);
#ifdef NX2_SIM
	nx2_load.plan_bytes = 0;
#endif
	nx2_mutex_unlock(&lock);
}
