/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2host for the sandbox: Linux user space (native or qemu-aarch64) that
 * behaves like a Switch 2 game's process as far as NX2PC can tell.
 *
 * Enforced (an attempt fails as it would on the console):
 *   - memory is never writable and executable at once; images are mapped
 *     only whole, their staging pages become inaccessible;
 *   - the physical memory budget of the host profile;
 *   - RO's table of image mappings (4096) and the thread resource limit;
 *   - the kernel system resource (KSystemResource) budget, with a cost model
 *     of page tables and memory blocks (see COST_* below). This is a model,
 *     not a measurement: docs/SANDBOX.md says what it is based on, and the
 *     console's diagnostics correct it.
 *   - a guest fault ends everything (the fault handler reports and exits,
 *     as on the console where the whole game process dies).
 * Fault injection (NX2SIM_FAULTS): see parse_faults().
 */
#define _GNU_SOURCE
#include "nx2host.h"
#include "../holds.h"
#include "../horizon/exit_policy.h"
#include "nx2sim.h"
#include "nx2diag.h"
#include "nx2trace.h"

#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

/* ---------- profiles (values: docs/BESTANDSAUFNAHME.md) ---------- */
struct profile {
	const char *name, *title;
	uint64_t mem_total, mem_used_by_game, nro_reserve;
	uint64_t sysres_total, sysres_used_at_start;
	int thread_limit;          /* estimate until measured on the console */
	int cores;
};
#define MiB (1024ULL * 1024)
#define KiB 1024ULL
static const struct profile profiles[] = {
	/* Civilization VII. NX2SIM_SYSRES_START=1464 models the worst observed start. */
	{ "civ7", "0100c3601518c000", 6869 * MiB, 4127 * MiB, 96 * MiB, 2048 * KiB, 330 * KiB, 64, 6 },
	/* Mario Kart World: 9024 MB, 4806 MB used, 65536 KiB sysres (measured) */
	{ "mkw", "0400c3f00006e000", 9024 * MiB, 4806 * MiB, 96 * MiB, 65536 * KiB, 3772 * KiB, 128, 6 },
	/* Session 29: the loader heap is counted as used by the OS, yet
	 * 8803 MiB was available to malloc, less the host reserve of 256. */
	{ "mkw-064", "0400c3f00006e000", 9024 * MiB, 221 * MiB, 256 * MiB, 65536 * KiB, 272 * KiB, 128, 6 },
	/* Synthetic pressure: civ7 kernel limits, smaller guest memory budget. */
	{ "stress", "sim:stress", 512 * MiB, 0, 0, 2048 * KiB, 330 * KiB, 64, 6 },
};

/* Kernel cost model. Horizon allocates page tables and KMemoryBlocks of an
 * application with a system resource from that resource. */
#define COST_L3_TABLE 4096ULL   /* per 2 MiB of address space mapped with 4 KiB pages */
#define COST_L2_TABLE 4096ULL   /* per 1 GiB of address space touched */
#define COST_BLOCK 64ULL        /* per KMemoryBlock (one per run of equal state) */
#define COST_THREAD 1024ULL     /* TLS slot share + stack mapping blocks */
/* Civ VII 0.4.1 Konsole: 1896 vs 1761 KiB with 201 live images. Attribute
 * the residual to staging metadata, rounded to the nearest byte per map.
 * Refund it on unmap, including the unmap before a RELRO remap. */
#define COST_STAGING 688ULL

#define DATA_WINDOW (64ULL << 30)
#define IMAGE_WINDOW (64ULL << 30)   /* as host/horizon asks for (0.5.0; was 8 GiB) */
#define IMAGE_PARTS 3                /* the window and two more of its size for huge reservations */
#define ALL_WINDOWS (DATA_WINDOW + IMAGE_PARTS * IMAGE_WINDOW)
#define MAX_IMAGE_MAPS 4096

static struct {
	const struct profile *p;
	struct nx2h_info info;
	struct nx2h_stats st;
	pthread_mutex_t lock;
	uint64_t data_base, image_base[IMAGE_PARTS];
	/* page-table bookkeeping: refcounts per 2 MiB and per 1 GiB slot */
	uint16_t *l3_ref;          /* ALL_WINDOWS / 2 MiB entries */
	uint16_t *l2_ref;
	uint64_t mem_budget;
	/* fault injection */
	struct { uint64_t every, after, count; } f_data, f_image, f_thread, f_sysres, f_io, f_crash;
	int f_selfid;
	char app_dir[512], diag_dir[512], exch_dir[512];
} S = { .lock = PTHREAD_MUTEX_INITIALIZER };

struct image_rec { uint64_t dst, len; void *stage; int64_t blocks; };
static struct image_rec images[MAX_IMAGE_MAPS];

/* stacks the sim allocated (charged to memory), refunded at join */
#define MAX_OWN_STACKS 4096
static struct { uint64_t t, size; } own_stacks[MAX_OWN_STACKS];

const char *nx2h_strerror(int e)
{
	switch (e) {
	case NX2H_OK: return "ok";
	case NX2H_ENOMEM: return "out of memory";
	case NX2H_ERESOURCE: return "kernel system resource exhausted (0xce01)";
	case NX2H_ELIMIT: return "resource limit reached (0x10801)";
	case NX2H_EINVAL: return "invalid argument";
	case NX2H_ENOSPACE: return "no free address range";
	case NX2H_EMAPS: return "RO mapping table full";
	case NX2H_EIO: return "I/O error";
	case NX2H_ETIMEDOUT: return "timed out";
	case NX2H_EAGAIN: return "try again";
	case NX2H_EFAULT_INJECTED: return "injected fault";
	default: return "?";
	}
}

/* ---------- fault injection ----------
 * NX2SIM_FAULTS="data:after=100,image:every=50,thread:after=20,sysres:after=10"
 *   selfid:every=1  nx2h_thread_self() no longer equals what create returned
 *                   (as on Horizon in 0.2.2: kernel bug "unbalanced put")
 *   after=N  the N+1-th call and all later ones fail
 *   every=N  every N-th call fails
 *   io:after=N     fail block requests before touching any buffer
 *   crash:after=N  terminate the simulator at image map attempt N+1
 * Each kind fails with the error its real counterpart gives (ENOMEM,
 * EMAPS/ERESOURCE, ELIMIT, ERESOURCE). */
static void parse_faults(void)
{
	const char *f = getenv("NX2SIM_FAULTS");
	if (!f)
		return;
	char buf[256];
	snprintf(buf, sizeof(buf), "%s", f);
	for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
		char kind[16];
		char mode[8];
		int n;
		if (sscanf(tok, "%15[^:]:%7[^=]=%d", kind, mode, &n) != 3 || n < 0)
			continue;
		if (!strcmp(kind, "selfid")) {
			S.f_selfid = n != 0;
			continue;
		}
		typeof(S.f_data) *t = !strcmp(kind, "data") ? &S.f_data : !strcmp(kind, "image") ? &S.f_image :
			!strcmp(kind, "thread") ? &S.f_thread : !strcmp(kind, "sysres") ? &S.f_sysres :
			!strcmp(kind, "io") ? &S.f_io : !strcmp(kind, "crash") ? &S.f_crash : NULL;
		if (!t)
			continue;
		if (!strcmp(mode, "after"))
			t->after = (uint64_t)n + 1;
		else if (!strcmp(mode, "every"))
			t->every = n;
	}
	NX2_LOGW(SIM, 1101, "fault injection active: %s", f);
}

static int inject(typeof(S.f_data) *t)
{
	t->count++;
	if (t->after && t->count >= t->after)
		return 1;
	if (t->every && t->count % t->every == 0)
		return 1;
	return 0;
}

/* Buffer IPC needs working space even after RO refuses new images. */
int nx2sim_io_error(void)
{
	pthread_mutex_lock(&S.lock);
	int fail = inject(&S.f_io) || S.p->sysres_total - S.st.sysres_used < 32 * KiB;
	pthread_mutex_unlock(&S.lock);
	return fail;
}

int nx2sim_parameter(const char *name, uint64_t max, uint64_t *value)
{
	const char *s = getenv(name);
	if (!s)
		return 0;
	char *end;
	errno = 0;
	uint64_t n = strtoull(s, &end, 10);
	if (errno || *s < '0' || *s > '9' || *end || n > max) {
		fprintf(stderr, "%s: invalid value '%s' (max %llu)\n", name, s, (unsigned long long)max);
		return NX2H_EINVAL;
	}
	*value = n;
	return 0;
}

/* ---------- kernel cost model ---------- */
static uint64_t l3_slots(void) { return ALL_WINDOWS >> 21; }

/* the part of the image window that holds [addr, addr + len), -1: none */
static int image_part(uint64_t addr, uint64_t len)
{
	for (int i = 0; i < IMAGE_PARTS; i++)
		if (S.image_base[i] && addr >= S.image_base[i] && len <= IMAGE_WINDOW &&
		    addr - S.image_base[i] <= IMAGE_WINDOW - len)
			return i;
	return -1;
}

static size_t slot_index(uint64_t addr, int shift)
{
	int part = image_part(addr, 1);
	uint64_t off = part < 0 ? addr - S.data_base :
				  DATA_WINDOW + (uint64_t)part * IMAGE_WINDOW + (addr - S.image_base[part]);
	return (size_t)(off >> shift);
}

/* Cost of adding (sign=+1) or removing (-1) the page tables for [addr,len).
 * large=1: 2 MiB aligned data that the kernel can map with block entries. */
static int64_t table_delta(uint64_t addr, uint64_t len, int sign, int large, int apply)
{
	int64_t cost = 0;
	if (!large) {
		for (uint64_t a = addr & ~((1ULL << 21) - 1); a < addr + len; a += 1ULL << 21) {
			size_t i = slot_index(a, 21);
			uint16_t r = S.l3_ref[i];
			if (sign > 0 && r == 0)
				cost += COST_L3_TABLE;
			if (sign < 0 && r == 1)
				cost -= COST_L3_TABLE;
			if (apply)
				S.l3_ref[i] = (uint16_t)(r + sign);
		}
	}
	for (uint64_t a = addr & ~((1ULL << 30) - 1); a < addr + len; a += 1ULL << 30) {
		size_t i = slot_index(a, 30);
		uint16_t r = S.l2_ref[i];
		if (sign > 0 && r == 0)
			cost += COST_L2_TABLE;
		if (sign < 0 && r == 1)
			cost -= COST_L2_TABLE;
		if (apply)
			S.l2_ref[i] = (uint16_t)(r + sign);
	}
	return cost;
}

/* as host/horizon: images, threads and protection changes keep a reserve of
 * the pool for IPC (the console's SD card access fails without it) */
static uint64_t sysres_reserve(void)
{
	uint64_t r = S.p->sysres_total / 32;
	if (r < (64ULL << 10))
		r = 64ULL << 10;
	if (r > (1ULL << 20))
		r = 1ULL << 20;
	return r;
}

static int sysres_charge_kept(int64_t bytes, uint64_t keep)
{
	if (bytes > 0) {
		if (inject(&S.f_sysres) || S.st.sysres_used + (uint64_t)bytes + keep > S.p->sysres_total) {
			S.st.failures_eresource++;
			if (keep && S.st.sysres_used + (uint64_t)bytes <= S.p->sysres_total) {
				static unsigned refused;
				if (!refused++ || refused % 50 == 0)
					NX2_LOGW(RES, 2020, "system resource %llu/%llu KiB: refused (%u so far), %llu KiB stay "
						 "reserved for the SD card", (unsigned long long)(S.st.sysres_used >> 10),
						 (unsigned long long)(S.p->sysres_total >> 10), refused,
						 (unsigned long long)(keep >> 10));
			}
			return NX2H_ERESOURCE;
		}
	}
	S.st.sysres_used = (uint64_t)((int64_t)S.st.sysres_used + bytes);
	if (S.st.sysres_used > S.st.sysres_peak)
		S.st.sysres_peak = S.st.sysres_used;
	return 0;
}

static int sysres_charge(int64_t bytes) { return sysres_charge_kept(bytes, 0); }

static int mem_charge(int64_t bytes)
{
	if (bytes > 0 && S.st.mem_used + (uint64_t)bytes > S.mem_budget) {
		S.st.failures_enomem++;
		return NX2H_ENOMEM;
	}
	S.st.mem_used = (uint64_t)((int64_t)S.st.mem_used + bytes);
	if (S.st.mem_used > S.st.mem_peak)
		S.st.mem_peak = S.st.mem_used;
	S.st.mem_free = S.mem_budget - S.st.mem_used;
	return 0;
}

/* ---------- the fault handler: isolate guest faults, crash on host faults ---------- */
static nx2h_guest_fault_fn volatile sim_guest_fault_hook;
static volatile int sim_fatal_flag;
static char sim_fatal_reason[160];

void nx2h_set_guest_fault_handler(nx2h_guest_fault_fn fn)
{
	__atomic_store_n(&sim_guest_fault_hook, fn, __ATOMIC_RELEASE);
}

void nx2h_request_fatal_shutdown(const char *reason)
{
	if (!__atomic_exchange_n(&sim_fatal_flag, 1, __ATOMIC_ACQ_REL))
		snprintf(sim_fatal_reason, sizeof(sim_fatal_reason), "%s", (reason && *reason) ? reason : "fatal error");
}

int nx2h_fatal_requested(void) { return __atomic_load_n(&sim_fatal_flag, __ATOMIC_ACQUIRE); }
void nx2h_thread_class(int urgent) { (void)urgent; }   /* Linux shares the CPUs by itself */
void nx2h_thread_turn(nx2h_thread_t t, int turn) { (void)t; (void)turn; }
void nx2h_thread_boost(nx2h_thread_t t) { (void)t; }
void nx2h_thread_settle(void) {}
/* As on the console: after a fatal error each thread leaves at its next wait. */
static __thread uint64_t self_token;
static volatile uint32_t running_threads;
static void quarantine(void)
{
	if (nx2h_fatal_requested() && self_token)
		nx2h_thread_exit();
}
static void wait_ms(int ms) { usleep((useconds_t)ms * 1000); }
int nx2h_running_threads(void) { return (int)__atomic_load_n(&running_threads, __ATOMIC_ACQUIRE); }
int nx2h_quiesce_threads(int timeout_ms) { return nx2_wait_workers(timeout_ms, nx2h_running_threads, wait_ms); }
const char *nx2h_fatal_reason(void) { return sim_fatal_reason[0] ? sim_fatal_reason : "fatal error"; }
void nx2h_arm_main_recovery(void *jmpbuf_ptr) { (void)jmpbuf_ptr; }
void nx2h_disarm_main_recovery(void) {}

#if defined(__aarch64__)
static inline uint64_t sim_raw_gettid(void)
{
	register uint64_t x0 __asm__("x0");
	register uint64_t x8 __asm__("x8") = 178; /* __NR_gettid */
	__asm__ volatile("svc #0" : "=r"(x0) : "r"(x8) : "memory");
	return x0;
}
#endif

static void on_fault(int sig, siginfo_t *si, void *uc)
{
#if defined(__aarch64__)
	ucontext_t *u = uc;
	struct nx2h_fault_ctx fc = {0};
	nx2h_guest_fault_fn hook = __atomic_load_n(&sim_guest_fault_hook, __ATOMIC_ACQUIRE);
	if (hook) {
		fc.sig = sig;
		fc.error_desc = 0;
		fc.esr = 0;
		fc.pc = (uint64_t)u->uc_mcontext.pc;
		fc.far = (uint64_t)(uintptr_t)si->si_addr;
		fc.sp = (uint64_t)u->uc_mcontext.sp;
		fc.lr = (uint64_t)u->uc_mcontext.regs[30];
		fc.x0 = (uint64_t)u->uc_mcontext.regs[0];
		fc.x16 = (uint64_t)u->uc_mcontext.regs[16];
		fc.host_key = sim_raw_gettid();
		uint64_t host_sp = 0, host_tp = 0;
		void (*recover_fn)(void *) = NULL;
		void *recover_arg = NULL;
		nx2h_fault_tramp_fn tramp = NULL;
		if (hook(&fc, &host_sp, &host_tp, &recover_fn, &recover_arg, &tramp)) {
			u->uc_mcontext.regs[0] = host_sp;
			u->uc_mcontext.regs[1] = host_tp;
			u->uc_mcontext.regs[2] = (uint64_t)(uintptr_t)recover_fn;
			u->uc_mcontext.regs[3] = (uint64_t)(uintptr_t)recover_arg;
			u->uc_mcontext.sp = host_sp;
			u->uc_mcontext.pc = (uint64_t)(uintptr_t)tramp;
			return;
		}
	}
	char d[640], trace[384];
	nx2h_trace_format(trace, sizeof(trace), &fc.trace);
	snprintf(d, sizeof(d), "signal %d at %p pc=%#llx lr=%#llx sp=%#llx x16=%#llx (non-guest fault) %s",
		 sig, si->si_addr, (unsigned long long)u->uc_mcontext.pc, (unsigned long long)u->uc_mcontext.regs[30],
		 (unsigned long long)u->uc_mcontext.sp, (unsigned long long)u->uc_mcontext.regs[16], trace);
#else
	(void)uc;
	char d[256];
	snprintf(d, sizeof(d), "signal %d at %p (non-guest fault)", sig, si->si_addr);
#endif
	nx2diag_crash("fault", d);
	_exit(128 + sig);
}

/* ---------- init ---------- */
static void dirs_init(void)
{
	const char *root = getenv("NX2SIM_SD");
	if (!root)
		root = "./sd";
	snprintf(S.app_dir, sizeof(S.app_dir), "%s/switch/NX2PC", root);
	snprintf(S.diag_dir, sizeof(S.diag_dir), "%s/NX2Diagnostics/NX2PC", root);
	snprintf(S.exch_dir, sizeof(S.exch_dir), "%s/NX2PC", root);
}

int nx2h_init(void)
{
	const char *pn = getenv("NX2SIM_PROFILE");
	if (pn && !strcmp(pn, "generic"))
		pn = "stress";   /* old functional-test spelling */
	S.p = &profiles[1];
	for (size_t i = 0; pn && i < sizeof(profiles) / sizeof(profiles[0]); i++)
		if (!strcmp(pn, profiles[i].name))
			S.p = &profiles[i];
	dirs_init();
	uint64_t mem = (S.p->mem_total - S.p->mem_used_by_game - S.p->nro_reserve) / MiB;
	uint64_t start = S.p->sysres_used_at_start / KiB;
	if (nx2sim_parameter("NX2SIM_MEM_MB", mem, &mem) ||
	    nx2sim_parameter("NX2SIM_SYSRES_START", S.p->sysres_total / KiB, &start))
		return NX2H_EINVAL;
	S.st.mem_free = S.mem_budget = mem * MiB;
	S.st.sysres_used = S.st.sysres_peak = start * KiB;

	/* Both windows 1 GiB aligned, so the page-table model's slots line up
	 * with the windows (as the kernel's tables line up with addresses). */
	const uint64_t G = 1ULL << 30;
	void *d = mmap(NULL, DATA_WINDOW + G, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (d == MAP_FAILED)
		return NX2H_ENOSPACE;
	S.data_base = ((uint64_t)d + G - 1) & ~(G - 1);
	/* NX2SIM_HUGE_PARTS=0: a console without room for more than the window */
	uint64_t parts = IMAGE_PARTS - 1;
	if (nx2sim_parameter("NX2SIM_HUGE_PARTS", IMAGE_PARTS - 1, &parts))
		return NX2H_EINVAL;
	for (uint64_t k = 0; k <= parts; k++) {
		void *im = mmap(NULL, IMAGE_WINDOW + G, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (im == MAP_FAILED)
			return NX2H_ENOSPACE;
		S.image_base[k] = ((uint64_t)im + G - 1) & ~(G - 1);
	}
	S.l3_ref = calloc(l3_slots(), sizeof(uint16_t));
	S.l2_ref = calloc((ALL_WINDOWS >> 30) + 1, sizeof(uint16_t));
	if (!S.l3_ref || !S.l2_ref)
		return NX2H_ENOMEM;

	struct nx2h_info *i = &S.info;
	snprintf(i->platform, sizeof(i->platform), "sim");
	snprintf(i->host_title, sizeof(i->host_title), "sim:%s", S.p->name);
	snprintf(i->profile, sizeof(i->profile), "%s", S.p->name);
	i->cores = S.p->cores;
	i->mem_total = S.p->mem_total;
	i->mem_avail_at_start = S.mem_budget;
	i->sysres_total = S.p->sysres_total;
	i->data_lo = S.data_base;
	i->data_hi = S.data_base + DATA_WINDOW;
	i->image_lo = S.image_base[0];
	i->image_hi = S.image_base[0] + IMAGE_WINDOW;
	for (uint64_t k = 0; k < parts; k++) {
		i->huge_lo[k] = S.image_base[k + 1];
		i->huge_hi[k] = S.image_base[k + 1] + IMAGE_WINDOW;
	}
	i->max_image_maps = MAX_IMAGE_MAPS;
	i->thread_limit = S.p->thread_limit;
	/* Conservative Cortex-A78C set, identical to the console backend:
	 * FP ASIMD AES PMULL SHA1 SHA2 CRC32 ATOMICS FPHP ASIMDHP ASIMDRDM
	 * LRCPC DCPOP ASIMDDP. No CPUID (EL0 ID register reads would fault on
	 * Horizon), no SVE, no PAC/BTI advertised. */
	i->hwcap = (1 << 0) | (1 << 1) | (1 << 3) | (1 << 4) | (1 << 5) | (1 << 6) | (1 << 7) |
		   (1 << 8) | (1 << 9) | (1 << 10) | (1 << 12) | (1 << 15) | (1 << 16) | (1 << 20);
	i->hwcap2 = 0;
	/* NX2SIM_DATA=anywhere: data where the host chooses, as on a console
	 * whose loader gave the heap all memory */
	i->data_anywhere = getenv("NX2SIM_DATA") && !strcmp(getenv("NX2SIM_DATA"), "anywhere");

	struct sigaction sa = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO };
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
	sigaction(SIGTRAP, &sa, NULL);
	parse_faults();
	return 0;
}

const struct nx2h_info *nx2h_info(void) { return &S.info; }

void nx2h_stats(struct nx2h_stats *st)
{
	pthread_mutex_lock(&S.lock);
	*st = S.st;
	pthread_mutex_unlock(&S.lock);
}

/* sim: nothing is handed back here; what is still mapped counts as odd,
 * so tests see leaks the console would show as changed heap blocks */
int nx2h_fini(void)
{
	pthread_mutex_lock(&S.lock);
	uint64_t bytes = S.st.data_bytes;
	pthread_mutex_unlock(&S.lock);
	if (bytes)
		NX2_LOGW(MEM, 3050, "%llu data bytes still held at exit", (unsigned long long)bytes);
	return bytes != 0;
}

void nx2h_report(const char *why)
{
	struct nx2h_stats st;
	nx2h_stats(&st);
	NX2_LOGI(RES, 2000, "%s: profile=%s mem used=%llu MiB free=%llu MiB sysres=%llu/%llu KiB (peak %llu) "
		 "images=%d (peak %d)/%d threads=%d (peak %d)/%d data_bytes=%llu fail enomem=%llu eres=%llu elimit=%llu",
		 why, S.p->name, (unsigned long long)(st.mem_used / MiB), (unsigned long long)(st.mem_free / MiB),
		 (unsigned long long)(st.sysres_used / KiB), (unsigned long long)(S.p->sysres_total / KiB),
		 (unsigned long long)(st.sysres_peak / KiB), st.image_maps, st.image_maps_peak, MAX_IMAGE_MAPS,
		 st.threads, st.threads_peak, S.p->thread_limit, (unsigned long long)st.data_bytes,
		 (unsigned long long)st.failures_enomem, (unsigned long long)st.failures_eresource,
		 (unsigned long long)st.failures_elimit);
}

/* ---------- data memory ---------- */
static int in_data(uint64_t a, uint64_t len)
{
	return a >= S.data_base && len <= DATA_WINDOW && a - S.data_base <= DATA_WINDOW - len;
}

/* Coalescing free-list over [S.data_base, S.data_base + DATA_WINDOW) used ONLY
 * when a caller passes *addr = 0 (NX2SIM_DATA=anywhere, modeling Horizon's
 * reusable memalign heap). When the runtime supplies explicit addresses from
 * rt/mm/va.c (*addr != 0), sim.c does not touch this table at all. */
#define MAX_DATA_HOLES 16384
struct data_hole { uint64_t lo, hi; };
static struct data_hole data_holes[MAX_DATA_HOLES];
static size_t data_nholes;
static int data_holes_inited;
static struct nx2h_hold *holds;

static void data_holes_init_once(void)
{
	if (data_holes_inited || !S.data_base)
		return;
	data_holes[0].lo = S.data_base;
	data_holes[0].hi = S.data_base + DATA_WINDOW;
	data_nholes = 1;
	data_holes_inited = 1;
}

static void data_hole_free(uint64_t lo, uint64_t len)
{
	if (!data_holes_inited)
		return;
	uint64_t hi = lo + len;
	size_t i = 0;
	while (i < data_nholes && data_holes[i].hi < lo)
		i++;
	size_t j = i;
	while (j < data_nholes && data_holes[j].lo <= hi) {
		if (data_holes[j].lo < lo) lo = data_holes[j].lo;
		if (data_holes[j].hi > hi) hi = data_holes[j].hi;
		j++;
	}
	if (j > i) {
		data_holes[i].lo = lo;
		data_holes[i].hi = hi;
		if (j > i + 1) {
			memmove(&data_holes[i + 1], &data_holes[j], (data_nholes - j) * sizeof(*data_holes));
			data_nholes -= (j - i - 1);
		}
		return;
	}
	if (data_nholes < MAX_DATA_HOLES) {
		memmove(&data_holes[i + 1], &data_holes[i], (data_nholes - i) * sizeof(*data_holes));
		data_holes[i].lo = lo;
		data_holes[i].hi = hi;
		data_nholes++;
	}
}

static void data_hole_remove(uint64_t lo, uint64_t len)
{
	if (!data_holes_inited)
		return;
	uint64_t hi = lo + len;
	for (size_t i = 0; i < data_nholes; i++) {
		if (data_holes[i].hi <= lo)
			continue;
		if (data_holes[i].lo >= hi)
			break;
		uint64_t hlo = data_holes[i].lo, hhi = data_holes[i].hi;
		if (lo <= hlo && hi >= hhi) {
			memmove(&data_holes[i], &data_holes[i + 1], (data_nholes - i - 1) * sizeof(*data_holes));
			data_nholes--;
			i--;
		} else if (lo <= hlo) {
			data_holes[i].lo = hi;
		} else if (hi >= hhi) {
			data_holes[i].hi = lo;
		} else {
			data_holes[i].hi = lo;
			if (data_nholes < MAX_DATA_HOLES) {
				memmove(&data_holes[i + 2], &data_holes[i + 1],
					(data_nholes - i - 1) * sizeof(*data_holes));
				data_holes[i + 1].lo = hi;
				data_holes[i + 1].hi = hhi;
				data_nholes++;
			}
			break;
		}
	}
}

static uint64_t data_hole_alloc(uint64_t len, uint64_t align, int pid)
{
	data_holes_init_once();
	for (size_t i = 0; i < data_nholes; i++) {
		uint64_t a = nx2_place(holds, pid, data_holes[i].lo, data_holes[i].hi, len, align, 0);
		if (a) {
			data_hole_remove(a, len);
			return a;
		}
	}
	return 0;
}

int nx2h_data_map(uint64_t *addr, uint64_t len)
{
	return nx2h_data_map_private(addr, len, 0);
}

int nx2h_data_map_private(uint64_t *addr, uint64_t len, int pid)
{
	if (!len || len % NX2H_PAGE)
		return NX2H_EINVAL;
	pthread_mutex_lock(&S.lock);
	int rc = 0;
	uint64_t a = *addr;
	int picked = 0;
	if (inject(&S.f_data)) {
		rc = NX2H_ENOMEM;
		S.st.failures_enomem++;
		goto out;
	}
	if (!a) {
		uint64_t align = len >= (2ULL << 20) ? (2ULL << 20) : NX2H_PAGE;
		a = data_hole_alloc(len, align, pid);
		if (!a || !in_data(a, len)) {
			rc = NX2H_ENOSPACE;
			goto out;
		}
		picked = 1;
	} else if (!in_data(a, len) || a % NX2H_PAGE) {
		rc = NX2H_EINVAL;
		goto out;
	} else if (data_holes_inited) {
		size_t i = 0;
		while (i < data_nholes && a >= data_holes[i].hi)
			i++;
		if (i == data_nholes || a < data_holes[i].lo || len > data_holes[i].hi - a) {
			rc = NX2H_ENOSPACE;
			goto out;
		}
		data_hole_remove(a, len);
		picked = 1;
	}
	int large = !(a & ((2ULL << 20) - 1)) && !(len & ((2ULL << 20) - 1));
	int64_t cost = table_delta(a, len, +1, large, 0) + (int64_t)COST_BLOCK;
	if ((rc = mem_charge((int64_t)len))) {
		if (picked) data_hole_free(a, len);
		goto out;
	}
	if ((rc = sysres_charge(cost))) {
		mem_charge(-(int64_t)len);
		if (picked) data_hole_free(a, len);
		goto out;
	}
	if (mmap((void *)a, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) ==
	    MAP_FAILED) {
		sysres_charge(-cost);
		mem_charge(-(int64_t)len);
		if (picked) data_hole_free(a, len);
		rc = NX2H_ENOMEM;
		goto out;
	}
	table_delta(a, len, +1, large, 1);
	S.st.data_bytes += len;
	*addr = a;
out:
	pthread_mutex_unlock(&S.lock);
	return rc;
}

int nx2h_data_protect(uint64_t addr, uint64_t len, int prot)
{
	if (prot & NX2H_PROT_X)
		return NX2H_EINVAL;      /* data is never executable on Horizon */
	if (!in_data(addr, len) || addr % NX2H_PAGE || len % NX2H_PAGE)
		return NX2H_EINVAL;
	pthread_mutex_lock(&S.lock);
	/* a protection change splits a block into up to three */
	int rc = sysres_charge_kept(2 * (int64_t)COST_BLOCK, sysres_reserve() / 2);
	if (!rc) {
		int p = (prot & NX2H_PROT_R ? PROT_READ : 0) | (prot & NX2H_PROT_W ? PROT_WRITE : 0);
		if (mprotect((void *)addr, len, p) < 0) {
			sysres_charge(-2 * (int64_t)COST_BLOCK);
			rc = NX2H_EINVAL;
		}
	}
	pthread_mutex_unlock(&S.lock);
	return rc;
}

static int data_release(uint64_t addr, uint64_t len, struct nx2h_hold *h, int pid)
{
	if (!in_data(addr, len) || addr % NX2H_PAGE || len % NX2H_PAGE)
		return NX2H_EINVAL;
	pthread_mutex_lock(&S.lock);
	if (len > S.st.data_bytes ||
	    mmap((void *)addr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED) {
		pthread_mutex_unlock(&S.lock);
		return NX2H_EINVAL;
	}
	int large = !(addr & ((2ULL << 20) - 1)) && !(len & ((2ULL << 20) - 1));
	int64_t cost = table_delta(addr, len, -1, large, 1) - (int64_t)COST_BLOCK;
	sysres_charge(cost);
	mem_charge(-(int64_t)len);
	S.st.data_bytes -= len;
	if (h) {
		*h = (struct nx2h_hold){addr, len, pid, holds};
		holds = h;
	}
	data_hole_free(addr, len);
	pthread_mutex_unlock(&S.lock);
	return 0;
}

int nx2h_data_unmap(uint64_t addr, uint64_t len)
{
	return data_release(addr, len, NULL, 0);
}

int nx2h_data_discard(struct nx2h_hold *h, uint64_t addr, uint64_t len, int pid)
{
	return data_release(addr, len, h, pid);
}

void nx2h_data_forget(struct nx2h_hold *h)
{
	pthread_mutex_lock(&S.lock);
	nx2_hold_remove(&holds, h);
	pthread_mutex_unlock(&S.lock);
}

/* ---------- images ---------- */
void *nx2h_stage_alloc(uint64_t len)
{
	if (!len || len % NX2H_PAGE)
		return NULL;
	pthread_mutex_lock(&S.lock);
	int rc = mem_charge((int64_t)len);
	pthread_mutex_unlock(&S.lock);
	if (rc)
		return NULL;
	void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) {
		pthread_mutex_lock(&S.lock);
		mem_charge(-(int64_t)len);
		pthread_mutex_unlock(&S.lock);
		return NULL;
	}
	return p;
}

void nx2h_stage_free(void *p, uint64_t len)
{
	munmap(p, len);
	pthread_mutex_lock(&S.lock);
	mem_charge(-(int64_t)len);
	pthread_mutex_unlock(&S.lock);
}

/* Keep only live images, ordered by address under S.lock. Insertion and
 * removal move a suffix, usually empty for sequential loads and RELRO. */
static int image_index(uint64_t dst)
{
	int lo = 0, hi = S.st.image_maps;
	while (lo < hi) {
		int mid = lo + (hi - lo) / 2;
		if (images[mid].dst < dst)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

int nx2h_image_find(uint64_t len, uint64_t *addr)
{
	if (!len || len > IMAGE_WINDOW)
		return NX2H_ENOSPACE;
	pthread_mutex_lock(&S.lock);
	uint64_t a = S.image_base[0] + NX2H_PAGE * 16;
	for (int i = 0; i < S.st.image_maps; i++) {
		if (a + len <= images[i].dst)
			break;
		uint64_t end = images[i].dst + images[i].len + NX2H_PAGE;
		if (end > a)
			a = (end + 0xffff) & ~0xffffULL;
	}
	int rc = a + len <= S.image_base[0] + IMAGE_WINDOW ? 0 : NX2H_ENOSPACE;
	if (!rc)
		*addr = a;
	pthread_mutex_unlock(&S.lock);
	return rc;
}

int nx2h_image_map(uint64_t dst, void *stage, uint64_t len, const struct nx2h_range *r, int count)
{
	if (!len || len % NX2H_PAGE || dst % NX2H_PAGE || (uint64_t)stage % NX2H_PAGE)
		return NX2H_EINVAL;
	if (image_part(dst, len) < 0)
		return NX2H_EINVAL;
	uint64_t prev_end = 0;
	for (int i = 0; i < count; i++) {
		if (r[i].offset % NX2H_PAGE || r[i].size % NX2H_PAGE || r[i].offset < prev_end ||
		    r[i].offset > len || r[i].size > len - r[i].offset)
			return NX2H_EINVAL;
		if ((r[i].prot & NX2H_PROT_W) && (r[i].prot & NX2H_PROT_X))
			return NX2H_EINVAL;   /* RO never maps a page RWX */
		prev_end = r[i].offset + r[i].size;
	}
	pthread_mutex_lock(&S.lock);
	int rc = 0, slot = -1;
	if (inject(&S.f_crash)) {
		pthread_mutex_unlock(&S.lock);
		nx2diag_crash("injected crash", "NX2SIM_FAULTS at image map");
		_exit(128 + SIGSEGV);
	}
	if (inject(&S.f_image)) {
		rc = NX2H_EMAPS;
		goto out;
	}
	if (S.st.image_maps == MAX_IMAGE_MAPS) {
		rc = NX2H_EMAPS;
		goto out;
	}
	slot = image_index(dst);
	if ((slot && images[slot - 1].dst + images[slot - 1].len > dst) ||
	    (slot < S.st.image_maps && dst + len > images[slot].dst)) {
		rc = NX2H_EINVAL; /* MAP_FIXED must not discard a live image */
		goto out;
	}
	/* blocks: one per range plus the uncovered runs, plus the source's
	 * state change */
	int64_t blocks = (int64_t)COST_BLOCK * (2 * count + 2) + COST_STAGING;
	int64_t cost = table_delta(dst, len, +1, 0, 0) + blocks;
	if ((rc = sysres_charge_kept(cost, sysres_reserve())))
		goto out;
	/* The image takes the staging pages' contents: remap them at dst
	 * (mremap keeps the pages, as svcMapProcessCodeMemory aliases them). */
	void *m = mremap(stage, len, len, MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP, (void *)dst);
	if (m == MAP_FAILED) {
		/* older kernels / qemu: copy */
		m = mmap((void *)dst, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
		if (m == MAP_FAILED) {
			sysres_charge(-cost);
			rc = NX2H_ENOMEM;
			goto out;
		}
		memcpy(m, stage, len);
	}
	/* staging becomes inaccessible while mapped */
	mprotect(stage, len, PROT_NONE);
	mprotect((void *)dst, len, PROT_READ);
	for (int i = 0; i < count; i++) {
		int p = (r[i].prot & NX2H_PROT_R ? PROT_READ : 0) | (r[i].prot & NX2H_PROT_W ? PROT_WRITE : 0) |
			(r[i].prot & NX2H_PROT_X ? PROT_EXEC : 0);
		mprotect((void *)(dst + r[i].offset), r[i].size, p);
	}
	__builtin___clear_cache((char *)dst, (char *)dst + len);
	table_delta(dst, len, +1, 0, 1);
	memmove(images + slot + 1, images + slot, (S.st.image_maps - slot) * sizeof(*images));
	images[slot] = (struct image_rec){ dst, len, stage, blocks };
	if (++S.st.image_maps > S.st.image_maps_peak)
		S.st.image_maps_peak = S.st.image_maps;
out:
	pthread_mutex_unlock(&S.lock);
	return rc;
}

int nx2h_image_unmap(uint64_t dst, void *stage, uint64_t len)
{
	pthread_mutex_lock(&S.lock);
	int rc = NX2H_EINVAL;
	int i = image_index(dst);
	if (i < S.st.image_maps && images[i].dst == dst && images[i].len == len && images[i].stage == stage) {
		/* contents go back to the staging pages */
		mprotect((void *)dst, len, PROT_READ);
		mprotect(stage, len, PROT_READ | PROT_WRITE);
		memcpy(stage, (void *)dst, len);
		mmap((void *)dst, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
		sysres_charge(table_delta(dst, len, -1, 0, 1) - images[i].blocks);
		S.st.image_maps--;
		memmove(images + i, images + i + 1, (S.st.image_maps - i) * sizeof(*images));
		rc = 0;
	}
	pthread_mutex_unlock(&S.lock);
	return rc;
}

int nx2h_image_write(uint64_t dst, const void *bytes, uint64_t len)
{
	pthread_mutex_lock(&S.lock);
	int rc = NX2H_EINVAL;
	int i = image_index(dst);
	if (i == S.st.image_maps || images[i].dst != dst)
		i--;
	if (i >= 0 && len && len <= images[i].len && dst - images[i].dst <= images[i].len - len) {
		uint64_t pg = dst & ~(NX2H_PAGE - 1), pe = (dst + len + NX2H_PAGE - 1) & ~(NX2H_PAGE - 1);
		/* RO writes through its own alias; emulate by a short RW window
		 * (other threads must not run this code meanwhile: same rule as RO) */
		mprotect((void *)pg, pe - pg, PROT_READ | PROT_WRITE);
		memcpy((void *)dst, bytes, len);
		mprotect((void *)pg, pe - pg, PROT_READ | PROT_EXEC);
		__builtin___clear_cache((char *)dst, (char *)dst + len);
		rc = 0;
	}
	pthread_mutex_unlock(&S.lock);
	return rc;
}

void nx2h_icache_sync(uint64_t addr, uint64_t len)
{
	__builtin___clear_cache((char *)addr, (char *)(addr + len));
}

/* ---------- threads ---------- */
struct tstart { void (*fn)(void *); void *arg; void *stack; uint64_t size; int own_stack; };

static void *thread_tramp(void *p)
{
	struct tstart t = *(struct tstart *)p;
	free(p);
	self_token = 1;
	t.fn(t.arg);
	nx2_worker_leave(&self_token, &running_threads);
	return NULL;
}

int nx2h_thread_create(nx2h_thread_t *out, void (*fn)(void *), void *arg, void *stack, uint64_t size,
		       int core_hint)
{
	pthread_mutex_lock(&S.lock);
	int rc = 0;
	if (inject(&S.f_thread) || S.st.threads >= S.p->thread_limit) {
		S.st.failures_elimit++;
		rc = NX2H_ELIMIT;
	} else if ((rc = sysres_charge_kept((int64_t)COST_THREAD, sysres_reserve() / 2)) == 0) {
		if ((rc = mem_charge(stack ? 0 : (int64_t)size)))
			sysres_charge(-(int64_t)COST_THREAD);
	}
	if (!rc && ++S.st.threads > S.st.threads_peak)
		S.st.threads_peak = S.st.threads;
	pthread_mutex_unlock(&S.lock);
	if (rc)
		return rc;
	struct tstart *t = malloc(sizeof(*t));
	*t = (struct tstart){ fn, arg, stack, size, !stack };
	pthread_attr_t a;
	pthread_attr_init(&a);
	if (stack)
		pthread_attr_setstack(&a, stack, size);
	else
		pthread_attr_setstacksize(&a, size);
	pthread_t pt;
	__atomic_fetch_add(&running_threads, 1, __ATOMIC_ACQ_REL);
	if (pthread_create(&pt, &a, thread_tramp, t)) {
		__atomic_fetch_sub(&running_threads, 1, __ATOMIC_ACQ_REL);
		free(t);
		pthread_attr_destroy(&a);
		pthread_mutex_lock(&S.lock);
		S.st.threads--;
		sysres_charge(-(int64_t)COST_THREAD);
		mem_charge(stack ? 0 : -(int64_t)size);
		pthread_mutex_unlock(&S.lock);
		return NX2H_ELIMIT;
	}
	pthread_attr_destroy(&a);
	*out = (nx2h_thread_t)pt;
	(void)core_hint;
	if (!stack) {
		pthread_mutex_lock(&S.lock);
		for (int i = 0; i < MAX_OWN_STACKS; i++)
			if (!own_stacks[i].t) {
				own_stacks[i].t = (uint64_t)pt;
				own_stacks[i].size = size;
				break;
			}
		pthread_mutex_unlock(&S.lock);
	}
	return 0;
}

void nx2h_thread_exit(void)
{
	nx2_worker_leave(&self_token, &running_threads);
	pthread_exit(NULL);
}

int nx2h_thread_join(nx2h_thread_t t)
{
	/* as on Horizon: only threads of nx2h_thread_create, never the caller
	 * (LKL joins tid 0 after a failed create, and its own tid at halt) */
	if (!t || t == nx2h_thread_self())
		return NX2H_EINVAL;
	if (pthread_join((pthread_t)t, NULL))
		return NX2H_EINVAL;
	pthread_mutex_lock(&S.lock);
	S.st.threads--;
	sysres_charge(-(int64_t)COST_THREAD);
	/* own stacks were charged; caller-provided stacks were not */
	for (int i = 0; i < MAX_OWN_STACKS; i++)
		if (own_stacks[i].t == t) {
			mem_charge(-(int64_t)own_stacks[i].size);
			own_stacks[i].t = 0;
			break;
		}
	pthread_mutex_unlock(&S.lock);
	return 0;
}

nx2h_thread_t nx2h_thread_self(void)
{
	return (nx2h_thread_t)pthread_self() ^ (S.f_selfid ? 0x10 : 0);
}

static volatile uint64_t probe_seen;
static void probe_entry(void *arg) { (void)arg; probe_seen = nx2h_thread_self(); }
int nx2h_thread_selftest(void)
{
	nx2h_thread_t t = 0;
	probe_seen = 0;
	if (nx2h_thread_create(&t, probe_entry, NULL, NULL, 64 * 1024, -1))
		return -1;
	uint64_t id = t;
	nx2h_thread_join(t);
	return probe_seen == id && id != nx2h_thread_self();
}

uint64_t nx2h_thread_cpu_ns(nx2h_thread_t t)
{
	clockid_t c;
	struct timespec ts;
	if (pthread_getcpuclockid((pthread_t)t, &c) || clock_gettime(c, &ts))
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

int nx2h_threads_cpu(struct nx2h_thread_cpu *out, int max)
{
	(void)out; (void)max;
	return 0;   /* use top on the machine that runs the sandbox */
}

void nx2h_vsync_wait(void)
{
	static uint64_t next;
	uint64_t now = nx2h_monotonic_ns();
	next = next + 16666667 > now ? next + 16666667 : now + 16666667;
	nx2h_sleep_ns(next - now);
}
void nx2h_vsync_close(void) {}

void nx2h_yield(void)
{
	quarantine();
	sched_yield();
}

void nx2h_sleep_ns(uint64_t ns)
{
	struct timespec ts = { (time_t)(ns / 1000000000ULL), (long)(ns % 1000000000ULL) };
	quarantine();
	while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
		;
	quarantine();
}

int nx2h_wait_on_address(volatile uint32_t *addr, uint32_t expected, int64_t timeout_ns)
{
	/* endless waits return now and then, as on the console */
	int64_t slice = nx2_wait_slice(timeout_ns);
	struct timespec ts = { slice / 1000000000LL, slice % 1000000000LL };
	quarantine();
	long r = syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, expected, &ts, NULL, 0);
	int timed_out = r < 0 && errno == ETIMEDOUT;
	quarantine();
	if (timed_out && timeout_ns >= 0)
		return NX2H_ETIMEDOUT;
	return 0;
}

int nx2h_wake_address(volatile uint32_t *addr, int count)
{
	long r = syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, count, NULL, NULL, 0);
	return r < 0 ? NX2H_EINVAL : (int)r;
}

/* ---------- thread-local slots ---------- */
int nx2h_tls_alloc(nx2h_tls_key *key, void (*destructor)(void *))
{
	pthread_key_t k;
	if (pthread_key_create(&k, destructor))
		return NX2H_ELIMIT;
	*key = (nx2h_tls_key)k;
	return 0;
}
void nx2h_tls_free(nx2h_tls_key key) { pthread_key_delete((pthread_key_t)key); }
int nx2h_tls_set(nx2h_tls_key key, void *v) { return pthread_setspecific((pthread_key_t)key, v) ? NX2H_EINVAL : 0; }
void *nx2h_tls_get(nx2h_tls_key key) { return pthread_getspecific((pthread_key_t)key); }

/* ---------- time, random, paths, exit ---------- */
uint64_t nx2h_monotonic_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

int64_t nx2h_wall_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}

int nx2h_timezone_name(char *buf, size_t size)
{
	if (!buf || size < 4)
		return -1;
	char link[256];
	ssize_t n = readlink("/etc/localtime", link, sizeof(link) - 1);
	if (n > 0) {
		link[n] = 0;
		const char *p = strstr(link, "zoneinfo/");
		if (p && p[9]) {
			snprintf(buf, size, "%s", p + 9);
			return 0;
		}
	}
	snprintf(buf, size, "UTC");
	return 0;
}

/* ---- network: the PC's sockets; its resolver from /etc/resolv.conf ---- */
static int sim_net_ready;
int nx2h_net_ready(void) { return sim_net_ready; }

int nx2h_net_init(uint32_t *dns, uint32_t *dns2)
{
	*dns = *dns2 = 0;
	if (getenv("NX2SIM_NO_NET"))
		return NX2H_EINVAL;
	FILE *f = fopen("/etc/resolv.conf", "r");
	char line[256];
	while (f && fgets(line, sizeof(line), f)) {
		char ip[64];
		if (sscanf(line, "nameserver %63s", ip) == 1 && strchr(ip, '.')) {
			struct in_addr a;
			if (inet_aton(ip, &a)) {
				if (!*dns)
					*dns = a.s_addr;
				else if (!*dns2)
					*dns2 = a.s_addr;
			}
		}
	}
	if (f)
		fclose(f);
	sim_net_ready = 1;
	return 0;
}

void nx2h_random(void *buf, size_t len)
{
	size_t done = 0;
	while (done < len) {
		ssize_t r = getrandom((char *)buf + done, len - done, 0);
		if (r > 0)
			done += (size_t)r;
	}
}

const char *nx2h_app_dir(void) { return S.app_dir; }

/* NX2SIM_SD_MB=<size>[, NX2SIM_SD_OTHER_MB=<other files on it>]: a card of
 * that size with the Linux disk on it. Else the file system of NX2SIM_SD. */
int nx2h_card_space(uint64_t *total, uint64_t *avail)
{
	uint64_t size = 0, used = 0;
	struct statvfs v;
	if (nx2sim_parameter("NX2SIM_SD_MB", 1ULL << 22, &size) || nx2sim_parameter("NX2SIM_SD_OTHER_MB", 1ULL << 22, &used))
		return NX2H_EINVAL;
	if (!size) {
		if (statvfs(S.app_dir, &v))
			return NX2H_EINVAL;
		*total = (uint64_t)v.f_blocks * v.f_frsize;
		*avail = (uint64_t)v.f_bavail * v.f_frsize;
		return 0;
	}
	used <<= 20;
	for (int i = 0; i < 1000; i++) {
		char p[600];
		struct stat sb;
		snprintf(p, sizeof(p), "%s/disk/root.%03d", S.app_dir, i);
		if (stat(p, &sb))
			break;
		used += (uint64_t)sb.st_size;
	}
	*total = size << 20;
	*avail = *total > used ? *total - used : 0;
	return 0;
}
const char *nx2h_diag_dir(void) { return S.diag_dir; }
const char *nx2h_exchange_dir(void) { return S.exch_dir; }

void nx2h_exit(int code)
{
	nx2diag_flush(1);
	_exit(code);
}
