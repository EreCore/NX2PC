/* SPDX-License-Identifier: GPL-2.0-or-later
 * M:N userland thread multiplexer for NX2PC.
 *
 * Horizon OS enforces a hard per-process limit of 128 OS threads (96 under
 * Civilization VII), shared with LKL kernel threads and host service threads.
 * Previously, every Linux pthread occupied one Horizon thread for its entire
 * lifetime — even while idle in QThreadPool, GLib worker pools, Gecko pools,
 * pthread_cond_wait, or nanosleep.
 *
 * This multiplexer decouples Linux guest threads (M) from Horizon OS worker
 * threads (N):
 *   - clone(CLONE_THREAD) creates the LKL task_struct synchronously on the
 *     parent (~25 us) and pushes the new guest thread onto the ready queue.
 *   - Whenever a non-GPU guest thread blocks in FUTEX_WAIT / FUTEX_WAIT_BITSET
 *     or nanosleep / clock_nanosleep (>= 1 ms), it detaches its LKL task from
 *     TLS, unregisters its host key, enters a userland wait queue, and longjmps
 *     back to its reusable Horizon worker thread so another runnable guest
 *     thread can run immediately.
 *   - Any thread that invokes GPU bridge syscalls (NX2_SYS_GPU_INFO/SYM) is
 *     automatically pinned to its current Horizon thread so Mesa/OunceVK-GL
 *     per-thread TLS stays intact, and its worker retires cleanly on exit.
 *   - Zero dedicated timer threads: idle pool workers sleep until the earliest
 *     deadline in sleep_list and wake expired waiters in O(k).
 */
#include <setjmp.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "nx2flight.h"
#include "../rt.h"
#include "../sync/sync.h"
#include "nx2diag.h"
#include "nx2kernel.h"

#define MN_FUTEX_BUCKETS 256
#define MN_WARM_WORKERS  4
#define MN_RESERVE_SLOTS 10
#define MN_SOFT_CAP_MKW  56
#define MN_SOFT_CAP_CIV7 24
#define MN_BACKLOG_GROW_NS 2000000ULL     /* 2 ms backlog before growing past soft cap */
#define MN_IDLE_RETIRE_NS 5000000000ULL   /* 5 s idle before retiring surplus workers */
#define MN_IDLE_SCAN_NS    250000000ULL   /* 250 ms max sleep when timers/signals exist */
#define MN_WORKER_STACK   (256 * 1024)
#define MN_TIMER_STACK    (64 * 1024)

enum {
	MN_PARK_NONE  = 0,
	MN_PARK_FUTEX = 1,
	MN_PARK_SLEEP = 2,
};

struct mn_worker {
	jmp_buf loop_jb;
	nx2h_thread_t ht;
	int session;   /* stable even after the guest is freed or rescheduled */
	volatile int ht_ready;
	volatile int done;
	struct mn_worker *next;
};

static struct nx2_mutex mn_lock;
static volatile int mn_inited;
static volatile int mn_stopping;
static volatile int mn_draining;
static volatile uint32_t mn_ready_seq;

/* Ready queue (FIFO for fairness across runnable guest threads). */
static struct nx2_thread *mn_ready_head;
static struct nx2_thread *mn_ready_tail;

/* Hashed userland futex wait queues. */
static struct nx2_thread *mn_futex_head[MN_FUTEX_BUCKETS];

/* All parked threads with a finite monotonic deadline. */
static struct nx2_thread *mn_sleep_head;
static uint64_t mn_next_deadline_ns;

/* Worker accounting and lifecycle lists. */
static struct mn_worker *mn_active_workers;
static struct mn_worker *mn_retired_workers;
static uint32_t mn_workers_total;
static uint32_t mn_workers_peak;
static uint32_t mn_idle_workers;
static uint64_t mn_backlog_since_ns;

/* Dedicated deadline/backlog watcher when all active workers are busy. */
static nx2h_thread_t mn_timer_ht;
static int mn_timer_ht_ready;
static int mn_timer_state;   /* 0: unstarted/joined, 1: running, 2: exited */
static volatile uint32_t mn_timer_seq;

/* Guest thread statistics (reported to nx2prof). */
static uint32_t mn_guest_active;
static uint32_t mn_guest_peak;
static uint32_t mn_parked_now;
static uint32_t mn_parked_peak;
static uint64_t mn_parks_total;
static uint64_t mn_wakes_total;

int nx2_mn_enabled(void)
{
	static int cached = -1;
	if (cached < 0) {
		const char *v = getenv("NX2_MN_POOL");
		cached = (v && v[0] == '0' && v[1] == '\0') ? 0 : 1;
	}
	return cached;
}

static void mn_ensure_init(void)
{
	if (__atomic_load_n(&mn_inited, __ATOMIC_ACQUIRE) == 2)
		return;
	int expected = 0;
	if (__atomic_compare_exchange_n(&mn_inited, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		nx2_mutex_init(&mn_lock, 0);
		__atomic_store_n(&mn_inited, 2, __ATOMIC_RELEASE);
	} else {
		while (__atomic_load_n(&mn_inited, __ATOMIC_ACQUIRE) != 2)
			nx2h_yield();
	}
}

static uint32_t futex_bucket(const void *uaddr)
{
	uintptr_t v = (uintptr_t)uaddr;
	v ^= v >> 12;
	v ^= v >> 20;
	return (uint32_t)(v & (MN_FUTEX_BUCKETS - 1));
}

static int mn_can_spawn_worker_locked(void)
{
	if (mn_stopping)
		return 0;
	const struct nx2h_info *hi = nx2h_info();
	int limit = hi->thread_limit;
	int eff_limit = limit > 0 ? limit : (strcmp(hi->profile, "civ7") == 0 ? 64 : 128);
	uint32_t soft_cap = (eff_limit <= 64) ? MN_SOFT_CAP_CIV7 : MN_SOFT_CAP_MKW;
	if (mn_workers_total >= soft_cap) {
		uint64_t now = nx2h_monotonic_ns();
		if (!mn_backlog_since_ns || (now - mn_backlog_since_ns) < MN_BACKLOG_GROW_NS)
			return 0;
		mn_backlog_since_ns = now;
	}
	uint32_t reserve = (mn_workers_total < MN_WARM_WORKERS) ? 2u : (uint32_t)MN_RESERVE_SLOTS;
	if ((uint32_t)eff_limit <= reserve + 1u)
		return mn_workers_total == 0;
	struct nx2h_stats hs;
	nx2h_stats(&hs);
	if (hs.threads < 0)
		return mn_workers_total < (eff_limit <= 64 ? 24u : 64u);
	return (uint32_t)hs.threads < (uint32_t)eff_limit - reserve;
}

static void mn_ready_push_locked(struct nx2_thread *t)
{
	t->mn_next = NULL;
	if (mn_ready_tail)
		mn_ready_tail->mn_next = t;
	else
		mn_ready_head = t;
	mn_ready_tail = t;
	if (!mn_backlog_since_ns)
		mn_backlog_since_ns = nx2h_monotonic_ns();
	__atomic_fetch_add(&mn_ready_seq, 1, __ATOMIC_SEQ_CST);
}

static struct nx2_thread *mn_ready_pop_locked(void)
{
	struct nx2_thread *t = mn_ready_head;
	if (!t) {
		mn_backlog_since_ns = 0;
		return NULL;
	}
	mn_ready_head = t->mn_next;
	if (!mn_ready_head) {
		mn_ready_tail = NULL;
		mn_backlog_since_ns = 0;
	}
	t->mn_next = NULL;
	return t;
}

static void mn_sleep_recompute_locked(void)
{
	uint64_t best = 0;
	for (struct nx2_thread *t = mn_sleep_head; t; t = t->mn_sleep_next) {
		if (t->mn_wake_deadline_ns && (!best || t->mn_wake_deadline_ns < best))
			best = t->mn_wake_deadline_ns;
	}
	mn_next_deadline_ns = best;
}

static void mn_sleep_unlink_locked(struct nx2_thread *t)
{
	for (struct nx2_thread **pp = &mn_sleep_head; *pp; pp = &(*pp)->mn_sleep_next) {
		if (*pp == t) {
			*pp = t->mn_sleep_next;
			t->mn_sleep_next = NULL;
			if (t->mn_wake_deadline_ns == mn_next_deadline_ns)
				mn_sleep_recompute_locked();
			return;
		}
	}
}

static void mn_futex_unlink_locked(struct nx2_thread *t)
{
	if (!t->waiting_on)
		return;
	uint32_t b = futex_bucket((const void *)t->waiting_on);
	for (struct nx2_thread **pp = &mn_futex_head[b]; *pp; pp = &(*pp)->mn_next) {
		if (*pp == t) {
			*pp = t->mn_next;
			t->mn_next = NULL;
			return;
		}
	}
}

static void mn_unpark_locked(struct nx2_thread *t, long result)
{
	if (t->mn_parked == MN_PARK_FUTEX)
		mn_futex_unlink_locked(t);
	if (t->mn_wake_deadline_ns)
		mn_sleep_unlink_locked(t);
	t->mn_parked = MN_PARK_NONE;
	t->waiting_on = NULL;
	t->mn_wake_result = result;
	if (mn_parked_now > 0)
		mn_parked_now--;
	mn_wakes_total++;
	mn_ready_push_locked(t);
}

static int mn_thread_interrupted(const struct nx2_thread *t)
{
	if (__atomic_load_n(&t->proc->dying, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&t->proc->exec_pending, __ATOMIC_ACQUIRE))
		return 1;
	if (t->kflags && (*t->kflags & (1UL << 2)))
		return 1;
	return 0;
}

/* Move expired timers and interrupted waiters onto ready_q. Returns woken count. */
static int mn_expire_deadlines_locked(uint64_t now)
{
	int woken = 0;
	struct nx2_thread *t = mn_sleep_head;
	while (t) {
		struct nx2_thread *next = t->mn_sleep_next;
		int expired = t->mn_wake_deadline_ns && now >= t->mn_wake_deadline_ns;
		int intr = !expired && mn_thread_interrupted(t);
		if (expired || intr) {
			long res;
			if (t->mn_parked == MN_PARK_FUTEX)
				res = expired ? -NX2_ETIMEDOUT : 0;
			else
				res = expired ? 0 : -NX2_EINTR;
			mn_unpark_locked(t, res);
			woken++;
		}
		t = next;
	}
	return woken;
}

static void mn_worker_entry(void *arg);

static void mn_maybe_spawn_worker(int need_spawn)
{
	if (!need_spawn)
		return;
	struct mn_worker *w = calloc(1, sizeof(*w));
	if (!w) {
		nx2_mutex_lock(&mn_lock);
		mn_workers_total--;
		nx2_mutex_unlock(&mn_lock);
		return;
	}
	/* Publish w into mn_active_workers BEFORE starting the OS thread so an
	 * immediate retirement in mn_worker_entry always finds w in the list. */
	nx2_mutex_lock(&mn_lock);
	w->next = mn_active_workers;
	mn_active_workers = w;
	if (mn_workers_total > mn_workers_peak)
		mn_workers_peak = mn_workers_total;
	nx2_mutex_unlock(&mn_lock);

	nx2h_thread_t ht;
	int rc = nx2h_thread_create(&ht, mn_worker_entry, w, NULL, MN_WORKER_STACK, -1);
	if (rc != 0) {
		nx2_mutex_lock(&mn_lock);
		for (struct mn_worker **pp = &mn_active_workers; *pp; pp = &(*pp)->next) {
			if (*pp == w) {
				*pp = w->next;
				break;
			}
		}
		if (mn_workers_total > 0)
			mn_workers_total--;
		nx2_mutex_unlock(&mn_lock);
		free(w);
		NX2_LOGD(THREAD, 5040, "mn_pool: worker spawn deferred (%s), pool=%u",
			 nx2h_strerror(rc), mn_workers_total);
		return;
	}
	nx2_mutex_lock(&mn_lock);
	w->ht = ht;
	__atomic_store_n(&w->ht_ready, 1, __ATOMIC_RELEASE);
	nx2_mutex_unlock(&mn_lock);
}

static void mn_timer_entry(void *arg);

static void mn_timer_kick_locked(int *out_start_timer, int *out_wake_timer)
{
	if (mn_stopping)
		return;
	if (mn_timer_state == 0) {
		mn_timer_state = 1;
		*out_start_timer = 1;
	} else if (mn_timer_state == 1) {
		__atomic_fetch_add(&mn_timer_seq, 1, __ATOMIC_SEQ_CST);
		*out_wake_timer = 1;
	}
}

static void mn_maybe_start_timer(int need_start, int wake_timer)
{
	if (need_start) {
		nx2h_thread_t ht = 0;
		int rc = nx2h_thread_create(&ht, mn_timer_entry, NULL, NULL, MN_TIMER_STACK, -1);
		nx2_mutex_lock(&mn_lock);
		if (rc == 0) {
			mn_timer_ht = ht;
			mn_timer_ht_ready = 1;
		} else if (mn_timer_state == 1 && !mn_timer_ht_ready) {
			mn_timer_state = 0;
		}
		nx2_mutex_unlock(&mn_lock);
		if (rc == 0) {
			__atomic_fetch_add(&mn_timer_seq, 1, __ATOMIC_SEQ_CST);
			nx2h_wake_address(&mn_timer_seq, 1);
		}
	} else if (wake_timer) {
		nx2h_wake_address(&mn_timer_seq, 1);
	}
}

static void mn_timer_entry(void *arg)
{
	(void)arg;
	for (;;) {
		int need_spawn = 0, wake_n = 0, infinite = 0;
		uint64_t wait_ns = 0;
		uint32_t seq;

		nx2_mutex_lock(&mn_lock);
		if (mn_stopping || (mn_draining && mn_guest_active == 0 && !mn_sleep_head && !mn_ready_head)) {
			mn_timer_state = 2;
			nx2_mutex_unlock(&mn_lock);
			return;
		}
		uint64_t now = nx2h_monotonic_ns();
		int woken = mn_expire_deadlines_locked(now);
		if (woken > 0 && mn_idle_workers > 0)
			wake_n = woken > (int)mn_idle_workers ? (int)mn_idle_workers : woken;
		if (mn_ready_head && mn_idle_workers == 0 && mn_can_spawn_worker_locked()) {
			mn_workers_total++;
			need_spawn = 1;
		} else if (mn_ready_head && mn_idle_workers > 0 && !wake_n) {
			wake_n = 1;
		}

		if (mn_idle_workers == 0 && mn_sleep_head) {
			now = nx2h_monotonic_ns();
			if (mn_next_deadline_ns && mn_next_deadline_ns <= now) {
				if (wake_n)
					__atomic_fetch_add(&mn_ready_seq, 1, __ATOMIC_SEQ_CST);
				nx2_mutex_unlock(&mn_lock);
				if (wake_n)
					nx2h_wake_address(&mn_ready_seq, wake_n);
				mn_maybe_spawn_worker(need_spawn);
				continue;
			}
			wait_ns = MN_IDLE_SCAN_NS;
			if (mn_next_deadline_ns) {
				uint64_t d = mn_next_deadline_ns - now;
				if (d < wait_ns)
					wait_ns = d;
			}
		} else if (mn_idle_workers == 0 && mn_ready_head && mn_backlog_since_ns) {
			now = nx2h_monotonic_ns();
			uint64_t due = mn_backlog_since_ns + MN_BACKLOG_GROW_NS;
			wait_ns = due > now ? due - now : 1000000ULL;
			if (wait_ns > MN_BACKLOG_GROW_NS)
				wait_ns = MN_BACKLOG_GROW_NS;
		} else {
			infinite = 1;
		}
		if (wake_n)
			__atomic_fetch_add(&mn_ready_seq, 1, __ATOMIC_SEQ_CST);
		seq = __atomic_load_n(&mn_timer_seq, __ATOMIC_SEQ_CST);
		nx2_mutex_unlock(&mn_lock);

		if (wake_n)
			nx2h_wake_address(&mn_ready_seq, wake_n);
		mn_maybe_spawn_worker(need_spawn);
		nx2h_wait_on_address(&mn_timer_seq, seq, infinite ? -1LL : (int64_t)wait_ns);
	}
}

static void mn_kick_locked(int *out_need_spawn, int *out_wake_count, int *out_start_timer, int *out_wake_timer)
{
	*out_need_spawn = 0;
	*out_wake_count = 0;
	*out_start_timer = 0;
	*out_wake_timer = 0;
	if (mn_idle_workers > 0) {
		*out_wake_count = 1;
	} else if (mn_can_spawn_worker_locked()) {
		mn_workers_total++;
		*out_need_spawn = 1;
	} else if (mn_ready_head) {
		mn_timer_kick_locked(out_start_timer, out_wake_timer);
	}
}

/* Consume the lock so the last-idle-worker check and removal are atomic. */
static void mn_worker_retire_locked(struct mn_worker *w)
{
	for (struct mn_worker **pp = &mn_active_workers; *pp; pp = &(*pp)->next) {
		if (*pp == w) {
			*pp = w->next;
			break;
		}
	}
	if (mn_workers_total > 0)
		mn_workers_total--;
	w->session = 0;
	w->next = mn_retired_workers;
	mn_retired_workers = w;
	__atomic_store_n(&w->done, 1, __ATOMIC_RELEASE);
	nx2_mutex_unlock(&mn_lock);
}

static void mn_worker_entry(void *arg)
{
	struct mn_worker *w = arg;
	volatile uint64_t idle_since = 0;
	for (;;) {
		nx2_mutex_lock(&mn_lock);
		uint64_t now = nx2h_monotonic_ns();
		mn_expire_deadlines_locked(now);
		struct nx2_thread *t = mn_ready_pop_locked();
		if (!t) {
			if ((mn_stopping || mn_draining) && mn_guest_active == 0) {
				mn_worker_retire_locked(w);
				return;
			}
			if (!idle_since)
				idle_since = now;
			if (!mn_stopping && mn_workers_total > MN_WARM_WORKERS &&
			    now - idle_since >= MN_IDLE_RETIRE_NS) {
				mn_worker_retire_locked(w);
				return;
			}
			uint32_t seq = __atomic_load_n(&mn_ready_seq, __ATOMIC_SEQ_CST);
			int64_t wait_ns = (int64_t)MN_IDLE_SCAN_NS;
			if (mn_next_deadline_ns) {
				if (mn_next_deadline_ns <= now) {
					nx2_mutex_unlock(&mn_lock);
					continue;
				}
				uint64_t delta = mn_next_deadline_ns - now;
				if (delta < (uint64_t)wait_ns)
					wait_ns = (int64_t)delta;
			} else if (mn_workers_total <= MN_WARM_WORKERS && !mn_stopping) {
				wait_ns = 1000000000LL; /* 1 s periodic check */
			}
			mn_idle_workers++;
			nx2_mutex_unlock(&mn_lock);
			nx2h_wait_on_address(&mn_ready_seq, seq, wait_ns);
			nx2_mutex_lock(&mn_lock);
			if (mn_idle_workers > 0)
				mn_idle_workers--;
			nx2_mutex_unlock(&mn_lock);
			continue;
		}
		idle_since = 0;
		w->session = t->proc->managed_session;
		int cascade_spawn = 0, start_timer = 0, wake_timer = 0;
		if (mn_ready_head && mn_idle_workers == 0) {
			if (mn_can_spawn_worker_locked()) {
				mn_workers_total++;
				cascade_spawn = 1;
			} else {
				mn_timer_kick_locked(&start_timer, &wake_timer);
			}
		} else if (mn_idle_workers == 0 && mn_sleep_head) {
			mn_timer_kick_locked(&start_timer, &wake_timer);
		}
		nx2_mutex_unlock(&mn_lock);
		mn_maybe_start_timer(start_timer, wake_timer);
		mn_maybe_spawn_worker(cascade_spawn);

		/* Run guest thread `t` on this worker until it parks or exits. */
		struct nx2_thread *volatile cur_t = t;
		int volatile retire_after = 0;

		cur_t->mn_worker = w;
		nx2k_set_task(cur_t->lkl_task);
		nx2_thread_register(cur_t);

		if (setjmp(w->loop_jb) == 0) {
			if (setjmp(cur_t->exit_jb) == 0) {
				if (cur_t->mn_resuming) {
					cur_t->mn_resuming = 0;
					nx2_mn_resume_finish(cur_t);
				} else {
					nx2_mn_enter_gate(cur_t);
				}
				nx2_enter_asm(cur_t);
			}
			/* Guest thread exited via nx2_thread_exit(). */
			retire_after = cur_t->pinned_host;
			cur_t->mn_worker = NULL;
			nx2_thread_unregister(cur_t);
			nx2_thread_finish(cur_t);
			nx2k_set_task(NULL);
			nx2_mutex_lock(&mn_lock);
			w->session = 0;
			if (mn_guest_active > 0)
				mn_guest_active--;
			nx2_mutex_unlock(&mn_lock);
		} else {
			/* Guest thread parked into futex/sleep queue BEFORE unlocking
			 * mn_lock. NEVER dereference cur_t here (another worker may
			 * already have woken and resumed it). */
			nx2_mutex_lock(&mn_lock);
			w->session = 0;
			nx2_mutex_unlock(&mn_lock);
		}

		if (retire_after) {
			/* GPU-pinned thread exited: retire worker so Horizon TLS stays clean. */
			nx2_mutex_lock(&mn_lock);
			mn_worker_retire_locked(w);
			return;
		}
	}
}

int nx2_mn_spawn_thread(struct nx2_thread *t)
{
	mn_ensure_init();
	t->mn_managed = 1;
	t->mn_parked = MN_PARK_NONE;
	t->mn_resuming = 0;
	t->mn_worker = NULL;
	__atomic_store_n(&t->qstate, Q_SAFE, __ATOMIC_RELEASE);
	nx2_thread_live_add(t);

	int need_spawn = 0, wake_n = 0, start_timer = 0, wake_timer = 0;
	nx2_mutex_lock(&mn_lock);
	mn_draining = 0;
	mn_guest_active++;
	if (mn_guest_active > mn_guest_peak)
		mn_guest_peak = mn_guest_active;
	mn_ready_push_locked(t);
	mn_kick_locked(&need_spawn, &wake_n, &start_timer, &wake_timer);
	nx2_mutex_unlock(&mn_lock);

	if (wake_n)
		nx2h_wake_address(&mn_ready_seq, wake_n);
	mn_maybe_start_timer(start_timer, wake_timer);
	mn_maybe_spawn_worker(need_spawn);
	return 0;
}

long nx2_mn_park_futex(struct nx2_thread *t, uint32_t *uaddr, uint32_t val, int64_t timeout_ns,
		       uint32_t bitset, const long *args)
{
	if (!t->mn_managed || t->pinned_host || !t->mn_worker)
		return -NX2_ENOSYS;   /* caller falls back to direct wait_on_address */
	if (timeout_ns == 0)
		return (__atomic_load_n(uaddr, __ATOMIC_SEQ_CST) != val) ? -NX2_EAGAIN : -NX2_ETIMEDOUT;
	if (__atomic_load_n(uaddr, __ATOMIC_SEQ_CST) != val)
		return -NX2_EAGAIN;
	if (mn_thread_interrupted(t))
		return 0;

	struct mn_worker *w = (struct mn_worker *)t->mn_worker;
	uint64_t deadline = (timeout_ns > 0) ? (nx2h_monotonic_ns() + (uint64_t)timeout_ns) : 0;

	/* Detach from this Horizon worker BEFORE exposing t in wait queues. */
	t->lkl_task = nx2k_get_task();
	nx2k_set_task(NULL);
	nx2_thread_unregister(t);
	t->mn_worker = NULL;
	t->mn_parked_nr = 98; /* SYS_futex */
	memcpy(t->mn_parked_args, args, sizeof(t->mn_parked_args));
	t->mn_resuming = 1;
	t->mn_rem_ptr = 0;
	t->waiting_on = uaddr;
	t->mn_bitset = bitset ? bitset : ~0u;
	__atomic_store_n(&t->qstate, Q_SAFE, __ATOMIC_RELEASE);

	int need_timer_spawn = 0, wake_timer = 0, start_bg_timer = 0, wake_bg_timer = 0;
	nx2_mutex_lock(&mn_lock);
	uint32_t cur = __atomic_load_n(uaddr, __ATOMIC_SEQ_CST);
	if (cur != val || mn_thread_interrupted(t)) {
		nx2_mutex_unlock(&mn_lock);
		/* Bail out: re-attach cleanly to the same worker. */
		t->waiting_on = NULL;
		t->mn_resuming = 0;
		t->mn_worker = w;
		nx2k_set_task(t->lkl_task);
		nx2_thread_register(t);
		return (cur != val) ? -NX2_EAGAIN : 0;
	}

	uint32_t b = futex_bucket(uaddr);
	nx2flight(NX2F_PARK, t->tid, 0);
	t->mn_parked = MN_PARK_FUTEX;
	t->mn_next = mn_futex_head[b];
	mn_futex_head[b] = t;
	t->mn_wake_deadline_ns = deadline;
	t->mn_sleep_next = NULL;
	if (deadline) {
		t->mn_sleep_next = mn_sleep_head;
		mn_sleep_head = t;
		if (!mn_next_deadline_ns || deadline < mn_next_deadline_ns) {
			mn_next_deadline_ns = deadline;
			__atomic_fetch_add(&mn_ready_seq, 1, __ATOMIC_SEQ_CST);
			if (mn_idle_workers > 0)
				wake_timer = 1;
			else
				mn_timer_kick_locked(&start_bg_timer, &wake_bg_timer);
		} else if (mn_idle_workers == 0) {
			mn_timer_kick_locked(&start_bg_timer, &wake_bg_timer);
		}
		if (mn_workers_total < MN_WARM_WORKERS && !mn_idle_workers && !mn_ready_head && mn_can_spawn_worker_locked()) {
			mn_workers_total++;
			need_timer_spawn = 1;
		}
	}
	mn_parked_now++;
	if (mn_parked_now > mn_parked_peak)
		mn_parked_peak = mn_parked_now;
	mn_parks_total++;
	nx2_mutex_unlock(&mn_lock);

	/* t is now owned by the wait queue — never touch t below this line! */
	if (wake_timer)
		nx2h_wake_address(&mn_ready_seq, 1);
	mn_maybe_start_timer(start_bg_timer, wake_bg_timer);
	mn_maybe_spawn_worker(need_timer_spawn);
	longjmp(w->loop_jb, 1);
}

long nx2_mn_park_sleep(struct nx2_thread *t, long nr, int64_t rel_ns, uint64_t rem_ptr, const long *args)
{
	if (!t->mn_managed || t->pinned_host || !t->mn_worker)
		return -NX2_ENOSYS;
	if (rel_ns <= 0)
		return 0;
	if (mn_thread_interrupted(t))
		return -NX2_EINTR;

	struct mn_worker *w = (struct mn_worker *)t->mn_worker;
	uint64_t deadline = nx2h_monotonic_ns() + (uint64_t)rel_ns;

	t->lkl_task = nx2k_get_task();
	nx2k_set_task(NULL);
	nx2_thread_unregister(t);
	t->mn_worker = NULL;
	t->mn_parked_nr = nr;
	memcpy(t->mn_parked_args, args, sizeof(t->mn_parked_args));
	t->mn_resuming = 1;
	t->mn_rem_ptr = rem_ptr;
	t->waiting_on = NULL;
	t->mn_bitset = 0;
	__atomic_store_n(&t->qstate, Q_SAFE, __ATOMIC_RELEASE);

	int need_timer_spawn = 0, wake_timer = 0, start_bg_timer = 0, wake_bg_timer = 0;
	nx2_mutex_lock(&mn_lock);
	if (mn_thread_interrupted(t)) {
		nx2_mutex_unlock(&mn_lock);
		t->mn_resuming = 0;
		t->mn_rem_ptr = 0;
		t->mn_worker = w;
		nx2k_set_task(t->lkl_task);
		nx2_thread_register(t);
		return -NX2_EINTR;
	}
	t->mn_parked = MN_PARK_SLEEP;
	t->mn_next = NULL;
	t->mn_wake_deadline_ns = deadline;
	t->mn_sleep_next = mn_sleep_head;
	mn_sleep_head = t;
	if (!mn_next_deadline_ns || deadline < mn_next_deadline_ns) {
		mn_next_deadline_ns = deadline;
		__atomic_fetch_add(&mn_ready_seq, 1, __ATOMIC_SEQ_CST);
		if (mn_idle_workers > 0)
			wake_timer = 1;
		else
			mn_timer_kick_locked(&start_bg_timer, &wake_bg_timer);
	} else if (mn_idle_workers == 0) {
		mn_timer_kick_locked(&start_bg_timer, &wake_bg_timer);
	}
	if (mn_workers_total < MN_WARM_WORKERS && !mn_idle_workers && !mn_ready_head && mn_can_spawn_worker_locked()) {
		mn_workers_total++;
		need_timer_spawn = 1;
	}
	mn_parked_now++;
	if (mn_parked_now > mn_parked_peak)
		mn_parked_peak = mn_parked_now;
	mn_parks_total++;
	nx2_mutex_unlock(&mn_lock);

	if (wake_timer)
		nx2h_wake_address(&mn_ready_seq, 1);
	mn_maybe_start_timer(start_bg_timer, wake_bg_timer);
	mn_maybe_spawn_worker(need_timer_spawn);
	longjmp(w->loop_jb, 1);
}

long nx2_mn_wake_futex(uint32_t *uaddr, int max_wake, uint32_t bitset)
{
	if (__atomic_load_n(&mn_inited, __ATOMIC_ACQUIRE) != 2 || max_wake <= 0)
		return 0;
	if (!bitset)
		bitset = ~0u;
	uint32_t b = futex_bucket(uaddr);
	long woken = 0;
	int need_spawn = 0, wake_n = 0, start_timer = 0, wake_timer = 0;

	nx2_mutex_lock(&mn_lock);
	struct nx2_thread **pp = &mn_futex_head[b];
	while (*pp && woken < max_wake) {
		struct nx2_thread *t = *pp;
		if (t->waiting_on == uaddr && (t->mn_bitset & bitset)) {
			*pp = t->mn_next;
			t->mn_next = NULL;
			if (t->mn_wake_deadline_ns)
				mn_sleep_unlink_locked(t);
			t->mn_parked = MN_PARK_NONE;
			t->waiting_on = NULL;
			t->mn_wake_deadline_ns = 0;
			t->mn_wake_result = 0;
			if (mn_parked_now > 0)
				mn_parked_now--;
			mn_wakes_total++;
			mn_ready_push_locked(t);
			woken++;
		} else {
			pp = &t->mn_next;
		}
	}
	if (woken > 0) {
		if (mn_idle_workers > 0)
			wake_n = (int)(woken > (long)mn_idle_workers ? (long)mn_idle_workers : woken);
		if (woken > (long)mn_idle_workers) {
			if (mn_can_spawn_worker_locked()) {
				mn_workers_total++;
				need_spawn = 1;
			} else {
				mn_timer_kick_locked(&start_timer, &wake_timer);
			}
		}
	}
	nx2_mutex_unlock(&mn_lock);

	if (wake_n > 0)
		nx2h_wake_address(&mn_ready_seq, wake_n);
	mn_maybe_start_timer(start_timer, wake_timer);
	mn_maybe_spawn_worker(need_spawn);
	return woken;
}

static void mn_wake_matching(struct nx2_proc *proc, int pid, int tid)
{
	if (__atomic_load_n(&mn_inited, __ATOMIC_ACQUIRE) != 2)
		return;
	int woken = 0, need_spawn = 0, wake_n = 0, start_timer = 0, wake_timer = 0;
	nx2_mutex_lock(&mn_lock);
	for (int b = 0; b < MN_FUTEX_BUCKETS; b++) {
		struct nx2_thread **pp = &mn_futex_head[b];
		while (*pp) {
			struct nx2_thread *t = *pp;
			int match = (proc && t->proc == proc) ||
				    (pid > 0 && t->proc && t->proc->pid == pid) ||
				    (tid > 0 && t->tid == tid);
			if (match) {
				*pp = t->mn_next;
				t->mn_next = NULL;
				if (t->mn_wake_deadline_ns)
					mn_sleep_unlink_locked(t);
				t->mn_parked = MN_PARK_NONE;
				t->waiting_on = NULL;
				t->mn_wake_deadline_ns = 0;
				t->mn_wake_result = 0;
				if (mn_parked_now > 0)
					mn_parked_now--;
				mn_wakes_total++;
				mn_ready_push_locked(t);
				woken++;
			} else {
				pp = &t->mn_next;
			}
		}
	}
	struct nx2_thread *s = mn_sleep_head;
	while (s) {
		struct nx2_thread *next = s->mn_sleep_next;
		int match = (proc && s->proc == proc) ||
			    (pid > 0 && s->proc && s->proc->pid == pid) ||
			    (tid > 0 && s->tid == tid);
		if (match) {
			long res = (s->mn_parked == MN_PARK_FUTEX) ? 0 : -NX2_EINTR;
			mn_unpark_locked(s, res);
			woken++;
		}
		s = next;
	}
	if (woken > 0) {
		if (mn_idle_workers > 0)
			wake_n = woken > (int)mn_idle_workers ? (int)mn_idle_workers : woken;
		else if (mn_can_spawn_worker_locked()) {
			mn_workers_total++;
			need_spawn = 1;
		} else {
			mn_timer_kick_locked(&start_timer, &wake_timer);
		}
	}
	nx2_mutex_unlock(&mn_lock);

	if (wake_n > 0)
		nx2h_wake_address(&mn_ready_seq, wake_n);
	mn_maybe_start_timer(start_timer, wake_timer);
	mn_maybe_spawn_worker(need_spawn);
}

void nx2_mn_wake_proc(struct nx2_proc *p)
{
	if (p)
		mn_wake_matching(p, 0, 0);
}

void nx2_mn_wake_pid(int pid)
{
	if (pid > 0)
		mn_wake_matching(NULL, pid, 0);
}

void nx2_mn_wake_tid(int tid)
{
	if (tid > 0)
		mn_wake_matching(NULL, 0, tid);
}

int nx2_mn_session_pending(int session)
{
	if (__atomic_load_n(&mn_inited, __ATOMIC_ACQUIRE) != 2 || session <= 0)
		return 0;
	int found = 0;
	nx2_mutex_lock(&mn_lock);
	for (const struct mn_worker *w = mn_active_workers; w && !found; w = w->next) {
		if (w->session == session)
			found = 1;
	}
	for (const struct nx2_thread *t = mn_ready_head; t && !found; t = t->mn_next) {
		if (t->proc && t->proc->managed_session == session)
			found = 1;
	}
	for (int b = 0; b < MN_FUTEX_BUCKETS && !found; b++) {
		for (const struct nx2_thread *t = mn_futex_head[b]; t; t = t->mn_next) {
			if (t->proc && t->proc->managed_session == session) {
				found = 1;
				break;
			}
		}
	}
	for (const struct nx2_thread *t = mn_sleep_head; t && !found; t = t->mn_sleep_next) {
		if (t->proc && t->proc->managed_session == session)
			found = 1;
	}
	nx2_mutex_unlock(&mn_lock);
	return found;
}

/* Called from the host's loops (nx2_reap_threads: graphics, terminal,
 * program wait, every 2-200 ms). Only idle workers expire deadlines, and at
 * the soft cap a new runnable thread waits MN_BACKLOG_GROW_NS before the
 * pool may grow - but nothing came back to look after those 15 ms. With
 * every worker blocked in a kernel call (ppoll, epoll_wait, read, wait4)
 * both a new thread and every timed futex/nanosleep waiter stayed unserved
 * until some kernel call returned, possibly never if it waited for one of
 * them (observed: pool_workers=32 of 32 before a Plasma freeze). */
static void mn_service_tick(void)
{
	int need_spawn = 0, wake_n = 0;
	nx2_mutex_lock(&mn_lock);
	if (!mn_stopping && (mn_ready_head || mn_sleep_head)) {
		if (mn_idle_workers == 0) {
			if (mn_next_deadline_ns && mn_next_deadline_ns <= nx2h_monotonic_ns())
				mn_expire_deadlines_locked(nx2h_monotonic_ns());
			if (mn_ready_head && mn_can_spawn_worker_locked()) {
				mn_workers_total++;
				need_spawn = 1;
			}
		} else if (mn_ready_head) {
			wake_n = 1;   /* an idle worker missed it: look again */
		}
	}
	nx2_mutex_unlock(&mn_lock);
	if (wake_n) {
		__atomic_fetch_add(&mn_ready_seq, 1, __ATOMIC_SEQ_CST);
		nx2h_wake_address(&mn_ready_seq, wake_n);
	}
	if (need_spawn) {
		NX2_LOGD(THREAD, 5044, "mn_pool: backlog served by a new worker (pool=%u)", mn_workers_total);
		mn_maybe_spawn_worker(1);
	}
}

void nx2_mn_reap_workers(void)
{
	if (__atomic_load_n(&mn_inited, __ATOMIC_ACQUIRE) != 2)
		return;
	mn_service_tick();
	struct mn_worker *join_list = NULL;
	nx2h_thread_t join_timer = 0;
	int do_join_timer = 0;
	nx2_mutex_lock(&mn_lock);
	if (mn_timer_state == 2 && mn_timer_ht_ready) {
		join_timer = mn_timer_ht;
		mn_timer_ht = 0;
		mn_timer_ht_ready = 0;
		mn_timer_state = 0;
		do_join_timer = 1;
	}
	struct mn_worker **pp = &mn_retired_workers;
	while (*pp) {
		struct mn_worker *w = *pp;
		if (__atomic_load_n(&w->done, __ATOMIC_ACQUIRE) &&
		    __atomic_load_n(&w->ht_ready, __ATOMIC_ACQUIRE)) {
			*pp = w->next;
			w->next = join_list;
			join_list = w;
		} else {
			pp = &w->next;
		}
	}
	nx2_mutex_unlock(&mn_lock);
	if (do_join_timer)
		nx2h_thread_join(join_timer);
	while (join_list) {
		struct mn_worker *w = join_list;
		join_list = w->next;
		nx2h_thread_join(w->ht);
		free(w);
	}
}

void nx2_mn_drain_idle(void)
{
	if (__atomic_load_n(&mn_inited, __ATOMIC_ACQUIRE) != 2)
		return;
	nx2_mutex_lock(&mn_lock);
	if (mn_guest_active != 0) {
		nx2_mutex_unlock(&mn_lock);
		nx2_mn_reap_workers();
		return;
	}
	mn_draining = 1;
	__atomic_fetch_add(&mn_ready_seq, 1, __ATOMIC_SEQ_CST);
	__atomic_fetch_add(&mn_timer_seq, 1, __ATOMIC_SEQ_CST);
	nx2_mutex_unlock(&mn_lock);
	nx2h_wake_address(&mn_ready_seq, 1 << 30);
	nx2h_wake_address(&mn_timer_seq, 1);

	for (int i = 0; i < 100; i++) {
		nx2_mn_reap_workers();
		nx2_mutex_lock(&mn_lock);
		int done = (mn_guest_active != 0) ||
			   (mn_active_workers == NULL && mn_retired_workers == NULL && mn_timer_state == 0);
		nx2_mutex_unlock(&mn_lock);
		if (done)
			break;
		nx2h_wake_address(&mn_ready_seq, 1 << 30);
		nx2h_wake_address(&mn_timer_seq, 1);
		nx2h_sleep_ns(5000000); /* 5 ms */
	}
	nx2_mn_reap_workers();
	nx2_mutex_lock(&mn_lock);
	mn_draining = 0;
	nx2_mutex_unlock(&mn_lock);
}

void nx2_mn_stats(struct nx2_mn_stats *out)
{
	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	if (__atomic_load_n(&mn_inited, __ATOMIC_ACQUIRE) != 2)
		return;
	nx2_mutex_lock(&mn_lock);
	out->active_guest = mn_guest_active;
	out->peak_guest = mn_guest_peak;
	out->parked_now = mn_parked_now;
	out->parked_peak = mn_parked_peak;
	out->pool_workers = mn_workers_total;
	out->pool_workers_peak = mn_workers_peak;
	out->parks_total = mn_parks_total;
	out->wakes_total = mn_wakes_total;
	nx2_mutex_unlock(&mn_lock);
}

int nx2_mn_shutdown(void)
{
	if (__atomic_load_n(&mn_inited, __ATOMIC_ACQUIRE) != 2)
		return 0;
	nx2_mutex_lock(&mn_lock);
	mn_stopping = 1;
	__atomic_fetch_add(&mn_ready_seq, 1, __ATOMIC_SEQ_CST);
	__atomic_fetch_add(&mn_timer_seq, 1, __ATOMIC_SEQ_CST);
	nx2_mutex_unlock(&mn_lock);
	nx2h_wake_address(&mn_ready_seq, 1 << 30);
	nx2h_wake_address(&mn_timer_seq, 1);

	/* Wait briefly for all workers to retire and join them so zero Horizon
	 * threads or stacks leak before returning to Sphaira/hbmenu. */
	for (int i = 0; i < 400; i++) {
		nx2_mn_reap_workers();
		nx2_mutex_lock(&mn_lock);
		int left = mn_guest_active || mn_workers_total || mn_active_workers || mn_retired_workers ||
			   mn_timer_state != 0;
		nx2_mutex_unlock(&mn_lock);
		if (!left)
			break;
		nx2h_wake_address(&mn_ready_seq, 1 << 30);
		nx2h_wake_address(&mn_timer_seq, 1);
		nx2h_sleep_ns(5000000); /* 5 ms */
	}
	nx2_mn_reap_workers();
	nx2_mutex_lock(&mn_lock);
	int left = mn_guest_active || mn_workers_total || mn_active_workers || mn_retired_workers ||
		   mn_timer_state != 0;
	nx2_mutex_unlock(&mn_lock);
	if (left) {
		NX2_LOGE(THREAD, 5042, "workers still own guest resources");
		return -1;
	}
	NX2_LOGI(THREAD, 5041,
		 "mn_pool shutdown: peak_guest=%u parked_peak=%u pool_workers_peak=%u parks=%llu wakes=%llu",
		 mn_guest_peak, mn_parked_peak, mn_workers_peak,
		 (unsigned long long)mn_parks_total, (unsigned long long)mn_wakes_total);
	return 0;
}
