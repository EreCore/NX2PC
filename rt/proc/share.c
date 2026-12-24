/* SPDX-License-Identifier: GPL-2.0-or-later
 * Fork children that keep running without exec, by taking turns in memory.
 *
 * All guest processes live in one address space; a fork child runs in its
 * parent's memory (process.c, "fork by snapshot"). Until 0.2.4 the parent
 * waited in fork() until the child exec'd or exited. Programs that need the
 * parent to go on first deadlocked:
 *  - interactive bash (job control): the first child of a pipeline waits on
 *    a pipe until the parent has forked the whole pipeline (PGRP_PIPE),
 *  - pipelines of shell code, e.g. "while ...; done | head": a writer that
 *    fills the pipe waits for a reader the parent has not started yet.
 *
 * Here the processes that share one memory (the owner and the children
 * borrowing it) take turns, as early Unix did by swapping: exactly one, the
 * tenant, has its view of the writable memory in place. A process that
 * blocks in one of the system calls dispatch.c parks lets a waiting one in:
 * the tenant's view is copied aside (its stash), the other's copied back.
 * Parked calls run on bounce buffers, so the kernel never reads or writes
 * guest memory of a process that is not in place; the results go to the
 * guest once the process is the tenant again.
 *
 * Multi-threaded processes take part too (0.4: Qt's QProcess/forkfd child
 * waits on an eventfd the parent writes after fork): such a process is
 * parked as a whole when every thread of it is in a parked or futex call or
 * at the gate of dispatch.c (nx2_try_quiesce); a waiter tries that every
 * 20 ms. Its threads coming back meanwhile wait at the gate and ask for a
 * turn (nx2_share_want). vfork keeps the old way.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../rt.h"
#include "../sync/sync.h"
#include "nx2diag.h"

struct nx2_share {
	struct nx2_mutex lock;
	struct nx2_proc *owner;        /* whose vmas the memory is (a ghost after the owner's exec) */
	struct nx2_proc *tenant;       /* whose view is in place (NULL: no one's) */
	int tenant_parked;             /* the tenant is in a parked system call */
	struct nx2_proc *waiters;      /* FIFO of members that want to run */
	struct nx2_proc *list;         /* every member */
	int members;
	int owner_gone;                /* the owner exited or exec'd: free the memory with the last member */
	uint64_t swaps, retry_ns;
	unsigned retry_ms;
};

enum { SH_NONE, SH_RUNNING, SH_PARKED, SH_WAITING };

static struct nx2_sem *turn(struct nx2_proc *p) { return (struct nx2_sem *)p->tsem; }

int nx2_share_eligible(struct nx2_proc *parent, int vm, int stopped)
{
	struct nx2_proc *owner = nx2_mm_owner(parent);
	return !vm && (parent->nthreads <= 1 || stopped) && !owner->share_off;
}

int nx2_share_active(struct nx2_proc *p)
{
	struct nx2_share *d = p->share;
	return d && __atomic_load_n(&d->members, __ATOMIC_ACQUIRE) > 1;
}

static int ensure_sem(struct nx2_proc *p)
{
	if (!p->tsem) {
		p->tsem = calloc(1, sizeof(struct nx2_sem));
		if (!p->tsem)
			return -1;
		nx2_sem_init(turn(p), 0);
	}
	return 0;
}

static void add_member(struct nx2_share *d, struct nx2_proc *p, int state)
{
	p->share = d;
	p->share_state = state;
	p->share_member_next = d->list;
	d->list = p;
	__atomic_add_fetch(&d->members, 1, __ATOMIC_RELEASE);
}

static void enqueue(struct nx2_share *d, struct nx2_proc *p)
{
	if (p->share_state == SH_WAITING)
		return;   /* already in the queue */
	p->share_next = NULL;
	p->share_state = SH_WAITING;
	struct nx2_proc **q = &d->waiters;
	while (*q)
		q = &(*q)->share_next;
	*q = p;
}

/* puts w's view in place (the previous view must be saved or unneeded) */
static void install(struct nx2_share *d, struct nx2_proc *w, int parked)
{
	if (w->stash) {
		nx2_mm_swap_restore(d->owner, w->stash);
		w->stash = NULL;
	}
	d->tenant = w;
	d->tenant_parked = parked;
	w->share_state = parked ? SH_PARKED : SH_RUNNING;
	if (w->quiesce) {   /* a multi-threaded member: its threads may go on */
		d->tenant_parked = 0;
		w->share_state = SH_RUNNING;
		nx2_unquiesce(w);
	}
	if (w->turn_waiter) {
		w->turn_waiter = 0;
		nx2_sem_up(turn(w));
	}
}

/* lock held: the first waiter gets the memory if the tenant cannot run */
static void handover(struct nx2_share *d)
{
	if (!d->waiters || (d->tenant && !d->tenant_parked))
		return;
	struct nx2_proc *w = d->waiters;
	struct nx2_proc *old = d->tenant;
	uint64_t t0 = nx2h_monotonic_ns();
	if (old) {
		if (t0 < d->retry_ns)
			return;
		old->stash = nx2_mm_snapshot(d->owner);
		if (!old->stash) {
			d->retry_ms = !d->retry_ms ? 20 : d->retry_ms < 160 ? d->retry_ms * 2 : 200;
			d->retry_ns = nx2h_monotonic_ns() + d->retry_ms * 1000000ULL;
			if (d->retry_ms == 20)
				NX2_LOGW(PROC, 8061, "share: no memory to swap out pid %d; pid %d keeps waiting", old->pid, w->pid);
			return;   /* the old tenant keeps the memory; tried again at the next park */
		}
		old->share_state = SH_PARKED;
	}
	d->retry_ms = 0;
	d->retry_ns = 0;
	d->waiters = w->share_next;
	w->share_next = NULL;
	w->share_state = SH_RUNNING;
	install(d, w, 0);
	d->swaps++;
	NX2_LOGD(PROC, 8062, "share: pid %d in place of pid %d (%.2f ms, swap %llu)", w->pid, old ? old->pid : 0,
		 (nx2h_monotonic_ns() - t0) / 1e6, (unsigned long long)d->swaps);
}

/* A wait4 entered by a multithreaded parent remains Q_SAFE even if all
 * its siblings exit. Recheck the states under the process lock instead of
 * assuming that a now-single-threaded tenant used explicit share_park. */
static void try_park_tenant(struct nx2_share *d)
{
	struct nx2_proc *t = d->tenant;
	if (!t || d->tenant_parked || !d->waiters ||
	    (d->retry_ns && nx2h_monotonic_ns() < d->retry_ns))
		return;
	if (!nx2_try_quiesce(t)) {
		d->tenant_parked = 1;
		t->share_state = SH_PARKED;
		handover(d);
		if (d->tenant == t) {   /* no room to save it: it goes on */
			d->tenant_parked = 0;
			t->share_state = SH_RUNNING;
			nx2_unquiesce(t);
		}
	}
}

/* lock held, no tenant: a waiter, else a parked member (its call works on
 * bounce buffers, so its view can go back in any time) */
static void refill(struct nx2_share *d)
{
	if (d->tenant)
		return;
	if (d->waiters) {
		handover(d);
		return;
	}
	for (struct nx2_proc *m = d->list; m; m = m->share_member_next)
		if (m->share_state == SH_PARKED && m->stash) {
			install(d, m, 1);
			return;
		}
}

int nx2_share_fork(struct nx2_proc *parent, struct nx2_proc *child, void *parent_view)
{
	struct nx2_proc *owner = nx2_mm_owner(parent);
	if (ensure_sem(parent) || ensure_sem(child) || ensure_sem(owner))
		return -1;
	if (!owner->share) {
		struct nx2_share *nd = calloc(1, sizeof(*nd));
		if (!nd)
			return -1;
		nx2_mutex_init(&nd->lock, 0);
		nd->owner = owner;
		nd->tenant = owner;
		add_member(nd, owner, SH_RUNNING);
	}
	struct nx2_share *d = owner->share;
	nx2_mutex_lock(&d->lock);
	if (parent->share != d)   /* a borrowing child of an earlier, old-style fork */
		add_member(d, parent, SH_RUNNING);
	add_member(d, child, SH_RUNNING);
	/* the child goes on with the memory as it is; the parent's view is
	 * the snapshot just taken, and it waits for its turn (a multi-threaded
	 * parent's other threads wait at the gate, quiesced by the fork) */
	parent->stash = parent_view;
	d->tenant = child;
	d->tenant_parked = 0;
	parent->turn_waiter = 1;
	enqueue(d, parent);
	nx2_mutex_unlock(&d->lock);
	return 0;
}

void nx2_share_wait_turn(struct nx2_proc *p)
{
	uint64_t t0 = nx2h_monotonic_ns();
	int warned = 0;
	while (nx2_sem_down_timeout(turn(p), 20000000LL) != 0) {
		struct nx2_share *d = p->share;
		if (d) {
			nx2_mutex_lock(&d->lock);
			if (d->tenant_parked)
				handover(d);
			else
				try_park_tenant(d);
			nx2_mutex_unlock(&d->lock);
		}
		if (nx2h_monotonic_ns() - t0 > 5000000000ULL && !warned++) {
			/* The outgoing tenant may exec or leave during diagnostics. */
			if (d)
				nx2_mutex_lock(&d->lock);
			struct nx2_proc *ten = d ? d->tenant : NULL;
			int ten_pid = ten ? ten->pid : 0;
			int parked = d && d->tenant_parked;
			long bnr = -1;
			uint32_t bst = 0;
			int btid = 0;
			if (ten && ten->lock && nx2_mutex_trylock((struct nx2_mutex *)ten->lock)) {
				for (struct nx2_thread *o = ten->threads; o; o = o->next_in_proc) {
					uint32_t s = __atomic_load_n(&o->qstate, __ATOMIC_ACQUIRE);
					if (s == Q_USER || s == Q_UNSAFE) {
						btid = o->tid; bst = s; bnr = o->cur_nr; break;
					}
				}
				nx2_mutex_unlock((struct nx2_mutex *)ten->lock);
			}
			if (d)
				nx2_mutex_unlock(&d->lock);
			NX2_LOGW(PROC, 8063, "share: pid %d waits %.0f s for its turn (tenant pid %d, %s, busy tid=%d st=%u nr=%ld)", p->pid,
				 (nx2h_monotonic_ns() - t0) / 1e9, ten_pid,
				 parked ? "parked" : "running", btid, bst, bnr);
		}
	}
}

void nx2_share_want(struct nx2_proc *p)
{
	struct nx2_share *d = p->share;
	if (!d)
		return;
	nx2_mutex_lock(&d->lock);
	if (d->tenant != p && p->stash) {
		enqueue(d, p);
		if (!d->tenant)
			refill(d);
		else if (d->tenant_parked)
			handover(d);
		else
			try_park_tenant(d);
	}
	nx2_mutex_unlock(&d->lock);
}

void nx2_share_park(struct nx2_proc *p)
{
	struct nx2_share *d = p->share;
	if (!d)
		return;
	nx2_mutex_lock(&d->lock);
	if (d->tenant == p) {
		d->tenant_parked = 1;
		p->share_state = SH_PARKED;
		handover(d);
	}
	nx2_mutex_unlock(&d->lock);
}

void nx2_share_unpark(struct nx2_proc *p)
{
	struct nx2_share *d = p->share;
	if (!d)
		return;
	nx2_mutex_lock(&d->lock);
	if (d->tenant == p) {
		d->tenant_parked = 0;
		p->share_state = SH_RUNNING;
		nx2_mutex_unlock(&d->lock);
		return;
	}
	p->turn_waiter = 1;
	enqueue(d, p);
	if (!d->tenant)
		refill(d);
	else if (d->tenant_parked)
		handover(d);
	else
		try_park_tenant(d);
	nx2_mutex_unlock(&d->lock);
	nx2_share_wait_turn(p);
}

/* p stops taking part; returns 1 if p was the last member of an owner that is gone */
static int leave_locked(struct nx2_share *d, struct nx2_proc *p)
{
	for (struct nx2_proc **q = &d->waiters; *q; q = &(*q)->share_next)
		if (*q == p) {
			*q = p->share_next;
			break;
		}
	for (struct nx2_proc **q = &d->list; *q; q = &(*q)->share_member_next)
		if (*q == p) {
			*q = p->share_member_next;
			break;
		}
	if (p->stash) {
		nx2_mm_swap_free(p->stash);
		p->stash = NULL;
	}
	p->share_state = SH_NONE;
	p->share = NULL;
	int left = __atomic_sub_fetch(&d->members, 1, __ATOMIC_RELEASE);
	if (d->tenant == p) {
		d->tenant = NULL;
		refill(d);
	}
	return left == 0;
}

static void finish(struct nx2_share *d)
{
	/* no member left: the memory (and the domain) go */
	struct nx2_proc *owner = d->owner;
	NX2_LOGD(PROC, 8064, "share: domain of pid %d ends after %llu swaps%s", owner->pid,
		 (unsigned long long)d->swaps, d->owner_gone ? ", memory freed" : "");
	owner->share = NULL;
	if (d->owner_gone) {
		nx2_mm_free_all(owner);
		if (owner->ghost) {
			free(owner->lock);
			free(owner);
		}
	}
	free(d);
}

void nx2_share_leave(struct nx2_proc *p)
{
	struct nx2_share *d = p->share;
	if (!d)
		return;
	nx2_mutex_lock(&d->lock);
	int last = leave_locked(d, p);
	nx2_mutex_unlock(&d->lock);
	if (last)
		finish(d);
}

int nx2_share_owner_exit(struct nx2_proc *p)
{
	struct nx2_share *d = p->share;
	if (!d || d->owner != p)
		return 0;
	nx2_mutex_lock(&d->lock);
	d->owner_gone = 1;
	int last = leave_locked(d, p);
	if (!last)
		p->share = d;   /* a child that forks again finds this domain; a second one
				 * would count the ended owner and never free the memory */
	nx2_mutex_unlock(&d->lock);
	if (last) {
		d->owner_gone = 0;   /* the caller frees the memory itself */
		p->share = NULL;
		free(d);
		return 0;
	}
	NX2_LOGI(PROC, 8065, "share: pid %d ended; its memory stays for the children that use it", p->pid);
	return 1;
}

int nx2_share_owner_exec(struct nx2_proc *p)
{
	struct nx2_share *d = p->share;
	if (!d || d->owner != p || __atomic_load_n(&d->members, __ATOMIC_ACQUIRE) <= 1) {
		if (d && d->owner == p) {   /* alone: the domain simply ends */
			p->share = NULL;
			p->share_state = SH_NONE;
			free(d);
		}
		return 0;
	}
	/* the children keep the old memory: it moves to a ghost owner */
	struct nx2_proc *g = calloc(1, sizeof(*g));
	if (!g)
		return -1;
	g->lock = calloc(1, sizeof(struct nx2_mutex));
	if (!g->lock) {
		free(g);
		return -1;
	}
	nx2_mutex_init((struct nx2_mutex *)g->lock, 1);
	nx2_mutex_lock(&d->lock);
	g->pid = p->pid;
	g->ghost = 1;
	g->vmas = p->vmas;
	g->images = p->images;
	g->brk_start = p->brk_start;
	g->brk_cur = p->brk_cur;
	g->brk_end = p->brk_end;
	g->mmap_hint = p->mmap_hint;
	g->borrowed_by = p->borrowed_by;
	nx2_mm_views_move(p, g);
	snprintf(g->exe, sizeof(g->exe), "%s", p->exe);
	p->vmas = NULL;
	p->images = NULL;
	p->brk_start = p->brk_cur = p->brk_end = 0;
	p->borrowed_by = 0;
	d->owner = g;
	g->share = d;
	for (struct nx2_proc *m = d->list; m; m = m->share_member_next)
		if (m->borrow == p)
			m->borrow = g;
	d->owner_gone = 1;
	int last = leave_locked(d, p);
	int children = d->members;
	nx2_mutex_unlock(&d->lock);
	NX2_LOGI(PROC, 8066, "share: pid %d execs; its old memory stays for %d children", p->pid, children);
	if (last)
		finish(d);
	return 1;
}
