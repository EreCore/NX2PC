/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef NX2_EXIT_POLICY_H
#define NX2_EXIT_POLICY_H
#include <stdint.h>

/* Both a returning function and LKL's explicit thread_exit end a worker.
 * The main thread and native driver threads have no worker token. */
static inline void nx2_worker_leave(uint64_t *token, volatile uint32_t *count)
{
	if (*token) {
		*token = 0;
		__atomic_fetch_sub(count, 1, __ATOMIC_ACQ_REL);
	}
}

/* After a fatal error nobody wakes a thread that waits without an end. It
 * looks up once a second and leaves then (horizon.c: quarantine). Every such
 * wait sits in a loop over the value it waits for (rt/sync/sync.c, the
 * timers in kernel/lkl_host.c), so returning early is as good as a wake-up. */
#define NX2_WAIT_SLICE_NS 1000000000LL
static inline int64_t nx2_wait_slice(int64_t timeout_ns)
{
	return timeout_ns < 0 ? NX2_WAIT_SLICE_NS : timeout_ns;
}

static inline int nx2_wait_workers(int timeout_ms, int (*count)(void), void (*sleep_ms)(int))
{
	for (int left = timeout_ms; left > 0 && count(); left -= 20)
		sleep_ms(left < 20 ? left : 20);
	return count();
}

/* Waiting is not joining. Even a constant count may be a busy loop, and
 * the driver can have its own threads outside our worker count. */
static inline int nx2_emergency_handoff(int workers, int runtime_active, int images, uint64_t data, int handles)
{
	return !workers && !runtime_active && !images && !data && !handles;
}

/* The HOME guard cannot rule out a simultaneous RO call on main. */
static inline int nx2_forced_release(int on_main, int workers)
{
	return on_main && workers == 0;
}

/* Return to the homebrew loader (__nx_applet_exit_mode = 0 + envSetNextLoad)
 * only after GPU/window teardown, worker cleanup, and heap audit confirm no
 * borrowed/unwritable heap blocks or live threads remain. */
static inline int nx2_clean_loader_handoff(int exit_requested, int heap_odd, int emergency_dirty)
{
	return !exit_requested && !heap_odd && !emergency_dirty;
}
#endif
