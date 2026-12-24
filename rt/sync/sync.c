/* SPDX-License-Identifier: GPL-2.0-or-later
 * Classic three-state futex mutex (0 free, 1 locked, 2 locked with waiters)
 * and a counting semaphore, both on nx2h_wait_on_address/nx2h_wake_address. */
#include "sync.h"
#include "nx2host.h"

void nx2_mutex_init(struct nx2_mutex *m, int recursive)
{
	m->state = 0;
	m->owner = 0;
	m->depth = 0;
	m->recursive = recursive;
}

static int cas(volatile uint32_t *p, uint32_t expect, uint32_t want)
{
	return __atomic_compare_exchange_n(p, &expect, want, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

int nx2_mutex_trylock(struct nx2_mutex *m)
{
	uint64_t self = nx2h_thread_self();
	if (m->recursive && __atomic_load_n(&m->owner, __ATOMIC_RELAXED) == self) {
		m->depth++;
		return 1;
	}
	if (!cas(&m->state, 0, 1))
		return 0;
	m->owner = self;
	m->depth = 1;
	return 1;
}

void nx2_mutex_lock(struct nx2_mutex *m)
{
	uint64_t self = nx2h_thread_self();
	if (m->recursive && __atomic_load_n(&m->owner, __ATOMIC_RELAXED) == self) {
		m->depth++;
		return;
	}
	if (!cas(&m->state, 0, 1)) {
		/* contended: mark waiters (2) and sleep until it is free */
		while (__atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE) != 0)
			nx2h_wait_on_address(&m->state, 2, -1);
	}
	__atomic_store_n(&m->owner, self, __ATOMIC_RELAXED);
	m->depth = 1;
}

void nx2_mutex_unlock(struct nx2_mutex *m)
{
	if (m->recursive && --m->depth > 0)
		return;
	__atomic_store_n(&m->owner, 0, __ATOMIC_RELAXED);
	if (__atomic_exchange_n(&m->state, 0, __ATOMIC_RELEASE) == 2)
		nx2h_wake_address(&m->state, 1);
}

void nx2_sem_init(struct nx2_sem *s, uint32_t count)
{
	s->count = count;
	s->waiters = 0;
}

/* Dekker pattern: up() stores count then loads waiters, down() stores
 * waiters then loads count. Both sides need sequential consistency: with
 * release/acquire the compiler emits LDADDL + LDAPR, and on cores with
 * FEAT_LRCPC (the Switch 2's Cortex-A78C) an LDAPR may be satisfied before
 * an earlier store-release to another address completes. up() could then
 * read waiters == 0 while down() reads the old count and sleeps: a lost
 * wakeup of LKL's CPU or scheduler semaphore. SEQ_CST gives LDADDAL + LDAR,
 * which RCsc forbids from being reordered that way. */
void nx2_sem_up(struct nx2_sem *s)
{
	__atomic_fetch_add(&s->count, 1, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&s->waiters, __ATOMIC_SEQ_CST))
		nx2h_wake_address(&s->count, 1);
}

int nx2_sem_down_timeout(struct nx2_sem *s, int64_t ns)
{
	uint64_t deadline = ns >= 0 ? nx2h_monotonic_ns() + (uint64_t)ns : 0;
	for (;;) {
		uint32_t c = __atomic_load_n(&s->count, __ATOMIC_ACQUIRE);
		while (c > 0) {
			if (__atomic_compare_exchange_n(&s->count, &c, c - 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
				return 0;
		}
		int64_t left = -1;
		if (ns >= 0) {
			uint64_t now = nx2h_monotonic_ns();
			if (now >= deadline)
				return -1;
			left = (int64_t)(deadline - now);
		}
		__atomic_fetch_add(&s->waiters, 1, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&s->count, __ATOMIC_SEQ_CST) == 0)
			nx2h_wait_on_address(&s->count, 0, left);
		__atomic_fetch_sub(&s->waiters, 1, __ATOMIC_SEQ_CST);
	}
}

void nx2_sem_down(struct nx2_sem *s)
{
	nx2_sem_down_timeout(s, -1);
}
