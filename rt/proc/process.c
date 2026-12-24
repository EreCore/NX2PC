/* SPDX-License-Identifier: GPL-2.0-or-later
 * Guest processes: fork, vfork/posix_spawn, execve, exit.
 *
 * Every guest process and thread has a kernel task of its own (LKL with
 * kernel/patches/0002), so descriptors, credentials, ids, sessions and
 * wait() are Linux's. Memory is the runtime's, and all processes share one
 * address space without an MMU to give a child copies. Hence:
 *
 *  vfork, posix_spawn (CLONE_VM|CLONE_VFORK): exactly Linux's semantics - the
 *    child runs in the parent's memory, the parent waits until it execs or
 *    exits.
 *  fork: "fork by snapshot". The parent's writable memory is copied aside,
 *    the child runs in the parent's memory, the parent waits; when the child
 *    execs (into memory of its own) or exits, the parent's memory is copied
 *    back and the parent continues. Correct for the fork-then-exec pattern
 *    and for children that exit; a child that keeps running without exec
 *    keeps its parent waiting (reported after 5 s). A multi-threaded parent
 *    must stop before the snapshot: child-side atfork handlers can change
 *    the parent's heap, TLS and library state even before the first exec.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>

#include "../rt.h"
#include "../sync/sync.h"
#include "nx2diag.h"
#include "nx2trace.h"
#include "nx2kernel.h"

#define CSIGNAL 0xff
#define CLONE_VM 0x100
#define CLONE_FS 0x200
#define CLONE_FILES 0x400
#define CLONE_SIGHAND 0x800
#define CLONE_PIDFD 0x1000
#define CLONE_VFORK 0x4000
#define CLONE_PARENT 0x8000
#define CLONE_THREAD 0x10000
#define CLONE_SYSVSEM 0x40000
#define CLONE_SETTLS 0x80000
#define CLONE_PARENT_SETTID 0x100000
#define CLONE_CHILD_CLEARTID 0x200000
#define CLONE_CHILD_SETTID 0x1000000
/* CLONE_NEWNS, NEWCGROUP, NEWUTS, NEWIPC, NEWUSER, NEWPID, NEWNET (NEWTIME,
 * 0x80, exists only for clone3, which is ENOSYS; in clone it is in CSIGNAL) */
#define CLONE_NEW_ANY (0x00020000L | 0x02000000L | 0x04000000L | 0x08000000L | 0x10000000L | 0x20000000L | \
		       0x40000000L)

struct nx2_proc *nx2_mm_owner(struct nx2_proc *p) { return p->borrow ? p->borrow : p; }

/* host threads guest threads leave to LKL's kernel threads (its workqueues
 * start workers on demand), and how long a new guest thread waits at the
 * limit (nx2_sys_clone) */
#define KERNEL_ROOM 1
#define THREAD_WAIT_S 2

static int guest_thread_room(void)
{
	int limit = nx2h_info()->thread_limit;
	if (limit <= KERNEL_ROOM)
		return 1;   /* unknown limit: the host decides */
	struct nx2h_stats s;
	nx2h_stats(&s);
	return s.threads < limit - KERNEL_ROOM;
}

/* every live guest thread, for the watchdog's report */
#define MAX_LIVE 2048
static struct nx2_thread *live[MAX_LIVE];
static struct nx2_mutex live_lock;
/* Zero initialization is a valid, unlocked nonrecursive mutex. */
#ifdef NX2_SIM
static nx2h_thread_t live_host[MAX_LIVE];
#endif

static void live_add(struct nx2_thread *t)
{
	nx2_mutex_lock(&live_lock);
	for (int i = 0; i < MAX_LIVE; i++)
		if (!live[i]) {
			live[i] = t;
#ifdef NX2_SIM
			live_host[i] = t->mn_managed ? 0 : nx2h_thread_self();
#endif
			break;
		}
	nx2_mutex_unlock(&live_lock);
}

void nx2_thread_live_add(struct nx2_thread *t)
{
	live_add(t);
}

static void live_del(struct nx2_thread *t)
{
	nx2_mutex_lock(&live_lock);
	for (int i = 0; i < MAX_LIVE; i++)
		if (live[i] == t)
			live[i] = NULL;
	nx2_mutex_unlock(&live_lock);
}

int nx2_live_counts(int *processes)
{
	/* One HUD reader. Count distinct TGIDs even when the leader exited. */
	static int pids[MAX_LIVE];
	int n = 0, threads = 0;
	if (!nx2_mutex_trylock(&live_lock))
		return -1;
	for (int i = 0; i < MAX_LIVE; i++)
		if (live[i])
			pids[threads++] = live[i]->proc->pid;
	nx2_mutex_unlock(&live_lock);
	for (int i = 0; i < threads; i++) {
		int j = 0;
		while (j < n && pids[j] != pids[i])
			j++;
		if (j == n)
			pids[n++] = pids[i];
	}
	*processes = n;
	return threads;
}

uint64_t nx2_live_syscalls(void)
{
	uint64_t n = 0;
	nx2_mutex_lock(&live_lock);
	for (int i = 0; i < MAX_LIVE; i++)
		if (live[i])
			n += live[i]->syscalls;
	nx2_mutex_unlock(&live_lock);
	return n;
}

void nx2_dump_threads(const char *why)
{
	if (!nx2_mutex_trylock(&live_lock)) {
		NX2_LOGW(WATCHDOG, 12002, "%s: live thread table busy", why);
		return;
	}
	for (int i = 0; i < MAX_LIVE; i++) {
		struct nx2_thread *t = live[i];
		if (!t)
			continue;
		NX2_LOGW(WATCHDOG, 12001, "%s: pid %d tid %d (%s) in syscall %ld, %llu syscalls, borrow=%d borrowed_by=%d host=%#llx",
			 why, t->proc->pid, t->tid, t->proc->exe, t->cur_nr, (unsigned long long)t->syscalls,
			 t->proc->borrow ? t->proc->borrow->pid : 0, t->proc->borrowed_by,
			 (unsigned long long)__atomic_load_n(&t->bound_host, __ATOMIC_RELAXED));
	}
	nx2_mutex_unlock(&live_lock);
}

/* CPU use over ms milliseconds as text, the busiest threads first: guest
 * threads by process and thread id, host threads by their start function
 * (offset in the program, for addr2line). A pool worker's time counts for
 * the guest thread it runs at the second sample. */
int nx2_threads_computing(nx2h_thread_t *out, int max)
{
	int n = 0;
	uint64_t now = nx2h_monotonic_ns();
	nx2_mutex_lock(&live_lock);
	for (int i = 0; i < MAX_LIVE && n < max; i++)
		if (live[i] && nx2_turns_computes(live[i], now))
			out[n++] = __atomic_load_n(&live[i]->bound_host, __ATOMIC_RELAXED);
	nx2_mutex_unlock(&live_lock);
	return n;
}

int nx2_cpu_top(int ms, char *out, size_t size)
{
	enum { MAXT = 256 };
	struct nx2h_thread_cpu *a = malloc(2 * MAXT * sizeof(*a)), *b = a + MAXT;
	if (!a)
		return -1;
	uint64_t t0 = nx2h_monotonic_ns();
	int na = nx2h_threads_cpu(a, MAXT);
	nx2h_sleep_ns((uint64_t)ms * 1000000ULL);
	int nb = nx2h_threads_cpu(b, MAXT);
	uint64_t dt = nx2h_monotonic_ns() - t0;
	for (int i = 0; i < nb; i++) {
		uint64_t before = 0;
		for (int k = 0; k < na; k++)
			if (a[k].id == b[i].id)
				before = a[k].ns;
		b[i].ns = b[i].ns > before ? b[i].ns - before : 0;
	}
	for (int i = 1; i < nb; i++)   /* few entries */
		for (int k = i; k > 0 && b[k].ns > b[k - 1].ns; k--) {
			struct nx2h_thread_cpu t = b[k];
			b[k] = b[k - 1];
			b[k - 1] = t;
		}
	size_t n = 0;
	double sum = 0;
	nx2_mutex_lock(&live_lock);
	for (int i = 0; i < nb; i++) {
		double pct = 100.0 * (double)b[i].ns / (double)dt;
		sum += pct;
		if (i >= 40 || pct < 0.2 || n + 200 > size)
			continue;
		struct nx2_thread *g = NULL;
		for (int k = 0; k < MAX_LIVE && !g; k++)
			if (live[k] && __atomic_load_n(&live[k]->bound_host, __ATOMIC_RELAXED) == b[i].id)
				g = live[k];
		if (g)
			n += (size_t)snprintf(out + n, size - n, "%5.1f%% pid %d tid %d %s syscall=%ld\n", pct, g->proc->pid,
					      g->tid, g->proc->exe, g->cur_nr);
		else
			n += (size_t)snprintf(out + n, size - n, "%5.1f%% host fn=%#llx\n", pct,
					      (unsigned long long)(b[i].fn - (uint64_t)(uintptr_t)nx2_cpu_top));
	}
	nx2_mutex_unlock(&live_lock);
	snprintf(out + n, size - n, "%5.1f%% total of %d threads (100%% = one core), host fn relative to nx2_cpu_top\n", sum, nb);
	free(a);
	return 0;
}

/* guest threads per process (where the host's thread budget went) */
static void dump_counts(const char *why, int names)
{
	struct nx2_proc *seen[256];
	int count[256], n = 0, total = 0;
	if (!nx2_mutex_trylock(&live_lock))
		return;
	for (int i = 0; i < MAX_LIVE; i++) {
		struct nx2_thread *t = live[i];
		if (!t)
			continue;
		total++;
		int j = 0;
		while (j < n && seen[j] != t->proc)
			j++;
		if (j == n) {
			if (n == 256)
				continue;
			seen[n] = t->proc;
			count[n++] = 0;
		}
		count[j]++;
	}
	for (int j = 0; j < n; j++)
		NX2_LOGW(WATCHDOG, 12003, "%s: pid %d (%s) %d thread(s)", why, seen[j]->pid, seen[j]->exe, count[j]);
	NX2_LOGW(WATCHDOG, 12003, "%s: %d guest threads in %d processes", why, total, n);
	if (!names) {
		nx2_mutex_unlock(&live_lock);
		return;
	}
	/* the names of the threads of the bigger processes (from the kernel's
	 * tasks, read after the lock: prctl(PR_SET_NAME) names pools there) */
	int pids[MAX_LIVE], tids[MAX_LIVE];
	int ntids = 0;
	for (int j = 0; j < n; j++) {
		if (count[j] < 8)
			continue;
		for (int i = 0; i < MAX_LIVE; i++)
			if (live[i] && live[i]->proc == seen[j]) {
				pids[ntids] = seen[j]->pid;
				tids[ntids++] = live[i]->tid;
			}
	}
	nx2_mutex_unlock(&live_lock);
	char line[480];
	size_t len = 0;
	for (int i = 0; i < ntids; i++) {
		char path[64], name[20];
		snprintf(path, sizeof(path), "/proc/%d/task/%d/comm", pids[i], tids[i]);
		int fd = (int)lkl_sys_open(path, LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
		long r = fd >= 0 ? lkl_sys_read(fd, name, sizeof(name) - 1) : -1;
		if (fd >= 0)
			lkl_sys_close(fd);
		if (r > 0) {
			name[r] = 0;
			name[strcspn(name, "\n")] = 0;
			if (len + strlen(name) + 2 >= sizeof(line)) {
				NX2_LOGW(WATCHDOG, 12004, "%s: pid %d threads: %s", why, pids[i], line);
				len = 0;
			}
			len += (size_t)snprintf(line + len, sizeof(line) - len, "%s%s", len ? "," : "", name);
		}
		if (len && (i == ntids - 1 || pids[i + 1] != pids[i])) {
			NX2_LOGW(WATCHDOG, 12004, "%s: pid %d threads: %s", why, pids[i], line);
			len = 0;
		}
	}
}

void nx2_dump_host_counts(const char *why)
{
	dump_counts(why, 0);
}

/* memory per process (owners only: fork children in their parent's memory
 * are part of it); programs below min_mib are summed up */
void nx2_dump_memory(const char *why, int min_mib)
{
	struct nx2_proc *seen[256];
#ifdef NX2_SIM
	uint64_t cpu_ns[256] = {0};
#endif
	int n = 0;
	if (!nx2_mutex_trylock(&live_lock)) {
		NX2_LOGW(WATCHDOG, 12002, "%s: live thread table busy", why);
		return;
	}
	for (int i = 0; i < MAX_LIVE && n < 256; i++) {
		struct nx2_thread *t = live[i];
		if (!t || t->proc->borrow)
			continue;
		int k = 0;
		while (k < n && seen[k] != t->proc)
			k++;
		if (k == n)
			seen[n++] = t->proc;
#ifdef NX2_SIM
		/* live_lock keeps the pthread handle valid until the sample. */
		if (live_host[i])
			cpu_ns[k] += nx2h_thread_cpu_ns(live_host[i]);
#endif
	}
	uint64_t rest = 0, total = 0;
	int rest_n = 0, skipped = 0;
	for (int i = 0; i < n; i++) {
		uint64_t im, d;
		int ni;
		if (nx2_mm_usage_try(seen[i], &im, &d, &ni) != 0) {
			skipped++;
			continue;
		}
		total += im + d;
		if ((im + d) >> 20 < (uint64_t)min_mib) {
			rest += im + d;
			rest_n++;
			continue;
		}
		NX2_LOGI(MEM, 3060, "%s: pid %d %s: %llu MiB (images %d, %llu MiB; data %llu MiB)", why, seen[i]->pid,
			 seen[i]->exe, (unsigned long long)((im + d) >> 20), ni, (unsigned long long)(im >> 20),
			 (unsigned long long)(d >> 20));
#ifdef NX2_SIM
		NX2_LOGI(PROC, 8060, "%s: pid %d %s: live threads CPU %.3f ms", why,
			 seen[i]->pid, seen[i]->exe, cpu_ns[i] / 1e6);
#endif
	}
	nx2_mutex_unlock(&live_lock);
	NX2_LOGI(MEM, 3061, "%s: %d processes, %llu MiB in all (%d smaller ones: %llu MiB%s)", why, n,
		 (unsigned long long)(total >> 20), rest_n, (unsigned long long)(rest >> 20),
		 skipped ? "; some mm locks busy" : "");
	nx2_mm_report_shared();
}

static long kcall(long nr, long a0, long a1)
{
	long a[6] = { a0, a1, 0, 0, 0, 0 };
	return lkl_syscall(nr, a);
}

static int signal_guests(int sid, int sig)
{
	/* A PTY shell can start a Linux session of its own. The inherited mark
	 * keeps it in the host-managed session even if its parent exits. */
	int pids[MAX_LIVE], n = 0;
	nx2_mutex_lock(&live_lock);
	for (int i = 0; i < MAX_LIVE; i++) {
		if (live[i] && (!sid || live[i]->proc->managed_session == sid)) {
			int pid = live[i]->proc->pid;
			if (pid <= 0)
				continue;
			int j = 0;
			while (j < n && pids[j] != pid)
				j++;
			if (j == n)
				pids[n++] = pid;
		}
	}
	nx2_mutex_unlock(&live_lock);
	if (sig)
		for (int i = 0; i < n; i++) {
			lkl_sys_kill(pids[i], sig);
			nx2_mn_wake_pid(pids[i]);
		}
	return n;
}

int nx2_signal_session(int sid, int sig)
{
	return sid > 0 ? signal_guests(sid, sig) : 0;
}

int nx2_thread_bind_kernel(struct nx2_thread *t)
{
	if (t->clone_parent) {
		int pid = lkl_task_clone_from(t->clone_parent, (unsigned long)t->clone_flags);
		if (pid < 0) {
			NX2_LOGW(PROC, 8041, "kernel task clone from %d failed: %d", t->clone_parent, pid);
			return pid;
		}
		t->clone_parent = 0;
	}
	t->tid = (int)lkl_sys_gettid();
	t->kflags = (volatile unsigned long *)kcall(NX2K_SYS_FLAGS_ADDR, 0, 0);
	return 0;
}

/* ---- leaving ---- */
/* The child has memory of its own now (exec) or is gone: the process that
 * forked it - not necessarily the memory's owner, forks nest - goes on. */
static void release_parent(struct nx2_proc *p)
{
	if (p->borrow && p->share) {   /* taking turns (share.c): no parent waits on it */
		__atomic_fetch_sub(&p->borrow->borrowed_by, 1, __ATOMIC_SEQ_CST);
		nx2_share_leave(p);
		p->borrow = NULL;
		p->forker = NULL;
		return;
	}
	if (p->borrow) {
		struct nx2_proc *par = p->forker;
		p->borrow = NULL;
		p->forker = NULL;
		nx2_sem_up((struct nx2_sem *)par->released);
	}
}

void nx2_thread_exit(struct nx2_thread *t, int code)
{
	/* A fork child in its parent's memory leaves alone what fork gave it:
	 * for the parent that is its own thread. The threads it made itself are
	 * its own. Until 0.5.5 nobody could wait for them, and each one nobody
	 * waited for lost its stack of 8 MiB (services: gpg-agent, multiprocessing). */
	if (t->clear_child_tid && (!t->proc->borrow || (t->clone_flags & CLONE_THREAD))) {
		volatile uint32_t *w = (volatile uint32_t *)t->clear_child_tid;
		__atomic_store_n(w, 0u, __ATOMIC_SEQ_CST);
		nx2_mn_wake_futex((uint32_t *)w, 1 << 30, ~0u);
		nx2h_wake_address(w, 1 << 30);
	}
	t->exit_code = code;
	longjmp(t->exit_jb, 1);
}

/* the whole process: other threads leave at their next system call */
void nx2_proc_exit(struct nx2_thread *t, int wait_status)
{
	struct nx2_proc *p = t->proc;
	p->exit_status = wait_status;
	__atomic_store_n(&p->dying, 1, __ATOMIC_SEQ_CST);
	int others = 0;
	nx2_mutex_lock(p->lock);
	for (struct nx2_thread *o = p->threads; o; o = o->next_in_proc)
		if (o != t) {
			others++;
			if (o->waiting_on)
				nx2h_wake_address(o->waiting_on, 1 << 30);
		}
	nx2_mutex_unlock(p->lock);
	if (others)
		nx2_mn_wake_proc(p);
	/* threads blocked in a system call of the kernel (ppoll, read, ...)
	 * only notice the exit when the kernel interrupts them: group exit with
	 * this status and SIGKILL for the others (patch 0008) */
	if (others) {
		long za[6] = { wait_status, 0, 0, 0, 0, 0 };
		long n = lkl_syscall(252 /* nx2_zap_threads */, za);
		NX2_LOGD(PROC, 8031, "pid %d exits with %d other threads (%ld interrupted)", p->pid, others, n);
	}
	nx2_thread_exit(t, wait_status);
}

/* Lock-free guest fault classifier called from Horizon's exception handler or
 * the simulator's signal handler. Must not touch TLS, locks, heap or stdio. */
static int guest_fault_hook(struct nx2h_fault_ctx *ctx,
			    uint64_t *out_host_sp, uint64_t *out_host_tp,
			    void (**out_fn)(void *), void **out_arg,
			    nx2h_fault_tramp_fn *out_tramp)
{
	struct nx2_thread *t = nx2_thread_by_key(ctx->host_key);
	if (!t)
		return 0;
	/* Keep the guest context even when a host call faults. */
	ctx->trace = t->trace;
	if (out_host_tp)
		*out_host_tp = t->f.host_tp;
	/* Only isolate faults that occurred while executing pure guest user code
	 * (zero host/runtime/LKL locks held) and never recurse during recovery. */
	if (!__atomic_load_n(&t->in_guest, __ATOMIC_ACQUIRE))
		return 0;
	if (!t->f.host_sp)
		return 0;
	if (__atomic_exchange_n(&t->in_fault_recovery, 1, __ATOMIC_ACQ_REL))
		return 0;
	__atomic_store_n(&t->in_guest, 0, __ATOMIC_RELEASE);
	t->fault_ctx = *ctx;
	*out_host_sp = t->f.host_sp;
	*out_host_tp = t->f.host_tp;
	*out_fn = nx2_guest_fault_recover;
	*out_arg = t;
	*out_tramp = nx2_fault_switch_and_recover;
	return 1;
}

void nx2_fault_isolation_init(void)
{
	static volatile int registered;
	if (!__atomic_exchange_n(&registered, 1, __ATOMIC_ACQ_REL))
		nx2h_set_guest_fault_handler(guest_fault_hook);
}

/* Runs on the faulting guest thread's host stack with host TLS restored.
 * Logs full forensic info and terminates ONLY the faulting guest process so
 * KDE Plasma, other guest apps, LKL and the host Switch 2 game keep running. */
void nx2_guest_fault_recover(void *arg)
{
	struct nx2_thread *t = arg;
	struct nx2_proc *p = t->proc;
	const struct nx2h_fault_ctx *fc = &t->fault_ctx;
	int sig = (fc->sig > 0 && fc->sig < 64) ? fc->sig : 11;
	char obj[192] = "<unknown>";
	uint64_t off = 0;
	nx2_mm_describe_pc(p, fc->pc, obj, sizeof(obj), &off);
	char trace[384];
	nx2h_trace_format(trace, sizeof(trace), &fc->trace);
	NX2_LOGE(CRASH, 9010,
		 "guest fault isolated: sig=%d desc=%#x esr=%#x "
		 "pc=%#llx (%.96s+%#llx) far=%#llx lr=%#llx sp=%#llx x0=%#llx x16=%#llx %s",
		 sig, fc->error_desc, fc->esr, (unsigned long long)fc->pc, obj, (unsigned long long)off,
		 (unsigned long long)fc->far, (unsigned long long)fc->lr, (unsigned long long)fc->sp,
		 (unsigned long long)fc->x0, (unsigned long long)fc->x16, trace);
	nx2diag_flush(1);
	nx2_proc_exit(t, sig & 0x7f);
}

/* After nx2_run_thread returned on the host thread that ran t. */
static void thread_gone(struct nx2_thread *t, int last)
{
	struct nx2_proc *p = t->proc;
	if (last) {
		nx2_signal_ending(t);
		release_parent(p);
		if (!p->borrow && !nx2_share_owner_exit(p))
			nx2_mm_free_all(p);
		NX2_LOGI(PROC, 8030, "pid %d (%s) ended, status %#x, %llu syscalls in its last thread", p->pid,
			 p->exe, p->exit_status, (unsigned long long)t->syscalls);
		/* Close every descriptor with an ordinary system call first: the
		 * final close of a file may wait for I/O, which do_exit() on a host
		 * task must not do (lkl_task_exit leaves at its first schedule()). */
		long cr[6] = { 0, ~0L & 0xffffffffL, 0, 0, 0, 0 };
		lkl_syscall(436 /* close_range */, cr);
		lkl_task_exit(p->exit_status, 1);
	} else {
		lkl_task_exit(t->exit_code << 8, 0);
	}
}

/* ---- finished host threads are joined, or Horizon keeps their kernel
 * objects and the thread limit (0x10801) runs out after some hundred
 * processes ---- */
struct reap { nx2h_thread_t h; volatile int done; int session; struct reap *next; };
static struct reap *reap_list;
static struct nx2_mutex reap_lock;

static struct reap *reap_new(void)
{
	return calloc(1, sizeof(struct reap));
}

static void reap_add(struct reap *r, nx2h_thread_t h)
{
	r->h = h;
	nx2_mutex_lock(&reap_lock);
	r->next = reap_list;
	reap_list = r;
	nx2_mutex_unlock(&reap_lock);
}

int nx2_reap_threads(void)
{
	int n = 0;
	nx2_mutex_lock(&reap_lock);
	struct reap **pp = &reap_list, *done = NULL;
	while (*pp) {
		struct reap *r = *pp;
		if (__atomic_load_n(&r->done, __ATOMIC_ACQUIRE)) {
			*pp = r->next;
			r->next = done;
			done = r;
		} else {
			pp = &r->next;
		}
	}
	nx2_mutex_unlock(&reap_lock);
	while (done) {
		struct reap *r = done;
		done = r->next;
		nx2h_thread_join(r->h);   /* it has finished or is about to */
		free(r);
		n++;
	}
	nx2_mn_reap_workers();
	return n;
}

/* Final shutdown only, after admission of top-level sessions has stopped.
 * A shell may have exited before its descendants or a pending clone. */
int nx2_guest_drain(int limit_ms)
{
	for (int i = 0; !i || i < limit_ms / 20; i++) {
		nx2_reap_orphans();
		nx2_reap_threads();
		int live_count = signal_guests(0, i % 10 == 0 ? 9 : 0);
		nx2_mutex_lock(&reap_lock);
		int pending = reap_list != NULL;
		nx2_mutex_unlock(&reap_lock);
		struct nx2_mn_stats stats;
		nx2_mn_stats(&stats);
		if (!live_count && !pending && !stats.active_guest) {
			nx2_turns_stop();
			nx2_mm_forget_strays();
			return nx2_mn_shutdown();
		}
		nx2h_sleep_ns(20000000);
	}
	NX2_LOGE(THREAD, 5043, "guest drain timed out");
	return -1;
}

int nx2_session_pending(int session)
{
	int pending = 0;
	nx2_mutex_lock(&reap_lock);
	for (const struct reap *r = reap_list; r; r = r->next) {
		if (__atomic_load_n(&r->session, __ATOMIC_RELAXED) == session) {
			pending = 1;
			break;
		}
	}
	nx2_mutex_unlock(&reap_lock);
	return pending || nx2_mn_session_pending(session);
}

/* ---- threads and processes on host threads ---- */
struct start { struct nx2_thread *t; struct nx2_sem ready; int flags; uint64_t ptid, ctid; int tid; struct reap *reap; };

static int unlink_thread(struct nx2_thread *t)
{
	struct nx2_proc *p = t->proc;
	struct nx2_mutex *lock = p->lock;
	nx2_mutex_lock(lock);
	for (struct nx2_thread **pp = &p->threads; *pp; pp = &(*pp)->next_in_proc) {
		if (*pp == t) {
			*pp = t->next_in_proc;
			break;
		}
	}
	int last = --p->nthreads == 0;
	nx2_mutex_unlock(lock);
	return last;
}

static void finish_thread(struct nx2_thread *t)
{
	struct nx2_proc *p = t->proc;
	live_del(t);
	int last = unlink_thread(t);
	thread_gone(t, last);
	free(t);
	if (last)
		free(p->released);
}

void nx2_thread_finish(struct nx2_thread *t)
{
	finish_thread(t);
}

static void entry(void *arg)
{
	struct start *st = arg;
	struct nx2_thread *t = st->t;
	int rc = nx2_thread_bind_kernel(t);
	if (!rc) {
		if (!(st->flags & CLONE_THREAD))
			t->proc->pid = t->tid;
		if (st->flags & CLONE_PARENT_SETTID)
			*(uint32_t *)st->ptid = (uint32_t)t->tid;
		if (st->flags & CLONE_CHILD_SETTID)
			*(uint32_t *)st->ctid = (uint32_t)t->tid;
	}
	st->tid = rc ? rc : t->tid;
	struct reap *myreap = st->reap;
	nx2_sem_up(&st->ready);   /* st is the parent's from here on */
	if (rc) {
		__atomic_store_n(&myreap->done, 1, __ATOMIC_RELEASE);
		return;
	}
	live_add(t);
	nx2_run_thread(t);
	finish_thread(t);
	__atomic_store_n(&myreap->done, 1, __ATOMIC_RELEASE);
}

/* A proc that could not start has never been published to a guest thread. */
static void free_unstarted_proc(struct nx2_proc *p)
{
	if (!p)
		return;
	free(p->lock);
	free(p->released);
	free(p);
}

static struct nx2_proc *new_proc(struct nx2_proc *parent)
{
	struct nx2_proc *p = calloc(1, sizeof(*p));
	if (!p)
		return NULL;
	p->lock = calloc(1, sizeof(struct nx2_mutex));
	p->released = calloc(1, sizeof(struct nx2_sem));
	if (!p->lock || !p->released) {
		free_unstarted_proc(p);
		return NULL;
	}
	nx2_mutex_init((struct nx2_mutex *)p->lock, 1);
	nx2_sem_init((struct nx2_sem *)p->released, 0);
	p->parent = parent;
	p->share_off = getenv("NX2_NO_SHARE") != NULL;
	if (parent) {
		p->managed_session = parent->managed_session;
		p->audio_rate = parent->audio_rate;
		p->audio_channels = parent->audio_channels;
		memcpy(p->restorer, parent->restorer, sizeof(p->restorer));
		snprintf(p->exe, sizeof(p->exe), "%s", parent->exe);
		p->urgent = parent->urgent;
	}
	return p;
}

/* the child never ran: the parent is in place again, its saved view unneeded */
static void undo_turns(struct nx2_proc *pp, struct nx2_proc *cp)
{
	nx2_share_leave(cp);       /* hands the memory back to the waiting parent */
	nx2_share_wait_turn(pp);   /* immediate: consumes that turn */
}

/* a descriptor of a process, closed on exec */
static int pidfd_open(int pid)
{
	return (int)lkl_syscall(434 /* pidfd_open */, (long[6]){ pid, 0 });
}

long nx2_sys_clone(struct nx2_thread *parent, long *a)
{
	/* aarch64: clone(flags, newsp, parent_tid, tls, child_tid) */
	long flags = a[0];
	int pidfd = -1, *pidfd_at = flags & CLONE_PIDFD ? (int *)a[2] : NULL;
	int thread = (flags & CLONE_THREAD) != 0;
	int vm = (flags & CLONE_VM) != 0;
	if (thread && !(vm && (flags & CLONE_SIGHAND)))
		return -NX2_EINVAL;
	if (vm && !thread && !(flags & CLONE_VFORK)) {
		NX2_LOGW(PROC, 8003, "clone(CLONE_VM) without CLONE_VFORK: a process sharing memory, not supported");
		return -NX2_ENOSYS;
	}
	/* New namespaces: the task clone below cannot give them (a new pid
	 * namespace would change the ids the runtime keys its processes by),
	 * and ignoring the flags is worse than refusing them: bubblewrap, which
	 * GTK's image loading (gdk-pixbuf -> glycin) starts, then believed its
	 * child had a mount namespace of its own and made tmpfs mounts and
	 * pivot_root in the one of all processes - /proc and /tmp were gone,
	 * and Firefox ended at its next memfd (/proc/self/fd/N). EPERM is what
	 * Linux answers without the right to create namespaces: bwrap reports
	 * it and glycin decodes without its sandbox. */
	if (flags & CLONE_NEW_ANY) {
		NX2_LOGI(PROC, 8006, "clone with namespace flags %#lx refused (pid %d)", flags & CLONE_NEW_ANY,
			 parent->proc->pid);
		return -NX2_EPERM;
	}
	struct nx2_proc *pp = parent->proc;
	/* CLONE_PIDFD: a descriptor of the child for its parent. Qt starts every
	 * program with it and learns from the descriptor that the program has
	 * ended. It asks before whether the kernel knows such descriptors, and
	 * has no other way when it does. The task clone below cannot give one,
	 * and dropping the flag without a word left Qt waiting for good: the
	 * panel kept all its programs as zombies, and Dolphin went on for a
	 * minute after its window had closed. */
	if (pidfd_at) {
		if (thread || (flags & CLONE_PARENT_SETTID))   /* clone() has one argument for both */
			return -NX2_EINVAL;
		int room = pidfd_open(pp->pid);   /* is there room for one? Asked while there is no child yet */
		if (room < 0)
			return room;
		lkl_sys_close(room);
	}
	/* fork in a multi-threaded process: glibc's child handlers write the
	 * parent's memory before exec (malloc arenas: attached_threads), so the
	 * whole memory is saved and given back - with the other threads waiting
	 * at a system call boundary meanwhile (0.3.0 saved only the calling
	 * stack: pacman's gpgme fork ended in "arena.c: attached_threads > 0") */
	int stopped = 0;
	if (!thread && pp->nthreads > 1 && !vm) {
		if (nx2_quiesce(pp, parent, 3000000000ULL))
			return -NX2_EAGAIN;
		stopped = 1;
		NX2_LOGD(PROC, 8004, "fork in a %d-thread process: other threads stopped", pp->nthreads);
	}

	long kflags = flags & (CSIGNAL | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM |
			       CLONE_PARENT);
	NX2_OP(PROC, 8040, "%s pid %d", thread ? "thread" : vm ? "vfork" : "fork", pp->pid);
	struct nx2_thread *t = calloc(1, sizeof(*t));
	struct nx2_proc *cp = thread ? pp : new_proc(pp);
	struct start *st = calloc(1, sizeof(*st));
	if (!t || !cp || !st) {
		free(t);
		free(st);
		if (!thread)
			free_unstarted_proc(cp);
		if (stopped)
			nx2_unquiesce(pp);
		return -NX2_ENOMEM;
	}
	t->f = parent->f;
	t->f.x[0] = 0;
	if (a[1])
		t->f.sp = (uint64_t)a[1];
	if (flags & CLONE_SETTLS)
		t->f.tpidr = (uint64_t)a[3];
	if (flags & CLONE_CHILD_CLEARTID)
		t->clear_child_tid = (uint64_t)a[4];
	t->cur_nr = -1;
	t->clone_parent = parent->tid;
	t->clone_flags = kflags;
	t->ss_sp = parent->ss_sp;
	t->ss_size = parent->ss_size;
	t->ss_flags = parent->ss_flags;
	t->proc = cp;
	st->t = t;
	st->flags = (int)flags;
	st->ptid = (uint64_t)a[2];
	st->ctid = (uint64_t)a[4];
	nx2_sem_init(&st->ready, 0);

	void *snap = NULL;
	int turns = 0;   /* parent and child take turns in memory (share.c) */
	if (!thread) {
		cp->borrow = nx2_mm_owner(pp);
		cp->forker = pp;
		__atomic_fetch_add(&nx2_mm_owner(pp)->borrowed_by, 1, __ATOMIC_SEQ_CST);
		cp->threads = t;
		cp->nthreads = 1;
		if (!vm) {
			snap = nx2_mm_snapshot(nx2_mm_owner(pp));
			if (!snap) {
				__atomic_fetch_sub(&nx2_mm_owner(pp)->borrowed_by, 1, __ATOMIC_SEQ_CST);
				if (stopped)
					nx2_unquiesce(pp);
				free(t);
				free(st);
				free_unstarted_proc(cp);
				return -NX2_ENOMEM;
			}
			/* registered before the child can run: it may park at once */
			if (nx2_share_eligible(pp, vm, stopped) && !nx2_share_fork(pp, cp, snap))
				turns = 1;
		}
	} else {
		nx2_mutex_lock((struct nx2_mutex *)pp->lock);
		t->next_in_proc = pp->threads;
		pp->threads = t;
		pp->nthreads++;
		nx2_mutex_unlock((struct nx2_mutex *)pp->lock);
	}

	/* M:N fast-path for CLONE_THREAD: create the LKL task_struct synchronously
	 * on the parent (~25 us) and schedule on the reusable Horizon worker pool,
	 * breaking Horizon's 128-thread ceiling for sleeping/pooled Linux threads. */
	if (thread && !pp->borrow && nx2_mn_enabled()) {
		void *parent_task = nx2k_get_task();
		int kpid = lkl_task_clone_from(parent->tid, (unsigned long)kflags);
		if (kpid < 0) {
			nx2k_set_task(parent_task);
			NX2_LOGW(PROC, 8041, "kernel task clone from %d failed: %d", parent->tid, kpid);
			unlink_thread(t);
			free(t);
			free(st);
			return kpid;
		}
		t->lkl_task = nx2k_get_task();
		t->clone_parent = 0;
		t->tid = kpid;
		t->kflags = (volatile unsigned long *)kcall(NX2K_SYS_FLAGS_ADDR, 0, 0);
		nx2k_set_task(parent_task);
		if (flags & CLONE_PARENT_SETTID)
			*(uint32_t *)st->ptid = (uint32_t)t->tid;
		if (flags & CLONE_CHILD_SETTID)
			*(uint32_t *)st->ctid = (uint32_t)t->tid;
		free(st);
		nx2_mn_spawn_thread(t);
		return (long)kpid;   /* t may already have exited */
	}

	nx2_reap_threads();
	st->reap = reap_new();
	if (st->reap)
		st->reap->session = cp->managed_session;
	nx2h_thread_t ht;
	int rc = NX2H_ENOMEM;
	/* The host's thread limit (128 on the console, shared with LKL's kernel
	 * threads): a failed pthread_create ends most programs (Firefox's
	 * MOZ_CRASH writes to address 0), and a fault in guest code ends the
	 * whole runtime. A new thread (or a shell's new process) therefore waits
	 * up to THREAD_WAIT_S for a host thread to end - pooled threads expire,
	 * programs exit - and guest threads leave KERNEL_ROOM host threads to
	 * the kernel's workers. */
	int waited = 0;
	for (;;) {
		rc = !st->reap ? NX2H_ENOMEM
		     : guest_thread_room() ? nx2h_thread_create(&ht, entry, st, NULL, 256 * 1024, -1) : NX2H_ELIMIT;
		/* threads, and processes forked by a single-threaded one (a shell):
		 * a multi-threaded parent's other threads stand still meanwhile */
		if (rc != NX2H_ELIMIT || pp->dying || (!thread && pp->nthreads > 1) || waited >= THREAD_WAIT_S * 20)
			break;
		if (!waited++)
			NX2_LOGI(THREAD, 5003, "pid %d: at the thread limit, a new %s waits for a thread to end", pp->pid,
				 thread ? "thread" : "process");
		nx2h_sleep_ns(50000000);   /* 50 ms */
		nx2_reap_threads();
	}
	if (waited && !rc)
		NX2_LOGI(THREAD, 5004, "pid %d: new thread started after %.2f s at the thread limit", pp->pid, waited / 20.0);
	int tid;
	if (rc) {
		NX2_LOGW(THREAD, 5002, "pid %d: host thread not created: %s", pp->pid, nx2h_strerror(rc));
		static int told;
		if (!__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED))
			dump_counts("first refused thread", 1);
		free(st->reap);
		tid = -NX2_EAGAIN;
	} else {
		reap_add(st->reap, ht);
		nx2_sem_down(&st->ready);
		tid = st->tid;
	}
	free(st);
	if (tid <= 0) {
		if (turns)
			undo_turns(pp, cp);
		else if (snap)
			nx2_mm_restore(snap);
		if (!thread)
			__atomic_fetch_sub(&nx2_mm_owner(pp)->borrowed_by, 1, __ATOMIC_SEQ_CST);
		if (thread)
			unlink_thread(t);
		else
			free_unstarted_proc(cp);
		free(t);
		if (stopped)
			nx2_unquiesce(pp);
		return tid ? tid : -NX2_EAGAIN;
	}
	if (thread)
		return tid;
	long kpid = tid;
	/* the child has just begun; it is told to the parent below, once the
	 * memory is the parent's again */
	if (pidfd_at && (pidfd = pidfd_open(tid)) < 0)
		NX2_LOGW(PROC, 8045, "pid %d: no descriptor for its child %ld: %d", pp->pid, kpid, pidfd);

	if (turns) {
		/* the child runs; the parent goes on when the child blocks (parks),
		 * execs or exits - whichever lets it in first */
		uint64_t tw = nx2h_monotonic_ns();
		nx2_share_wait_turn(pp);
		NX2_LOGD(PROC, 8044, "pid %d: fork of %ld, parent's turn after %.1f ms", pp->pid, kpid,
			 (nx2h_monotonic_ns() - tw) / 1e6);
		if (pidfd_at)
			*pidfd_at = pidfd;
		return kpid;
	}
	/* fork/vfork: the parent waits until the child has memory of its own */
	struct nx2_proc *owner = nx2_mm_owner(pp);
	uint64_t t0 = nx2h_monotonic_ns();
	int warned = 0;
	while (nx2_sem_down_timeout((struct nx2_sem *)pp->released, 5000000000LL) != 0) {
		if (!warned++)
			NX2_LOGW(PROC, 8042, "pid %d waits: child %ld runs in its memory without exec for %.0f s",
				 pp->pid, kpid, (nx2h_monotonic_ns() - t0) / 1e9);
	}
	if (snap)
		nx2_mm_restore(snap);
	if (stopped)
		nx2_unquiesce(pp);   /* the other threads go on in their own memory */
	__atomic_fetch_sub(&owner->borrowed_by, 1, __ATOMIC_SEQ_CST);
	NX2_LOGD(PROC, 8043, "pid %d: child %ld released the memory after %.1f ms", pp->pid, kpid,
		 (nx2h_monotonic_ns() - t0) / 1e6);
	if (pidfd_at)
		*pidfd_at = pidfd;
	return (long)kpid;
}

/* ---- execve ---- */
static char **copy_strv(char *const *v, size_t *bytes)
{
	size_t n = 0, sz = 0;
	if (v)
		while (v[n]) {
			sz += strlen(v[n]) + 1;
			n++;
		}
	char **out = malloc((n + 1) * sizeof(char *) + sz);
	if (!out)
		return NULL;
	char *s = (char *)(out + n + 1);
	for (size_t i = 0; i < n; i++) {
		size_t l = strlen(v[i]) + 1;
		memcpy(s, v[i], l);
		out[i] = s;
		s += l;
	}
	out[n] = NULL;
	*bytes += sz;
	return out;
}

/* Python needs a library in front of libffi for functions that C code calls
 * (gfx/guest/libnx2_ffi.c). It takes itself out of LD_PRELOAD again. Returns
 * envp if there is nothing to add, else a new list that uses its strings. */
#define FFI_HELPER "/usr/lib/nx2linux/libnx2_ffi.so"
static char **python_env(const char *path, char **envp)
{
	const char *base = strrchr(path, '/');
	if (strncmp(base ? base + 1 : path, "python", 6) || lkl_sys_faccessat(LKL_AT_FDCWD, FFI_HELPER, 4 /* R_OK */))
		return envp;
	int n = 0, at = -1;
	for (; envp[n]; n++)
		if (!strncmp(envp[n], "LD_PRELOAD=", 11))
			at = n;
	const char *old = at >= 0 ? envp[at] + 11 : "";
	size_t len = sizeof("LD_PRELOAD=" FFI_HELPER ":") + strlen(old);
	char **out = malloc((size_t)(n + 2) * sizeof(*out) + len);
	if (!out)
		return envp;
	memcpy(out, envp, (size_t)n * sizeof(*out));
	char *s = (char *)(out + n + 2);
	snprintf(s, len, "LD_PRELOAD=" FFI_HELPER "%s%s", *old ? ":" : "", old);
	if (at < 0)
		at = n++;
	out[at] = s;
	out[n] = NULL;
	return out;
}

long nx2_sys_execve(struct nx2_thread *t, const char *upath, char *const *uargv, char *const *uenvp)
{
	struct nx2_proc *p = t->proc;
	char path[256];
	if (!upath || strlen(upath) >= sizeof(path))
		return -NX2_EFAULT;
	strcpy(path, strcmp(upath, "/proc/self/exe") ? upath : p->exe);
	/* check before the point of no return */
	int fd = (int)lkl_sys_open(path, LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
	if (fd < 0)
		return fd;
	long acc = lkl_sys_faccessat(LKL_AT_FDCWD, path, 1 /* X_OK */);
	if (acc < 0) {
		lkl_sys_close(fd);
		return acc;
	}
	int kind = nx2_image_check_fd(fd, path);
	if (kind < 0) {
		lkl_sys_close(fd);
		return kind;
	}
	size_t bytes = 0;
	char **argv = copy_strv(uargv, &bytes), **envp = copy_strv(uenvp, &bytes);
	if (!argv || !envp || bytes > (2u << 20)) {
		free(argv);
		free(envp);
		lkl_sys_close(fd);
		return -NX2_ENOMEM;
	}
	/* scripts: #!interpreter [arg] */
	if (kind == 2) {
		char line[256] = { 0 };
		lkl_sys_pread64(fd, line, sizeof(line) - 1, 0);
		lkl_sys_close(fd);
		char *nl = strchr(line, '\n');
		if (nl)
			*nl = 0;
		char *interp = line + 2;
		while (*interp == ' ' || *interp == '\t')
			interp++;
		char *arg = interp;
		while (*arg && *arg != ' ' && *arg != '\t')
			arg++;
		if (*arg) {
			*arg++ = 0;
			while (*arg == ' ' || *arg == '\t')
				arg++;
		}
		int n = 0;
		while (argv[n])
			n++;
		char *nv[n + 4];
		int k = 0;
		nv[k++] = interp;
		if (*arg)
			nv[k++] = arg;
		nv[k++] = path;
		for (int i = 1; i < n; i++)
			nv[k++] = argv[i];
		nv[k] = NULL;
		long r = nx2_sys_execve(t, interp, nv, envp);
		free(argv);
		free(envp);
		return r;
	}

	/* other threads go first (Linux: de_thread) */
	if (p->nthreads > 1) {
		/* Only one caller can replace the image. A racing exec must
		 * leave like every other sibling before the winner proceeds. */
		if (__atomic_exchange_n(&p->exec_pending, 1, __ATOMIC_SEQ_CST)) {
			lkl_sys_close(fd);
			free(argv);
			free(envp);
			nx2_thread_exit(t, 0);
		}
		nx2_mutex_lock(p->lock);
		for (struct nx2_thread *o = p->threads; o; o = o->next_in_proc)
			if (o != t && o->waiting_on)
				nx2h_wake_address(o->waiting_on, 1 << 30);
		nx2_mutex_unlock(p->lock);
		nx2_mn_wake_proc(p);
		/* Host wakeups do not interrupt ppoll/read inside LKL. Those
		 * calls still copy results to the old stack before unlink_thread.
		 * Never tear it down until every sibling has actually left. */
		long interrupted = kcall(NX2K_SYS_EXEC_THREADS, 0, 0);
		for (int i = 0; i < 500 && p->nthreads > 1; i++)
			nx2h_sleep_ns(2000000);
		if (p->nthreads > 1 || p->dying) {
			NX2_LOGW(PROC, 8051, "pid %d exec cancelled: threads=%d dying=%d interrupted=%ld",
				 p->pid, p->nthreads, p->dying, interrupted);
			lkl_sys_close(fd);
			free(argv);
			free(envp);
			/* Some siblings may already be gone. Neither returning
			 * to the old program nor installing a new one is safe. */
			nx2_proc_exit(t, p->dying ? p->exit_status : 9);
		}
		__atomic_store_n(&p->exec_pending, 0, __ATOMIC_SEQ_CST);
	}

	/* point of no return: the old memory goes (or goes back to the parent) */
	NX2_OP(PROC, 8050, "execve pid %d %s", p->pid, path);
	const char *base = strrchr(path, '/');
	kcall(NX2K_SYS_EXEC, fd, (long)(base ? base + 1 : path));
	lkl_sys_close(fd);
	if (p->borrow) {
		p->vmas = NULL;
		p->images = NULL;
		release_parent(p);
	} else {
		int moved = nx2_share_owner_exec(p);   /* children still in this memory keep it */
		if (moved < 0)
			nx2_proc_exit(t, 9);
		if (!moved)
			nx2_mm_free_all(p);
	}
	if (nx2_mm_init_proc(p)) {
		nx2_proc_exit(t, 9);   /* killed: no memory for the new program */
	}
	char **env = python_env(path, envp);
	nx2_mm_set_program(p, path, env);
	t->clear_child_tid = 0;
	t->ss_sp = t->ss_size = 0;
	t->ss_flags = 2;   /* SS_DISABLE */
	memset(p->restorer, 0, sizeof(p->restorer));
	long rc = nx2_exec_first(p, t, path, argv, env);
	free(argv);
	if (env != envp)
		free(env);
	free(envp);
	if (rc) {
		NX2_LOGE(PROC, 8052, "pid %d: %s failed after the point of no return (%ld)", p->pid, path, rc);
		nx2_proc_exit(t, 9);
	}
	t->frame_replaced = 1;
	return 0;
}

/* The first guest process: a child of the calling (host) task, like init's
 * children. Returns its pid; the caller reaps it with wait4. */
struct spawn {
	struct nx2_thread *t;
	const char *path;
	char *const *argv, *const *envp;
	struct nx2_sem ready;
	long result;
	struct reap *reap;
	int manage_session;
};

static void spawn_entry(void *arg)
{
	struct spawn *sp = arg;
	struct nx2_thread *t = sp->t;
	struct nx2_proc *p = t->proc;
	int rc = nx2_thread_bind_kernel(t);
	int bound = rc == 0;
	p->pid = t->tid;
	if (sp->manage_session)
		p->managed_session = p->pid;
	__atomic_store_n(&sp->reap->session, p->managed_session, __ATOMIC_RELAXED);
	if (!rc)
		rc = nx2_mm_init_proc(p);
	nx2_mm_set_program(p, sp->path, sp->envp);
	if (!rc)
		rc = nx2_exec_first(p, t, sp->path, sp->argv, sp->envp);
	if (!rc) {
		const char *b = strrchr(sp->path, '/');
		int fd = (int)lkl_sys_open(sp->path, LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
		if (fd >= 0) {
			kcall(NX2K_SYS_EXEC, fd, (long)(b ? b + 1 : sp->path));
			lkl_sys_close(fd);
		}
	}
	sp->result = rc ? rc : t->tid;
	struct reap *myreap = sp->reap;
	nx2_sem_up(&sp->ready);
	if (rc) {
		if (bound) {
			nx2_mm_free_all(p);
			lkl_task_exit(127 << 8, 1);
		}
		free_unstarted_proc(p);
		free(t);
		__atomic_store_n(&myreap->done, 1, __ATOMIC_RELEASE);
		return;
	}
	live_add(t);
	nx2_run_thread(t);
	finish_thread(t);
	__atomic_store_n(&myreap->done, 1, __ATOMIC_RELEASE);
}

/* ---- children of host tasks and orphans ---- */
#define AWAIT_MAX 64
static struct { long pid; int status; int done; } awaited[AWAIT_MAX];
static struct nx2_mutex await_lock;
static int await_ready;

static void await_init(void)
{
	if (!await_ready) {
		nx2_mutex_init(&await_lock, 0);
		await_ready = 1;
	}
}

static void await_add(long pid)
{
	await_init();
	nx2_mutex_lock(&await_lock);
	for (int i = 0; i < AWAIT_MAX; i++)
		if (!awaited[i].pid) {
			awaited[i].pid = pid;
			awaited[i].done = 0;
			break;
		}
	nx2_mutex_unlock(&await_lock);
}

/* 1 if pid is one we wait for (its status stored when done) */
static int await_store(long pid, int status)
{
	int found = 0;
	nx2_mutex_lock(&await_lock);
	for (int i = 0; i < AWAIT_MAX; i++)
		if (awaited[i].pid == pid) {
			awaited[i].status = status;
			awaited[i].done = 1;
			found = 1;
		}
	nx2_mutex_unlock(&await_lock);
	return found;
}

long nx2_wait_child(long pid, int *status, int options)
{
	await_init();
	for (;;) {
		nx2_mutex_lock(&await_lock);
		for (int i = 0; i < AWAIT_MAX; i++)
			if (awaited[i].pid == pid && awaited[i].done) {
				if (status)
					*status = awaited[i].status;
				awaited[i].pid = 0;
				nx2_mutex_unlock(&await_lock);
				return pid;
			}
		nx2_mutex_unlock(&await_lock);
		int st = 0;
		long w = lkl_sys_wait4((int)pid, &st, options, NULL);
		if (w == pid) {
			nx2_mutex_lock(&await_lock);
			for (int i = 0; i < AWAIT_MAX; i++)
				if (awaited[i].pid == pid)
					awaited[i].pid = 0;
			nx2_mutex_unlock(&await_lock);
			if (status)
				*status = st;
			return w;
		}
		if (w == -10 /* ECHILD */) {
			/* reaped meanwhile by nx2_reap_orphans: look again once */
			nx2_mutex_lock(&await_lock);
			int done = 0;
			for (int i = 0; i < AWAIT_MAX; i++)
				if (awaited[i].pid == pid && awaited[i].done)
					done = 1;
			nx2_mutex_unlock(&await_lock);
			if (done)
				continue;
		}
		if (w == -4 && !(options & 1))
			continue;   /* EINTR while blocking */
		return w;
	}
}

void nx2_reap_orphans(void)
{
	await_init();
	for (int i = 0; i < 64; i++) {
		int st = 0;
		long w = lkl_sys_wait4(-1, &st, 1 /* WNOHANG */, NULL);
		if (w <= 0)
			return;
		if (!await_store(w, st))
			NX2_LOGD(PROC, 8031, "orphan pid %ld reaped, status %#x", w, st);
	}
}

static long spawn_process(const char *path, char *const argv[], char *const envp[], int manage_session)
{
	struct nx2_proc *p = new_proc(NULL);
	struct nx2_thread *t = calloc(1, sizeof(*t));
	if (!p || !t) {
		free_unstarted_proc(p);
		free(t);
		return -NX2_ENOMEM;
	}
	struct spawn sp = { .t = t, .path = path, .argv = argv, .envp = envp, .manage_session = manage_session };
	nx2_sem_init(&sp.ready, 0);
	t->proc = p;
	t->clone_parent = (int)lkl_sys_gettid();
	t->clone_flags = 17;   /* SIGCHLD: a child of the caller */
	t->cur_nr = -1;
	t->ss_flags = 2;
	nx2_reap_threads();
	sp.reap = reap_new();
	nx2h_thread_t ht;
	if (!sp.reap || nx2h_thread_create(&ht, spawn_entry, &sp, NULL, 512 * 1024, -1)) {
		free(sp.reap);
		free(t);
		free_unstarted_proc(p);
		return -NX2_EAGAIN;
	}
	reap_add(sp.reap, ht);
	nx2_sem_down(&sp.ready);
	if (sp.result > 0)
		await_add(sp.result);
	return sp.result;
}

long nx2_spawn(const char *path, char *const argv[], char *const envp[])
{
	nx2_turns_start();
	return spawn_process(path, argv, envp, 0);
}

long nx2_spawn_session(const char *path, char *const argv[], char *const envp[])
{
	nx2_turns_start();
	return spawn_process(path, argv, envp, 1);
}
