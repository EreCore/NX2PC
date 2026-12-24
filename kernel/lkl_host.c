/* SPDX-License-Identifier: GPL-2.0-or-later
 * LKL host operations for NX2Linux, written only against nx2host.h and
 * rt/sync, so the same file serves the sandbox and the console.
 * (Upstream LKL's tools/lkl/lib/posix-host.c is not used.)
 */
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <lkl_host.h>

#include "nx2diag.h"
#include "nx2host.h"
#include "../rt/sync/sync.h"
#include "nx2kernel.h"

/* ---------- console and panic ---------- */
static char line_buf[512];
static size_t line_len;
static struct nx2_mutex print_lock;
static int print_lock_ready;

static void host_print(const char *str, int len)
{
	if (!print_lock_ready) {
		nx2_mutex_init(&print_lock, 1);
		print_lock_ready = 1;
	}
	nx2_mutex_lock(&print_lock);
	for (int i = 0; i < len; i++) {
		char c = str[i];
		if (c == '\n' || line_len == sizeof(line_buf) - 1) {
			line_buf[line_len] = 0;
			if (line_len)
				nx2diag_log(NX2D_INFO, NX2C_KERNEL, 10000, "%s", line_buf);
			line_len = 0;
			if (c == '\n')
				continue;
		}
		line_buf[line_len++] = c;
	}
	nx2_mutex_unlock(&print_lock);
}

static void host_panic(void)
{
	nx2diag_crash("kernel panic", "LKL called panic()");
	nx2h_exit(70);
}

/* lkl.o references these two (upstream they are in tools/lkl/lib/utils.c) */
int lkl_printf(const char *fmt, ...)
{
	char b[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	host_print(b, n < (int)sizeof(b) ? n : (int)sizeof(b) - 1);
	return n;
}

void lkl_bug(const char *fmt, ...)
{
	char b[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	nx2diag_crash("kernel bug", b);
	nx2h_exit(71);
}

/* ---------- semaphores and mutexes ---------- */
struct lkl_sem { struct nx2_sem s; };
struct lkl_mutex { struct nx2_mutex m; };

#ifdef NX2_SWITCH2
/* Read-only view of arch/lkl/kernel/cpu.c in lkl-nro.o.
 * Sample only static storage. No guest calls, pointer chasing or locks. */
extern struct {
	uintptr_t lock;
	uint32_t gate;
	uint8_t pending;
	uint32_t sleepers, count;
	uint64_t owner;
	uintptr_t sem, shutdown_sem;
} nx2_lkl_cpu;
_Static_assert(sizeof(nx2_lkl_cpu) == 48, "arm64 LKL CPU layout");
#endif

#if defined(NX2_DEV_BUILD) && defined(NX2_SWITCH2)

/* Cooperative arm64 stack sampling. Only a kernel thread walks its own
 * active stack, bounded by its entry frame. Never inspect a sleeping or
 * retired thread's stack from the bridge. No allocator, logger or locks
 * on the CPU owner's path. The listener consumes the sample on its next
 * tick. Addresses are ELF-relative return sites for addr2line. */
extern const char _start[];
static __thread uintptr_t kthread_top;
static struct {
	unsigned state; /* idle, armed, recording, ready */
	uint64_t host;
	uintptr_t pc[24];
	unsigned depth;
} sample;

static __attribute__((noinline)) void sample_owner(void)
{
	uint64_t host = nx2h_thread_self();
	unsigned armed = 1;
	if (!kthread_top || host != __atomic_load_n(&nx2_lkl_cpu.owner, __ATOMIC_RELAXED) ||
	    !__atomic_compare_exchange_n(&sample.state, &armed, 2, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
		return;

	uintptr_t frame = (uintptr_t)__builtin_frame_address(0);
	sample.host = host;
	sample.depth = 0;
	while (frame < kthread_top && !(frame & 15) && sample.depth < 24) {
		const uintptr_t *fp = (const uintptr_t *)frame;
		uintptr_t lr = fp[1];
		if (lr < (uintptr_t)_start + 4)
			break;
		sample.pc[sample.depth++] = lr - (uintptr_t)_start - 4;
		if (fp[0] <= frame)
			break;
		frame = fp[0];
	}
	__atomic_store_n(&sample.state, 3, __ATOMIC_RELEASE);
}

static inline void sample_point(void)
{
	if (__builtin_expect(__atomic_load_n(&sample.state, __ATOMIC_RELAXED) == 1, 0))
		sample_owner();
}

/* Single consumer: watchdog_tick, never the concurrent DUMP command. */
void nx2k_sample_tick(int armed)
{
	unsigned state = __atomic_load_n(&sample.state, __ATOMIC_ACQUIRE);
	if (state == 3) {
		char line[24 * 19 + 1] = {0};
		size_t len = 0;
		for (unsigned i = 0; i < sample.depth; i++)
			len += (size_t)snprintf(line + len, sizeof(line) - len, " %#llx",
					       (unsigned long long)sample.pc[i]);
		NX2_LOGW(WATCHDOG, 12013, "LKL host=%#llx stack:%s", (unsigned long long)sample.host, line);
		__atomic_store_n(&sample.state, armed ? 1u : 0u, __ATOMIC_RELEASE);
	} else if (state < 2) {
		__atomic_compare_exchange_n(&sample.state, &state, armed ? 1u : 0u, 0,
					    __ATOMIC_RELEASE, __ATOMIC_RELAXED);
	}
}

/* A waiter owns a slot until the host call returns. Addresses are used as
 * opaque IDs only. The table may be incomplete on a busy, running guest. */
struct wait_slot { uint64_t host; uintptr_t object; int mutex; };
static struct wait_slot waits[256];

static struct wait_slot *record_wait(void *object, int mutex)
{
	uint64_t host = nx2h_thread_self();
	for (unsigned i = 0; i < 256; i++) {
		struct wait_slot *w = &waits[((host >> 4) + i) & 255];
		uint64_t empty = 0;
		if (__atomic_compare_exchange_n(&w->host, &empty, host, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
			__atomic_store_n(&w->mutex, mutex, __ATOMIC_RELAXED);
			__atomic_store_n(&w->object, (uintptr_t)object, __ATOMIC_RELEASE);
			return w;
		}
	}
	return NULL;
}

static void end_wait(struct wait_slot *w)
{
	if (w) {
		__atomic_store_n(&w->object, 0, __ATOMIC_RELAXED);
		__atomic_store_n(&w->host, 0, __ATOMIC_RELEASE);
	}
}

void nx2k_dump_cpu(const char *why)
{
#define SAMPLE(field) __atomic_load_n(&nx2_lkl_cpu.field, __ATOMIC_RELAXED)
	uintptr_t sem = SAMPLE(sem);
	NX2_LOGW(WATCHDOG, 12011, "%s: LKL owner=%#llx count=%u sleepers=%u gate=%u irq=%u lock=%p sem=%p",
		 why, (unsigned long long)SAMPLE(owner), SAMPLE(count), SAMPLE(sleepers),
		 SAMPLE(gate), SAMPLE(pending), (void *)SAMPLE(lock), (void *)sem);
#undef SAMPLE
	for (unsigned i = 0; i < 256; i++) {
		struct wait_slot *w = &waits[i];
		uintptr_t obj = __atomic_load_n(&w->object, __ATOMIC_ACQUIRE);
		uint64_t host = __atomic_load_n(&w->host, __ATOMIC_RELAXED);
		if (host && obj)
			NX2_LOGW(WATCHDOG, 12012, "%s: host=%#llx waits for %s %p", why,
				 (unsigned long long)host, obj == sem ? "CPU" :
				 __atomic_load_n(&w->mutex, __ATOMIC_RELAXED) ? "mutex" : "sem", (void *)obj);
	}
}
#else
#define sample_point() ((void)0)
#define record_wait(object, mutex) NULL
#define end_wait(w) ((void)(w))
#endif

static struct lkl_sem *sem_alloc(int count)
{
	struct lkl_sem *s = malloc(sizeof(*s));
	if (s)
		nx2_sem_init(&s->s, (uint32_t)count);
	return s;
}
static void sem_free(struct lkl_sem *s) { free(s); }
static void sem_up(struct lkl_sem *s)
{
	sample_point();
	nx2_sem_up(&s->s);
}
static void sem_down(struct lkl_sem *s)
{
	sample_point();
#ifdef NX2_SWITCH2
	/* the kernel's one CPU: its owner may wait for a core behind programs
	 * that only compute, and everybody else then waits here */
	if ((uintptr_t)s == __atomic_load_n(&nx2_lkl_cpu.sem, __ATOMIC_RELAXED))
		nx2h_thread_boost(__atomic_load_n(&nx2_lkl_cpu.owner, __ATOMIC_RELAXED));
#endif
	struct wait_slot *w = record_wait(s, 0);
	nx2_sem_down(&s->s);
	end_wait(w);
}

int nx2k_cpu_contended(void)
{
#ifdef NX2_SWITCH2
	uintptr_t p = __atomic_load_n(&nx2_lkl_cpu.sem, __ATOMIC_RELAXED);
	if (p) {
		const struct lkl_sem *s = (const struct lkl_sem *)p;
		if (__atomic_load_n(&s->s.waiters, __ATOMIC_RELAXED) > 0)
			return 1;
	}
#endif
	return 0;
}

static struct lkl_mutex *mutex_alloc(int recursive)
{
	struct lkl_mutex *m = malloc(sizeof(*m));
	if (m)
		nx2_mutex_init(&m->m, recursive);
	return m;
}
static void mutex_free(struct lkl_mutex *m) { free(m); }
static void mutex_lock(struct lkl_mutex *m)
{
	sample_point();
	struct wait_slot *w = record_wait(m, 1);
	nx2_mutex_lock(&m->m);
	end_wait(w);
}
static void mutex_unlock(struct lkl_mutex *m) { nx2_mutex_unlock(&m->m); }

/* ---------- threads ----------
 * Kernel threads of LKL are host threads: each counts against the host's
 * thread limit, which is why their number is reported (nx2k_stats). */
#define KTHREAD_STACK (128 * 1024)
static volatile uint32_t kthreads, kthreads_peak;
struct ktrack_node {
	nx2h_thread_t t;
	struct ktrack_node *next;
};
static struct nx2_mutex kthread_track_lock;
static int kthread_track_lock_ready;
static struct ktrack_node *kthread_unjoined;

static void track_kthread_add(nx2h_thread_t t)
{
	if (!t || !kthread_track_lock_ready)
		return;
	struct ktrack_node *n = malloc(sizeof(*n));
	if (!n)
		return;
	n->t = t;
	nx2_mutex_lock(&kthread_track_lock);
	n->next = kthread_unjoined;
	kthread_unjoined = n;
	nx2_mutex_unlock(&kthread_track_lock);
}

static int track_kthread_take(nx2h_thread_t t)
{
	if (!t || !kthread_track_lock_ready)
		return 0;
	int found = 0;
	nx2_mutex_lock(&kthread_track_lock);
	for (struct ktrack_node **pp = &kthread_unjoined; *pp; ) {
		struct ktrack_node *cur = *pp;
		if (cur->t == t) {
			*pp = cur->next;
			free(cur);
			found = 1;
			break;
		}
		pp = &cur->next;
	}
	nx2_mutex_unlock(&kthread_track_lock);
	return found;
}

static nx2h_thread_t run_kernel_thread;
static int note_next_thread;

static void reap_unjoined_kthreads(void)
{
	if (!kthread_track_lock_ready)
		return;
	for (;;) {
		nx2h_thread_t t = 0;
		nx2_mutex_lock(&kthread_track_lock);
		if (kthread_unjoined) {
			struct ktrack_node *n = kthread_unjoined;
			kthread_unjoined = n->next;
			t = n->t;
			free(n);
		}
		nx2_mutex_unlock(&kthread_track_lock);
		if (!t)
			break;
		if (t == run_kernel_thread)
			run_kernel_thread = 0;
		nx2h_thread_join(t);
	}
}

struct kstart { void (*fn)(void *); void *arg; };
static void kthread_entry(void *p)
{
	struct kstart k = *(struct kstart *)p;
	free(p);
#if defined(NX2_DEV_BUILD) && defined(NX2_SWITCH2)
	kthread_top = (uintptr_t)__builtin_frame_address(0);
#endif
	k.fn(k.arg);
	__atomic_fetch_sub(&kthreads, 1, __ATOMIC_RELAXED);
}

/* lkl_start_kernel keeps no id of its first thread (lkl_run_kernel, later
 * the idle task's host thread) and nothing joins it: noted here, joined in
 * nx2k_stop. On Horizon an unjoined thread keeps its stack mapped in the
 * heap, and the heap check before going back to Sphaira fails. */

static lkl_thread_t thread_create(void (*fn)(void *), void *arg)
{
	struct kstart *k = malloc(sizeof(*k));
	if (!k)
		return 0;
	k->fn = fn;
	k->arg = arg;
	nx2h_thread_t t;
	int rc = nx2h_thread_create(&t, kthread_entry, k, NULL, KTHREAD_STACK, -1);
	if (rc) {
		free(k);
		NX2_LOGE(THREAD, 5101, "kernel thread not created: %s (%u kernel threads)", nx2h_strerror(rc),
			 kthreads);
		return 0;
	}
	uint32_t n = __atomic_add_fetch(&kthreads, 1, __ATOMIC_RELAXED);
	if (n > kthreads_peak)
		kthreads_peak = n;
	if (note_next_thread) {
		note_next_thread = 0;
		run_kernel_thread = t;
	}
	track_kthread_add(t);
	return (lkl_thread_t)t;
}

static void thread_detach(void) {}
static void thread_exit(void)
{
	__atomic_fetch_sub(&kthreads, 1, __ATOMIC_RELAXED);
	nx2h_thread_exit();
}
static int thread_join(lkl_thread_t t)
{
	if ((nx2h_thread_t)t == run_kernel_thread)
		run_kernel_thread = 0;
	track_kthread_take((nx2h_thread_t)t);
	return nx2h_thread_join((nx2h_thread_t)t) ? -1 : 0;
}
static lkl_thread_t thread_self(void) { return (lkl_thread_t)nx2h_thread_self(); }
static int thread_equal(lkl_thread_t a, lkl_thread_t b) { return a == b; }
static void *thread_stack(unsigned long *size) { if (size) *size = 0; return NULL; }

/* ---------- TLS ---------- */
struct lkl_tls_key { nx2h_tls_key k; };
/* LKL allocates a single TLS key (task_key in arch/lkl/kernel/syscalls.c)
 * holding the calling host thread's current `struct task_struct *`. Capturing
 * it here lets NX2Linux's M:N userland thread multiplexer detach/rebind a
 * guest thread's LKL task across reusable Horizon worker threads in O(1). */
static struct lkl_tls_key *lkl_task_tls_key;

static struct lkl_tls_key *tls_alloc(void (*destructor)(void *))
{
	struct lkl_tls_key *k = malloc(sizeof(*k));
	if (k && nx2h_tls_alloc(&k->k, destructor)) {
		free(k);
		return NULL;
	}
	if (k && !lkl_task_tls_key)
		lkl_task_tls_key = k;
	return k;
}
static void tls_free(struct lkl_tls_key *k)
{
	if (k == lkl_task_tls_key)
		lkl_task_tls_key = NULL;
	nx2h_tls_free(k->k);
	free(k);
}
static int tls_set(struct lkl_tls_key *k, void *d) { return nx2h_tls_set(k->k, d) ? -1 : 0; }
static void *tls_get(struct lkl_tls_key *k) { return nx2h_tls_get(k->k); }

void *nx2k_get_task(void)
{
	struct lkl_tls_key *k = __atomic_load_n(&lkl_task_tls_key, __ATOMIC_ACQUIRE);
	return k ? nx2h_tls_get(k->k) : NULL;
}

void nx2k_set_task(void *task)
{
	struct lkl_tls_key *k = __atomic_load_n(&lkl_task_tls_key, __ATOMIC_ACQUIRE);
	if (k)
		nx2h_tls_set(k->k, task);
}

/* ---------- memory ---------- */
static void *mem_alloc(unsigned long n) { return malloc(n); }
static void mem_free(void *p) { free(p); }
static void *page_alloc(unsigned long size)
{
	void *p = NULL;
	if (posix_memalign(&p, 4096, size))
		return NULL;
	return p;
}
static void page_free(void *p, unsigned long size) { (void)size; free(p); }

/* ---------- time and timers ----------
 * One timer thread serves every LKL timer: it sleeps on an address until
 * the earliest deadline or until a timer is (re)armed. */
/* The kernel's clock source is the host's monotonic counter: it never steps.
 * 0.4.1 and earlier used the wall clock here, so setting the clock by SNTP
 * (the console's clock was 11 months behind) moved the kernel's
 * CLOCK_MONOTONIC as well. The kernel's wall clock is set with clock_settime
 * instead (nx2k_start, nx2k_set_wall_offset). */
static unsigned long long host_time(void)
{
	sample_point();
	return (unsigned long long)nx2h_monotonic_ns();
}

#define MAX_TIMERS 8
struct ktimer { void (*fn)(void); uint64_t deadline; int used, armed; };
static struct ktimer timers[MAX_TIMERS];
static struct nx2_mutex timer_lock;
static volatile uint32_t timer_seq;
static volatile int timer_stop;
static nx2h_thread_t timer_thread;
static int timer_thread_started;

static void timer_loop(void *arg)
{
	(void)arg;
	while (!timer_stop) {
		uint32_t seq = __atomic_load_n(&timer_seq, __ATOMIC_ACQUIRE);
		uint64_t now = nx2h_monotonic_ns(), next = UINT64_MAX;
		void (*due[MAX_TIMERS])(void);
		int ndue = 0;
		nx2_mutex_lock(&timer_lock);
		for (int i = 0; i < MAX_TIMERS; i++) {
			if (!timers[i].used || !timers[i].armed)
				continue;
			if (timers[i].deadline <= now) {
				timers[i].armed = 0;
				due[ndue++] = timers[i].fn;
			} else if (timers[i].deadline < next) {
				next = timers[i].deadline;
			}
		}
		nx2_mutex_unlock(&timer_lock);
		for (int i = 0; i < ndue; i++)
			due[i]();
		if (ndue)
			continue;
		nx2h_wait_on_address(&timer_seq, seq, next == UINT64_MAX ? -1 : (int64_t)(next - now));
	}
}

static void *timer_alloc(void (*fn)(void))
{
	nx2_mutex_lock(&timer_lock);
	struct ktimer *t = NULL;
	for (int i = 0; i < MAX_TIMERS && !t; i++)
		if (!timers[i].used) {
			t = &timers[i];
			t->used = 1;
			t->armed = 0;
			t->fn = fn;
		}
	nx2_mutex_unlock(&timer_lock);
	if (t && !timer_thread_started) {
		timer_thread_started = 1;
		if (nx2h_thread_create(&timer_thread, timer_loop, NULL, NULL, 64 * 1024, -1)) {
			NX2_LOGF(KERNEL, 10002, "timer thread not created");
			return NULL;
		}
	}
	return t;
}

static int timer_set_oneshot(void *tp, unsigned long delta)
{
	struct ktimer *t = tp;
	nx2_mutex_lock(&timer_lock);
	t->deadline = nx2h_monotonic_ns() + delta;
	t->armed = 1;
	nx2_mutex_unlock(&timer_lock);
	__atomic_fetch_add(&timer_seq, 1, __ATOMIC_RELEASE);
	nx2h_wake_address(&timer_seq, 1);
	return 0;
}

static void timer_free(void *tp)
{
	struct ktimer *t = tp;
	nx2_mutex_lock(&timer_lock);
	t->used = t->armed = 0;
	nx2_mutex_unlock(&timer_lock);
}

/* ---------- jumps ---------- */
static void jmp_buf_set(struct lkl_jmp_buf *jmpb, void (*f)(void))
{
	_Static_assert(sizeof(jmp_buf) <= sizeof(jmpb->buf), "jmp_buf too large for lkl_jmp_buf");
	if (!setjmp(*(jmp_buf *)jmpb->buf))
		f();
}
static void jmp_buf_longjmp(struct lkl_jmp_buf *jmpb, int val)
{
	longjmp(*(jmp_buf *)jmpb->buf, val);
}

static void *host_memcpy(void *d, const void *s, unsigned long n) { return memcpy(d, s, n); }
static void *host_memset(void *s, int c, unsigned long n) { return memset(s, c, n); }
static void *host_memmove(void *d, const void *s, unsigned long n) { return memmove(d, s, n); }

/* upstream tools/lkl/lib/iomem.c and virtio.c (virtio-blk device model) */
void *lkl_ioremap(long addr, int size);
int lkl_iomem_access(const volatile void *addr, void *res, int size, int write);
extern char lkl_virtio_devs[4096];

struct lkl_host_operations lkl_host_ops = {
	.virtio_devices = lkl_virtio_devs,
	.ioremap = lkl_ioremap,
	.iomem_access = lkl_iomem_access,
	.print = host_print,
	.panic = host_panic,
	.sem_alloc = sem_alloc,
	.sem_free = sem_free,
	.sem_up = sem_up,
	.sem_down = sem_down,
	.mutex_alloc = mutex_alloc,
	.mutex_free = mutex_free,
	.mutex_lock = mutex_lock,
	.mutex_unlock = mutex_unlock,
	.thread_create = thread_create,
	.thread_detach = thread_detach,
	.thread_exit = thread_exit,
	.thread_join = thread_join,
	.thread_self = thread_self,
	.thread_equal = thread_equal,
	.thread_stack = thread_stack,
	.tls_alloc = tls_alloc,
	.tls_free = tls_free,
	.tls_set = tls_set,
	.tls_get = tls_get,
	.mem_alloc = mem_alloc,
	.mem_free = mem_free,
	.page_alloc = page_alloc,
	.page_free = page_free,
	.time = host_time,
	.timer_alloc = timer_alloc,
	.timer_set_oneshot = timer_set_oneshot,
	.timer_free = timer_free,
	.jmp_buf_set = jmp_buf_set,
	.jmp_buf_longjmp = jmp_buf_longjmp,
	.memcpy = host_memcpy,
	.memset = host_memset,
	.memmove = host_memmove,
};

/* ---------- start / stop ---------- */
static int64_t wall_offset_ns;   /* set by time synchronisation (rt/time) */
static uint64_t mono_offset_ns;  /* host monotonic counter - kernel CLOCK_MONOTONIC */
static int kernel_up;

int64_t nx2k_wall_ns(void) { return nx2h_wall_ns() + __atomic_load_n(&wall_offset_ns, __ATOMIC_ACQUIRE); }

/* The guest's CLOCK_MONOTONIC is the kernel's: timerfd and clock_nanosleep
 * with absolute times, DRM page-flip and evdev timestamps all come from the
 * kernel, while clock_gettime is answered by the runtime without a system
 * call. Until 0.4.1 the runtime answered with the host's counter (hours or
 * days since the console started) and the kernel counted from its own boot:
 * KWin 6.8 arms its compositing timer (PreciseTimer, a timerfd with
 * TFD_TIMER_ABSTIME) from clock_gettime, the kernel saw a deadline far in the
 * future and KWin never drew its first frame. */
uint64_t nx2k_mono_ns(void) { return nx2h_monotonic_ns() - mono_offset_ns; }

static void set_kernel_wall_clock(void)
{
	int64_t w = nx2k_wall_ns();
	struct __lkl__kernel_timespec ts = { .tv_sec = w / 1000000000LL, .tv_nsec = w % 1000000000LL };
	long r = lkl_sys_clock_settime(LKL_CLOCK_REALTIME, &ts);
	if (r)
		NX2_LOGW(KERNEL, 10016, "kernel wall clock not set: %ld", r);
}

void nx2k_set_wall_offset(int64_t ns)
{
	__atomic_store_n(&wall_offset_ns, ns, __ATOMIC_RELEASE);
	if (kernel_up)
		set_kernel_wall_clock();
}

/* measured once after boot: the kernel's clock source runs with the host
 * counter (1 ns per ns), so the difference stays the same */
static void measure_mono_offset(void)
{
	uint64_t best = UINT64_MAX;
	for (int i = 0; i < 5; i++) {
		struct __lkl__kernel_timespec ts;
		uint64_t h1 = nx2h_monotonic_ns();
		if (lkl_sys_clock_gettime(LKL_CLOCK_MONOTONIC, &ts))
			continue;
		uint64_t h2 = nx2h_monotonic_ns();
		uint64_t k = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
		if (h2 - h1 < best) {   /* the shortest bracket is the most exact */
			best = h2 - h1;
			mono_offset_ns = h1 + (h2 - h1) / 2 - k;
		}
	}
	NX2_LOGI(KERNEL, 10015, "guest CLOCK_MONOTONIC = kernel clock (host counter - %.3f s, measured within %.1f us)",
		 mono_offset_ns / 1e9, best / 1e3);
}

int nx2k_start(uint64_t mem_bytes, const char *extra_cmdline)
{
	nx2_mutex_init(&timer_lock, 0);
	if (!kthread_track_lock_ready) {
		nx2_mutex_init(&kthread_track_lock, 0);
		kthread_track_lock_ready = 1;
	}
	reap_unjoined_kthreads();
	if (!print_lock_ready) {
		nx2_mutex_init(&print_lock, 1);
		print_lock_ready = 1;
	}
	char cmd[512];
	/* vfb: /dev/fb0 for Qt's linuxfb (0.4); its pixels are the runtime's
	 * shared object of the device, the 4 MiB of the driver stay unused */
	snprintf(cmd, sizeof(cmd), "mem=%lluM loglevel=6 video=vfb:1280x720M-32@60 vfb.videomemorysize=3686400 %s",
		 (unsigned long long)(mem_bytes >> 20), extra_cmdline ? extra_cmdline : "");
	NX2_OP(KERNEL, 10010, "lkl_start_kernel %s", cmd);
	uint64_t t0 = nx2h_monotonic_ns();
	int rc = lkl_init(&lkl_host_ops);
	if (rc < 0) {
		NX2_LOGF(KERNEL, 10011, "lkl_init failed: %d", rc);
		return rc;
	}
	note_next_thread = 1;
	rc = lkl_start_kernel("%s", cmd);
	if (rc < 0) {
		NX2_LOGF(KERNEL, 10012, "kernel start failed: %d", rc);
		return rc;
	}
	measure_mono_offset();
	set_kernel_wall_clock();
	kernel_up = 1;
	/* orphaned guest processes become children of this (the host's) task:
	 * LKL has no init to take them (kernel/patches/0005) */
	long z[6] = { 0 };
	long rr = lkl_syscall(250 /* nx2_set_reaper */, z);
	if (rr)
		NX2_LOGW(KERNEL, 10014, "child reaper not set (%ld): an orphaned process would crash the kernel", rr);
	/* 127.0.0.1 is there without a network, too: programs talk to parts of
	 * themselves over it (Audacity to the helper that looks at plug-ins) */
	rr = lkl_if_up(1);
	if (rr)
		NX2_LOGW(KERNEL, 10018, "no loopback address (%ld)", rr);
	NX2_LOGI(KERNEL, 10013, "kernel up in %.1f ms, %u kernel threads", (nx2h_monotonic_ns() - t0) / 1e6,
		 kthreads);
	return 0;
}

void nx2k_stop(void)
{
	nx2k_net_stop();   /* its poll thread ends before the kernel */
	NX2_OP(SHUTDOWN, 30100, "kernel halt");
	long rc = lkl_sys_halt();
	timer_stop = 1;
	__atomic_fetch_add(&timer_seq, 1, __ATOMIC_RELEASE);
	nx2h_wake_address(&timer_seq, 1);
	if (timer_thread_started)
		nx2h_thread_join(timer_thread);
	lkl_cleanup();
	if (run_kernel_thread) {
		track_kthread_take(run_kernel_thread);
		nx2h_thread_join(run_kernel_thread);   /* ended with the idle task at the halt */
		run_kernel_thread = 0;
	}
	reap_unjoined_kthreads();
	NX2_LOGI(SHUTDOWN, 30101, "kernel halted (%ld), kernel threads left %u, peak %u", rc, kthreads,
		 kthreads_peak);
}

void nx2k_stats(uint32_t *threads, uint32_t *peak)
{
	*threads = kthreads;
	*peak = kthreads_peak;
}

/* upstream tools/lkl/lib/fs.c reports errors with this (utils.c upstream) */
/* LKL's tools/lkl/lib helpers (net.c, virtio_net.c) name errors with this;
 * utils.c is not built (its printf/bug/perror are ours) */
const char *lkl_strerror(int err)
{
	static char b[24];
	snprintf(b, sizeof(b), "errno %d", err < 0 ? -err : err);
	return b;
}

void lkl_perror(char *msg, int err)
{
	NX2_LOGE(KERNEL, 10020, "%s: error %d", msg, err);
}

/* ---- nx2drm (kernel/drm/nx2drm.c) tells the host which buffer to show ---- */
static struct nx2k_scanout scanout;
static struct nx2_mutex scanout_lock;   /* all zero = unlocked, not recursive (nx2_mutex_init) */
#ifdef NX2_SIM
static void (*flip_observer)(uint64_t);

void nx2k_observe_flips(void (*observer)(uint64_t ns))
{
	nx2_mutex_lock(&scanout_lock);
	flip_observer = observer;
	nx2_mutex_unlock(&scanout_lock);
}
#endif

void nx2_drm_scanout(const void *vaddr, unsigned int pitch, unsigned int width, unsigned int height,
		     unsigned int fourcc, int x, int y);
void nx2_drm_scanout(const void *vaddr, unsigned int pitch, unsigned int width, unsigned int height,
		     unsigned int fourcc, int x, int y)
{
	nx2_mutex_lock(&scanout_lock);
	int changed = scanout.pitch != pitch || scanout.width != width || scanout.height != height ||
		      scanout.fourcc != fourcc || !scanout.vaddr != !vaddr;
	scanout.vaddr = vaddr;
	scanout.pitch = pitch;
	scanout.width = width;
	scanout.height = height;
	scanout.fourcc = fourcc;
	scanout.x = x;
	scanout.y = y;
	scanout.seq++;
#ifdef NX2_SIM
	if (flip_observer && vaddr)
		flip_observer(nx2h_monotonic_ns());
#endif
	nx2_mutex_unlock(&scanout_lock);
	if (changed)
		NX2_LOGI(GFX, 16120, "kms scanout %p %ux%u at %d,%d pitch %u fourcc %#x", vaddr, width, height, x, y,
			 pitch, fourcc);
}

void nx2_drm_cursor(const void *vaddr, unsigned int pitch, unsigned int width, unsigned int height, int x, int y);
void nx2_drm_cursor(const void *vaddr, unsigned int pitch, unsigned int width, unsigned int height, int x, int y)
{
	nx2_mutex_lock(&scanout_lock);
	scanout.cur = vaddr;
	scanout.cur_pitch = pitch;
	scanout.cur_w = width;
	scanout.cur_h = height;
	scanout.cur_x = x;
	scanout.cur_y = y;
	nx2_mutex_unlock(&scanout_lock);
}

/* nx2drm's vblank: raised by the host at every refresh of the real screen
 * while the guest asks for it (gfx/display.c) */
static volatile int vblank_irq, vblank_on;
void nx2_drm_vblank_source(int irq, int on);
void nx2_drm_vblank_source(int irq, int on)
{
	vblank_irq = irq;
	__atomic_store_n(&vblank_on, on, __ATOMIC_RELEASE);
}

void nx2k_vblank(void)
{
	if (__atomic_load_n(&vblank_on, __ATOMIC_ACQUIRE))
		lkl_trigger_irq(vblank_irq);
}

/* display buffers of nx2drm: host memory (kernel, programs and host share
 * one address space); 2 MiB aligned, zeroed */
void *nx2_drm_host_alloc(unsigned long size);
void nx2_drm_host_free(void *p, unsigned long size);
void *nx2_drm_host_alloc(unsigned long size)
{
	void *p = NULL;
	if (posix_memalign(&p, 2u << 20, size))
		p = NULL;
	if (p)
		memset(p, 0, size);
	NX2_LOGD(GFX, 16121, "kms buffer %lu KiB at %p", size >> 10, p);
	return p;
}

void nx2_drm_host_free(void *p, unsigned long size)
{
	nx2_mutex_lock(&scanout_lock);
	/* The published address can be inside the allocation (clipped plane). */
	if ((uintptr_t)scanout.vaddr - (uintptr_t)p < size) {
		scanout.vaddr = NULL;
		scanout.seq++;
	}
	if ((uintptr_t)scanout.cur - (uintptr_t)p < size)
		scanout.cur = NULL;
	nx2_mutex_unlock(&scanout_lock);
	free(p);
}

void nx2k_scanout_acquire(struct nx2k_scanout *out)
{
	nx2_mutex_lock(&scanout_lock);
	*out = scanout;
}

void nx2k_scanout_release(void)
{
	nx2_mutex_unlock(&scanout_lock);
}
