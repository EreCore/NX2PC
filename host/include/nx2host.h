/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2host - the only interface between the NX2PC core (runtime, kernel
 * glue, bridges) and the platform. Two implementations:
 *   host/horizon/  libounce + ldr:ro JIT service (the console)
 *   host/sim/      Linux user space with Horizon's rules enforced and its
 *                  kernel resources modelled (the sandbox)
 *
 * The functions mirror what a game's process on the Switch 2 can do, not
 * what POSIX offers: there is no mmap, no fork, no signal, no fault handler.
 *   - Data memory: fresh zeroed RW pages at an address of the data window,
 *     protectable to R or none, never executable.
 *   - Images: a staging buffer the caller filled is mapped as one image at an
 *     address of the image window, each range R, RW or RX (never RWX). The
 *     staging pages are inaccessible while mapped (ldr:ro MapJitImage).
 *   - Threads with explicit stacks, wait/wake on an address (Horizon's
 *     address arbiter), monotonic and wall clocks.
 * Every failure returns a negative nx2h error; NX2H_ERESOURCE means the
 * kernel's resource pool (KSystemResource, 0xce01) is exhausted,
 * NX2H_ELIMIT a resource-limit count (threads, 0x10801), NX2H_ENOMEM
 * physical memory.
 * Data blocks mapped with *addr == 0 (data_anywhere) are unmapped only as a
 * whole, with their start address.
 */
#ifndef NX2HOST_H
#define NX2HOST_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
	NX2H_OK = 0,
	NX2H_ENOMEM = -1,     /* physical memory budget */
	NX2H_ERESOURCE = -2,  /* kernel system resource (0xce01) */
	NX2H_ELIMIT = -3,     /* resource limit count (0x10801) */
	NX2H_EINVAL = -4,     /* bad address, size, permission (e.g. RWX) */
	NX2H_ENOSPACE = -5,   /* no free address range in the window */
	NX2H_EMAPS = -6,      /* RO's table of JIT/image mappings is full */
	NX2H_EIO = -7,
	NX2H_ETIMEDOUT = -8,
	NX2H_EAGAIN = -9,
	NX2H_EFAULT_INJECTED = -10, /* sandbox fault injection */
};
const char *nx2h_strerror(int err);

#define NX2H_PAGE 0x1000UL

enum { NX2H_PROT_NONE = 0, NX2H_PROT_R = 1, NX2H_PROT_W = 2, NX2H_PROT_X = 4 };

/* Static description of the host, filled by nx2h_init(). */
struct nx2h_info {
	char platform[16];          /* "horizon" or "sim" */
	char host_title[40];        /* game title id (hex) or "sim:<profile>" */
	char profile[16];           /* "civ7", "mkw", "stress" (sim), "generic" (unknown title) */
	int cores;                  /* cores guest threads may use */
	uint64_t mem_total;         /* memory of the process in all */
	uint64_t mem_avail_at_start;/* what was free for NX2PC at start */
	uint64_t sysres_total;      /* KSystemResource bytes (0: unknown) */
	uint64_t data_lo, data_hi;  /* data window */
	uint64_t image_lo, image_hi;/* image window */
	uint64_t huge_lo[2], huge_hi[2]; /* more of it, for huge reservations only (0: none) */
	int max_image_maps;         /* RO limit */
	int thread_limit;           /* resource limit (0: unknown) */
	uint64_t hwcap, hwcap2;     /* Linux AT_HWCAP values the CPU supports for sure */
	int data_anywhere;          /* nx2h_data_map(*addr = 0): the host chooses where data goes,
	                               whole blocks only (no fixed data addresses, no brk) */
};

/* Live counters, cheap to read. */
struct nx2h_stats {
	uint64_t mem_used;          /* data + staging + images, bytes */
	uint64_t mem_free;          /* what is still available */
	uint64_t sysres_used;       /* modelled (sim) or measured (horizon) */
	uint64_t sysres_peak;
	int image_maps, image_maps_peak;
	int threads, threads_peak;
	uint64_t data_maps;         /* separate heap blocks on Horizon */
	uint64_t data_bytes;        /* committed data, independent of mapping splits */
	uint64_t failures_enomem, failures_eresource, failures_elimit;
	uint64_t mem_peak;          /* peak bytes charged to the memory budget */
};

int nx2h_init(void);
const struct nx2h_info *nx2h_info(void);
void nx2h_stats(struct nx2h_stats *st);
/* Writes info + stats as diagnostics lines (component "res"). */
void nx2h_report(const char *why);
/* at exit: release what the platform still holds; returns how many heap
 * blocks are not plain RW heap memory afterwards (0 = clean) */
int nx2h_fini(void);

/* ---- data memory ---- */
/* Maps len bytes (page multiple) of fresh zeroed RW memory. *addr: 0 lets the
 * host choose; otherwise the exact address inside the data window. */
int nx2h_data_map(uint64_t *addr, uint64_t len);
/* data_anywhere: a discarded block keeps its address until forget or
 * successful reclaim. A nonzero *addr for map_private is an exact reclaim,
 * which can only take an entirely free range. Never replaces live pages. */
struct nx2h_hold {
	uint64_t addr, len;
	int pid;
	struct nx2h_hold *next;
};
int nx2h_data_map_private(uint64_t *addr, uint64_t len, int pid);
int nx2h_data_discard(struct nx2h_hold *h, uint64_t addr, uint64_t len, int pid);
void nx2h_data_forget(struct nx2h_hold *h);
int nx2h_data_protect(uint64_t addr, uint64_t len, int prot);   /* NONE, R, R|W */
int nx2h_data_unmap(uint64_t addr, uint64_t len);

/* ---- images (code + data of one ELF object) ---- */
struct nx2h_range { uint64_t offset, size; int prot; };  /* page multiples */
/* Staging: plain RW memory the loader fills; it counts against memory. */
void *nx2h_stage_alloc(uint64_t len);
void nx2h_stage_free(void *p, uint64_t len);
/* Finds a free range of the image window (does not reserve it). */
int nx2h_image_find(uint64_t len, uint64_t *addr);
/* Maps the staging pages at dst as one image with the given ranges (pages
 * no range covers are R). Afterwards the staging pages are not accessible:
 * the image *is* those pages. NX2H_EAGAIN means the destination is still
 * free and the original stage is readable for a retry with new pages. */
int nx2h_image_map(uint64_t dst, void *stage, uint64_t len,
		   const struct nx2h_range *ranges, int count);
/* Unmaps; the staging pages are the caller's again (to free or reuse). */
int nx2h_image_unmap(uint64_t dst, void *stage, uint64_t len);
/* Writes into an image's R/RX range (ldr:ro WriteCode). */
int nx2h_image_write(uint64_t dst, const void *bytes, uint64_t len);
void nx2h_icache_sync(uint64_t addr, uint64_t len);

/* ---- threads ---- */
typedef uint64_t nx2h_thread_t;
/* stack == NULL: the host allocates stack_size bytes (counted as memory). */
int nx2h_thread_create(nx2h_thread_t *t, void (*fn)(void *), void *arg,
		       void *stack, uint64_t stack_size, int core_hint);
void nx2h_thread_exit(void) __attribute__((noreturn));
int nx2h_thread_join(nx2h_thread_t t);   /* waits, then releases its resources */
/* Starts a thread and checks that its own nx2h_thread_self() equals what
 * create returned: 1 ok, 0 broken, <0 no thread. */
int nx2h_thread_selftest(void);
/* Inside a thread made by nx2h_thread_create: the value create returned. */
nx2h_thread_t nx2h_thread_self(void);
/* Who gets the CPU when there are more threads than cores (horizon.c). The
 * calling thread runs a program that the user sees or hears at once (1), any
 * other (0), or watches over all of them (2). */
void nx2h_thread_class(int urgent);
/* A thread that computes without a pause (rt/proc/turns.c): behind all
 * others until nx2h_thread_class; turn 1 is before turn 0. */
void nx2h_thread_turn(nx2h_thread_t t, int turn);
/* Thread t has what the caller waits for: it runs first until it calls
 * nx2h_thread_settle. */
void nx2h_thread_boost(nx2h_thread_t t);
void nx2h_thread_settle(void);
uint64_t nx2h_thread_cpu_ns(nx2h_thread_t t);
/* every running thread of nx2h_thread_create with its CPU time so far */
struct nx2h_thread_cpu { nx2h_thread_t id; uint64_t fn, ns; };
int nx2h_threads_cpu(struct nx2h_thread_cpu *out, int max);
void nx2h_yield(void);
void nx2h_sleep_ns(uint64_t ns);
/* host network for the guest's NAT: sockets ready; the host's resolvers
 * (IPv4, network byte order, 0 if unknown). 0 or an NX2H_ error. Once. */
int nx2h_net_init(uint32_t *dns, uint32_t *dns2);
int nx2h_net_ready(void);

/* Address arbiter: waits while *addr == expected (timeout_ns < 0: forever).
 * Returns 0 when woken or the value differs, NX2H_ETIMEDOUT. */
int nx2h_wait_on_address(volatile uint32_t *addr, uint32_t expected, int64_t timeout_ns);
int nx2h_wake_address(volatile uint32_t *addr, int count);

/* Thread-local slots for host-side code (LKL maps host threads to its
 * tasks with them). Horizon: libnx's TLS slots; sim: pthread keys. */
typedef int nx2h_tls_key;
int nx2h_tls_alloc(nx2h_tls_key *key, void (*destructor)(void *));
void nx2h_tls_free(nx2h_tls_key key);
int nx2h_tls_set(nx2h_tls_key key, void *value);
void *nx2h_tls_get(nx2h_tls_key key);

/* ---- screen ---- */
/* Waits for the next refresh of the screen: 60 per second by the clock. One
 * thread at a time. */
void nx2h_vsync_wait(void);
void nx2h_vsync_close(void);

/* ---- time ---- */
uint64_t nx2h_monotonic_ns(void);
/* The host's wall clock (Horizon RTC offline sync + SNTP refinement). */
int64_t nx2h_wall_ns(void);
#ifdef NX2_SWITCH2
const char *nx2h_clock_source(void);
void nx2h_clock_save(uint64_t utc);
#endif
/* Best-effort IANA timezone name (e.g. "Europe/Berlin") from Horizon or host. */
int nx2h_timezone_name(char *buf, size_t size);
void nx2h_random(void *buf, size_t len);

/* ---- paths ---- */
/* Root of NX2PC's own files: "sdmc:/switch/NX2PC" or the sandbox's. */
const char *nx2h_app_dir(void);
const char *nx2h_diag_dir(void);
const char *nx2h_exchange_dir(void);   /* sdmc:/NX2PC */
/* The card these are on: its size and what is free on it, bytes. 0 or an
 * NX2H_ error. Asks the system, which may take a while on a large card. */
int nx2h_card_space(uint64_t *total, uint64_t *avail);

/* ---- fault isolation & controlled fatal shutdown ---- */
/* Owned by the guest thread, including across M:N worker changes. No
 * guest pointers are followed from the exception handler. */
struct nx2h_trace {
	uint64_t gpu_fn, gpu_lr;   /* recorded at the AArch64 hostcall boundary */
	uint64_t sys_pc, vm_pc, addr, len, arg;
	int64_t vm_result;
	int pid, tid, sys_nr, vm_nr;
	char exe[48], gpu[48];
};

struct nx2h_fault_ctx {
	int sig;                 /* Linux signal: SIGSEGV(11), SIGILL(4), SIGBUS(7), SIGTRAP(5) */
	uint32_t error_desc;     /* Horizon ThreadExceptionDesc or 0 on sim */
	uint32_t esr;            /* AArch64 ESR_EL1 or 0 on sim */
	uint64_t pc;
	uint64_t far;
	uint64_t sp;
	uint64_t lr;
	uint64_t x0, x16;
	uint64_t host_key;       /* faulting host thread key (armGetTls() / gettid()) */
	struct nx2h_trace trace;
};

typedef void (*nx2h_fault_tramp_fn)(uint64_t host_sp, uint64_t host_tp,
				    void (*fn)(void *), void *arg);

/* Registered by nx2rt: returns 1 if the faulting thread was executing guest
 * code and should recover by switching to (out_host_sp, out_host_tp) via
 * out_tramp and running out_fn(out_arg) (kills only that guest process).
 * Must be lock-free, TLS-free and async-signal/exception-safe. */
typedef int (*nx2h_guest_fault_fn)(struct nx2h_fault_ctx *ctx,
				   uint64_t *out_host_sp, uint64_t *out_host_tp,
				   void (**out_fn)(void *), void **out_arg,
				   nx2h_fault_tramp_fn *out_tramp);

void nx2h_set_guest_fault_handler(nx2h_guest_fault_fn fn);

/* Controlled fatal shutdown: signal the main loop. A dirty runtime cannot
 * safely be unloaded into another application in this process. */
void nx2h_request_fatal_shutdown(const char *reason);
int nx2h_fatal_requested(void);
/* After a fatal error: number of workers remaining at the deadline. */
int nx2h_running_threads(void);
int nx2h_quiesce_threads(int timeout_ms);
#ifdef NX2_SWITCH2
/* main.c: Linux and the GPU driver may run (1), have been shut down (0) */
void nx2h_runtime(int on);
/* Record any loader-heap non-RW blocks already present before NX2PC init,
 * and verify later (especially after __nx_gpu_exit / __nx_win_exit) that zero
 * new blocks remain locked or borrowed. */
void nx2h_heap_baseline(void);
int nx2h_audit_heap(const char *phase, int log_details);
/* main thread, after a fatal error: give back what the ended threads left
 * (0: everything), then: may the loader take over? */
int nx2h_emergency_release(void);
int nx2h_emergency_handoff(void);
#endif
/* Console only: the game is closed from the HOME menu (main.c). _asked
 * starts the clock of the forced end, _left says what of ms still fits
 * (ms itself without a request), _done ends the clock after an orderly
 * shutdown, _force releases images only if safe and ends the process. */
void nx2h_exit_asked(void);
int nx2h_exit_left(int ms);
void nx2h_exit_done(void);
void nx2h_exit_force(const char *why) __attribute__((noreturn));
const char *nx2h_fatal_reason(void);
void nx2h_arm_main_recovery(void *jmpbuf_ptr);
void nx2h_disarm_main_recovery(void);

/* ---- end ---- */
void nx2h_exit(int code) __attribute__((noreturn));

#ifdef __cplusplus
}
#endif
#endif
