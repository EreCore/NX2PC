/* SPDX-License-Identifier: GPL-2.0-or-later
 * Turns for threads that only compute.
 *
 * The console's kernel lets a thread run until it waits, however many others
 * of its priority want a core (horizon.c, "who gets the CPU"). A program that
 * loads, or a page's scripts, can need all six cores for seconds. So a thread
 * that has not waited for 30 ms goes behind all that do, and when there are
 * more of them than cores, they take turns of 20 ms. As soon as it has waited
 * again, for a millisecond or more, it counts as the others do.
 */
#include "../rt.h"
#include "nx2host.h"
#include "nx2diag.h"

#define LOOK_NS 10000000ULL
#define PAUSE_NS 1000000ULL
#define COMPUTES_NS 30000000ULL

/* At the end of a system call that began at `since`. */
void nx2_turns_after_call(struct nx2_thread *t, uint64_t since)
{
	uint64_t now = nx2h_monotonic_ns();
	if (now - since < PAUSE_NS)
		return;
	__atomic_store_n(&t->run_since, now, __ATOMIC_RELAXED);
	nx2h_thread_class(t->proc->urgent);
}

/* t: a live thread, its list locked. Does it only compute? */
int nx2_turns_computes(const struct nx2_thread *t, uint64_t now)
{
	if (t->proc->urgent || !__atomic_load_n(&t->bound_host, __ATOMIC_RELAXED))
		return 0;
	if (__atomic_load_n(&t->cur_nr, __ATOMIC_RELAXED) >= 0 &&
	    now - __atomic_load_n(&t->call_since, __ATOMIC_RELAXED) >= PAUSE_NS)
		return 0;   /* waits in a system call */
	uint64_t run = __atomic_load_n(&t->run_since, __ATOMIC_RELAXED);
	return now > run && now - run >= COMPUTES_NS;
}

#ifndef NX2_SIM
static volatile int running;
static nx2h_thread_t thread;

static void watch(void *arg)
{
	(void)arg;
	enum { MAX = 64 };
	nx2h_thread_t who[MAX];
	nx2h_thread_class(2);
	for (unsigned look = 0; running; look++) {
		nx2h_sleep_ns(LOOK_NS);
		int n = nx2_threads_computing(who, MAX), cores = nx2h_info()->cores;
		unsigned first = n > cores ? look / 2 * (unsigned)cores % (unsigned)n : 0;
		for (int i = 0; i < n; i++)
			nx2h_thread_turn(who[i], (int)(((unsigned)i + (unsigned)n - first) % (unsigned)n) < cores);
	}
}

void nx2_turns_start(void)
{
	if (__atomic_exchange_n(&running, 1, __ATOMIC_ACQ_REL))
		return;
	if (nx2h_thread_create(&thread, watch, NULL, NULL, 32 * 1024, -1)) {
		running = 0;
		NX2_LOGW(THREAD, 5017, "no thread for fair turns");
	}
}

void nx2_turns_stop(void)
{
	if (!running)
		return;
	running = 0;
	nx2h_thread_join(thread);
}
#else
void nx2_turns_start(void) {}
void nx2_turns_stop(void) {}
#endif
