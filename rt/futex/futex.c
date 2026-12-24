/* SPDX-License-Identifier: GPL-2.0-or-later
 * futex on the host's address arbiter (Horizon svcWaitForAddress /
 * svcSignalToAddress; the sandbox: the host futex). Waking more threads than
 * asked is always allowed by futex semantics (waiters re-check), so the
 * bitset and requeue variants wake every waiter; never fewer.
 * PI futexes are not supported (ENOSYS, reported once).
 */
#include <stdint.h>
#include "../rt.h"
#include "nx2diag.h"
#include "nx2kernel.h"

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_REQUEUE 3
#define FUTEX_CMP_REQUEUE 4
#define FUTEX_WAKE_OP 5
#define FUTEX_LOCK_PI 6
#define FUTEX_UNLOCK_PI 7
#define FUTEX_TRYLOCK_PI 8
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define FUTEX_WAIT_REQUEUE_PI 11
#define FUTEX_CMP_REQUEUE_PI 12
#define FUTEX_LOCK_PI2 13
#define FUTEX_CMD_MASK 0x7f
#define FUTEX_CLOCK_REALTIME 256
#define ALL (1 << 30)

static int64_t timeout_ns(int cmd, int op, uint64_t utime)
{
	if (!utime)
		return -1;
	const uint64_t *ts = (const uint64_t *)utime;
	int64_t ns = (int64_t)(ts[0] * 1000000000ULL + ts[1]);
	if (cmd == FUTEX_WAIT_BITSET) {   /* absolute */
		int64_t now = (op & FUTEX_CLOCK_REALTIME) ? nx2k_wall_ns() : (int64_t)nx2k_mono_ns();
		ns -= now;
		if (ns < 0)
			ns = 0;
	}
	return ns;
}

/* A pinned host thread sleeps outside LKL. A guest signal changes
 * TIF_SIGPENDING, but does not touch the futex word. Even an explicit wake
 * from a sibling can race the transition into svcWaitForAddress. Bound
 * that window and preserve the original deadline across internal waits. */
static int host_wait(struct nx2_thread *t, uint32_t *addr, uint32_t val, int64_t ns)
{
	const int64_t slice = 100000000;
	uint64_t start = nx2h_monotonic_ns();
	int64_t left = ns;
	for (;;) {
		if (__atomic_load_n(&t->proc->dying, __ATOMIC_ACQUIRE) ||
		    __atomic_load_n(&t->proc->exec_pending, __ATOMIC_ACQUIRE) ||
		    (t->kflags && (*t->kflags & (1UL << 2))))
			return -NX2_EINTR;
		int64_t wait = left < 0 || left > slice ? slice : left;
		/* Preserve the immediate sibling-exit wake in nx2_proc_exit. */
		__atomic_store_n(&t->waiting_on, addr, __ATOMIC_RELEASE);
		int rc = nx2h_wait_on_address(addr, val, wait);
		__atomic_store_n(&t->waiting_on, NULL, __ATOMIC_RELEASE);
		if (rc != NX2H_ETIMEDOUT)
			return 0;
		if (ns >= 0) {
			uint64_t elapsed = nx2h_monotonic_ns() - start;
			if (elapsed >= (uint64_t)ns)
				return -NX2_ETIMEDOUT;
			left = ns - (int64_t)elapsed;
		}
	}
}

long nx2_futex(struct nx2_thread *t, uint32_t *uaddr, int op, uint32_t val, uint64_t utime, uint32_t *uaddr2,
	       uint32_t val3)
{
	int cmd = op & FUTEX_CMD_MASK;
	switch (cmd) {
	case FUTEX_WAIT:
	case FUTEX_WAIT_BITSET: {
		if (__atomic_load_n(uaddr, __ATOMIC_SEQ_CST) != val)
			return -NX2_EAGAIN;
		int64_t ns = timeout_ns(cmd, op, utime);
		uint32_t mask = (cmd == FUTEX_WAIT_BITSET) ? val3 : ~0u;
		if (cmd == FUTEX_WAIT_BITSET && mask == 0)
			return -NX2_EINVAL;
		if (t->mn_managed && !t->pinned_host) {
			long fa[6] = { (long)uaddr, (long)op, (long)val, (long)utime, (long)uaddr2, (long)val3 };
			long pr = nx2_mn_park_futex(t, uaddr, val, ns, mask, fa);
			if (pr != -NX2_ENOSYS)
				return pr;
		}
		return host_wait(t, uaddr, val, ns);
	}
	case FUTEX_WAKE:
	case FUTEX_WAKE_BITSET: {
		int ask = (int)(val > (uint32_t)ALL ? ALL : val);
		uint32_t mask = (cmd == FUTEX_WAKE_BITSET) ? val3 : ~0u;
		if (cmd == FUTEX_WAKE_BITSET && mask == 0)
			return -NX2_EINVAL;
		long woken = nx2_mn_wake_futex(uaddr, ask, mask);
		int rem = (ask == ALL) ? ALL : (ask > (int)woken ? ask - (int)woken : 0);
		if (rem > 0)
			woken += nx2h_wake_address(uaddr, rem);
		return woken;
	}
	case FUTEX_REQUEUE:
	case FUTEX_CMP_REQUEUE:
		if (cmd == FUTEX_CMP_REQUEUE && __atomic_load_n(uaddr, __ATOMIC_SEQ_CST) != val3)
			return -NX2_EAGAIN;
		return nx2_mn_wake_futex(uaddr, ALL, ~0u) + nx2h_wake_address(uaddr, ALL);
	case FUTEX_WAKE_OP: {
		/* *uaddr2 = *uaddr2 OP oparg; wake uaddr; if (old CMP cmparg) wake uaddr2 */
		uint32_t opf = (val3 >> 28) & 0xf, cmp = (val3 >> 24) & 0xf;
		uint32_t oparg = (val3 >> 12) & 0xfff, cmparg = val3 & 0xfff;
		if (opf & 8) {
			oparg = 1u << (oparg & 31);
			opf &= 7;
		}
		uint32_t old = __atomic_load_n(uaddr2, __ATOMIC_SEQ_CST), nv;
		do {
			switch (opf) {
			case 0: nv = oparg; break;
			case 1: nv = old + oparg; break;
			case 2: nv = old | oparg; break;
			case 3: nv = old & ~oparg; break;
			case 4: nv = old ^ oparg; break;
			default: return -NX2_ENOSYS;
			}
		} while (!__atomic_compare_exchange_n(uaddr2, &old, nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
		int ask1 = (int)(val > (uint32_t)ALL ? ALL : val);
		long n = nx2_mn_wake_futex(uaddr, ask1, ~0u);
		int rem1 = (ask1 == ALL) ? ALL : (ask1 > (int)n ? ask1 - (int)n : 0);
		if (rem1 > 0)
			n += nx2h_wake_address(uaddr, rem1);
		int c;
		switch (cmp) {
		case 0: c = old == cmparg; break;
		case 1: c = old != cmparg; break;
		case 2: c = (int)old < (int)cmparg; break;
		case 3: c = (int)old <= (int)cmparg; break;
		case 4: c = (int)old > (int)cmparg; break;
		case 5: c = (int)old >= (int)cmparg; break;
		default: c = 0;
		}
		if (c) {
			int ask2 = (int)(utime > (uint64_t)ALL ? ALL : utime);
			long n2 = nx2_mn_wake_futex(uaddr2, ask2, ~0u);
			int rem2 = (ask2 == ALL) ? ALL : (ask2 > (int)n2 ? ask2 - (int)n2 : 0);
			if (rem2 > 0)
				n2 += nx2h_wake_address(uaddr2, rem2);
			n += n2;
		}
		return n;
	}
	case FUTEX_LOCK_PI:
	case FUTEX_LOCK_PI2: {
		/* Emulate Linux PI-mutex futex word semantics (tid | FUTEX_WAITERS)
		 * on top of Horizon's address arbiter so glibc PTHREAD_PRIO_INHERIT
		 * mutexes (PipeWire, pw-link, libKPipeWire, Qt) work natively. */
		uint32_t self = (uint32_t)(t->tid & 0x3fffffff);
		if (!self)
			self = 1;
		int64_t deadline = -1;
		if (utime) {
			const uint64_t *ts = (const uint64_t *)utime;
			deadline = (int64_t)(ts[0] * 1000000000ULL + ts[1]);
		}
		for (;;) {
			uint32_t cur = __atomic_load_n(uaddr, __ATOMIC_SEQ_CST);
			uint32_t owner = cur & 0x3fffffffu;
			if (owner == 0) {
				uint32_t desired = self | (cur & 0x80000000u);
				if (__atomic_compare_exchange_n(uaddr, &cur, desired, 0,
								__ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
					return 0;
				continue;
			}
			if (owner == self)
				return -35; /* -EDEADLK */
			uint32_t wait_val = cur | 0x80000000u;
			if (wait_val != cur) {
				if (!__atomic_compare_exchange_n(uaddr, &cur, wait_val, 0,
								 __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
					continue;
			}
			int64_t ns = -1;
			if (deadline >= 0) {
				int64_t now = (cmd == FUTEX_LOCK_PI || (op & FUTEX_CLOCK_REALTIME))
						      ? nx2k_wall_ns()
						      : (int64_t)nx2k_mono_ns();
				ns = deadline - now;
				if (ns <= 0)
					return -NX2_ETIMEDOUT;
			}
			int rc = host_wait(t, uaddr, wait_val, ns);
			if (rc)
				return rc;
		}
	}
	case FUTEX_TRYLOCK_PI: {
		uint32_t self = (uint32_t)(t->tid & 0x3fffffff);
		if (!self)
			self = 1;
		uint32_t expected = 0;
		if (__atomic_compare_exchange_n(uaddr, &expected, self, 0,
						__ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
			return 0;
		if ((expected & 0x3fffffffu) == self)
			return -35; /* -EDEADLK */
		return -NX2_EAGAIN;
	}
	case FUTEX_UNLOCK_PI: {
		__atomic_store_n(uaddr, 0u, __ATOMIC_SEQ_CST);
		nx2_mn_wake_futex(uaddr, ALL, ~0u);
		nx2h_wake_address(uaddr, ALL);
		return 0;
	}
	default: {
		static int warned;
		if (!warned++)
			NX2_LOGW(SYS, 9010, "futex op %d not supported", cmd);
		return -NX2_ENOSYS;
	}
	}
}
