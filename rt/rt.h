/* SPDX-License-Identifier: GPL-2.0-or-later
 * nx2rt - the guest runtime: runs unmodified aarch64 Linux programs natively
 * in the host's address space, their system calls served by NX2PC (memory,
 * threads, processes, signals) and by the LKL kernel (everything else).
 */
#ifndef NX2RT_H
#define NX2RT_H

#include <setjmp.h>
#include <stdint.h>
#include <stddef.h>
#include "nx2host.h"

/* ---- the guest register frame (layout used by rt/arch/aarch64/tramp.S) ---- */
#define NX2F_X 0
#define NX2F_SP 248
#define NX2F_PC 256
#define NX2F_NZCV 264
#define NX2F_FPCR 272
#define NX2F_FPSR 280
#define NX2F_TPIDR 288
#define NX2F_RESUME 296   /* veneer exit to resume at an svc site, or 0 */
#define NX2F_HOST_SP 304
#define NX2F_HOST_TP 312
#define NX2F_Q 320
#define NX2F_SIZE 832
#define NX2T_IN_GUEST 832

struct nx2_frame {
	uint64_t x[31];
	uint64_t sp, pc, nzcv, fpcr, fpsr, tpidr, resume, host_sp, host_tp;
	__uint128_t q[32];
};
_Static_assert(sizeof(struct nx2_frame) == NX2F_SIZE, "frame layout");
_Static_assert(__builtin_offsetof(struct nx2_frame, q) == NX2F_Q, "frame layout q");

struct nx2_proc;

struct nx2_thread {
	struct nx2_frame f;          /* first: the trampoline addresses it */
	volatile uint32_t in_guest;  /* 1 while executing guest instructions (offset NX2T_IN_GUEST) */
	volatile uint32_t in_fault_recovery;
	struct nx2h_trace trace;
	struct nx2h_fault_ctx fault_ctx;
	struct nx2_proc *proc;
	int tid;                     /* the kernel's (LKL) thread id */
	uint64_t bound_host;         /* nx2h_thread_self while registered, for stalls */
	uint64_t run_since;          /* when it last got the CPU after a wait (turns.c), ns */
	uint64_t call_since;         /* when its present system call began, ns */
	uint64_t host_key;           /* sim: host TID the trampoline looks up */
	uint64_t clear_child_tid;    /* set_tid_address / CLONE_CHILD_CLEARTID */
	jmp_buf exit_jb;             /* where the host thread leaves the guest */
	int exit_code;
	volatile uint32_t *waiting_on;   /* futex word while blocked, for signals */
	volatile unsigned long *kflags;  /* the kernel task's thread flags (TIF_SIGPENDING) */
	uint64_t ss_sp, ss_size; int ss_flags;   /* sigaltstack */
	int frame_replaced;          /* sigreturn/exec: do not store a result in x0 */
	int clone_parent;            /* kernel task to clone from when it starts (0: none) */
	long clone_flags;
	volatile long cur_nr;        /* syscall in progress (-1 none), diagnostics */
	volatile uint32_t qstate;    /* for a fork in its process: Q_USER/Q_SAFE/Q_UNSAFE/Q_GATED (dispatch.c) */
	uint64_t syscalls;
	struct nx2_thread *next_in_proc;
	char name[16];
	/* ---- M:N userland thread multiplexer state (rt/proc/mn_pool.c) ---- */
	void *lkl_task;              /* LKL struct task_struct * bound to this guest thread */
	void *mn_worker;             /* currently executing struct mn_worker *, or NULL */
	uint8_t mn_managed;          /* 1: runs on reusable Horizon worker pool */
	uint8_t pinned_host;         /* 1: must stay on current host thread (GPU/OunceVK TLS) */
	uint8_t mn_parked;           /* 0=running/ready, 1=futex, 2=sleep */
	uint8_t mn_resuming;         /* 1: finish parked syscall on resume */
	uint32_t mn_bitset;          /* FUTEX_WAIT_BITSET mask */
	uint64_t mn_wake_deadline_ns;/* monotonic deadline in ns, or 0 for infinite */
	uint64_t mn_rem_ptr;         /* guest struct timespec *rem for nanosleep (0 if none/abstime) */
	long mn_wake_result;         /* return value for parked syscall on resume */
	long mn_parked_nr;           /* parked syscall number for signal restart/delivery */
	long mn_parked_args[6];      /* parked syscall args */
	struct nx2_thread *mn_next;  /* ready queue or futex bucket intrusive link */
	struct nx2_thread *mn_sleep_next; /* timed sleep list intrusive link */
};
_Static_assert(__builtin_offsetof(struct nx2_thread, in_guest) == NX2T_IN_GUEST, "thread in_guest offset");
_Static_assert(__builtin_offsetof(struct nx2_thread, trace.gpu_fn) == 840 &&
	       __builtin_offsetof(struct nx2_thread, trace.gpu_lr) == 848, "tramp.S hostcall offsets");

/* ---- images ---- */
#define NX2_MAX_RANGES 16
struct nx2_image {
	uint64_t map_base, map_len;  /* the RO mapping (includes veneer islands) */
	uint64_t bias;               /* load bias (ELF vaddr + bias = address) */
	uint64_t lo, hi;             /* ELF PT_LOAD span, as addresses */
	void *stage;
	uint64_t entry, phdr;
	int phnum, type;
	char interp[128];
	uint64_t relro_lo, relro_hi; int relro_done;
	struct nx2h_range ranges[NX2_MAX_RANGES]; int nranges;
	int nsites;
	uint64_t file_dev, file_ino;
	char path[160];
	struct nx2_image *next;
	struct nx2_ro_image *shared;
	int refs;
	int owns_va;
	uint64_t pre;                /* bytes of pre-island before the ELF span */
};

/* reading a file for the loader: LKL file descriptor */
/* ld.so supplies a reservation for MAP_FIXED, including hidden island space. */
struct nx2_image_request {
	uint64_t fixed, end, va_lo, va_hi;
	struct nx2_image *existing; /* mm holds this guest's lock */
};
int nx2_image_load_fd(int lkl_fd, const char *path, const struct nx2_image_request *req,
		      struct nx2_image **out);
void nx2_image_cache_clear(void);
void nx2_image_free(struct nx2_image *img);
/* ld.so's later protection changes inside an image (RELRO). */
int nx2_image_protect(struct nx2_image *img, uint64_t addr, uint64_t len, int prot);

/* ---- memory areas of a process ---- */
enum { NX2_VMA_ANON = 1, NX2_VMA_FILE, NX2_VMA_IMAGE, NX2_VMA_STACK, NX2_VMA_BRK, NX2_VMA_SHARED };
struct nx2_vma {
	uint64_t start, end;
	int kind, prot, flags;
	struct nx2_image *img;       /* NX2_VMA_IMAGE */
	struct nx2_vma *next;
};

struct nx2_proc {
	int pid;
	int managed_session;        /* host-spawned session, inherited across fork and exec */
	struct nx2_vma *vmas;
	struct nx2_image *images;
	uint64_t brk_start, brk_cur, brk_end;   /* reserved [brk_start, brk_end) */
	uint64_t mmap_hint;
	struct nx2_thread *threads;
	_Atomic int nthreads;
	volatile int dying;
	int exit_status;
	char exe[160];
	void *lock;                  /* struct nx2_mutex */
	struct nx2_proc *parent;
	/* fork without exec yet: the child runs in its parent's memory */
	struct nx2_proc *borrow;     /* child: whose memory it uses */
	struct nx2_proc *forker;     /* child: the process that waits for it (exec/exit) */
	void *snapshot;              /* parent: its writable memory, saved */
	void *released;              /* parent waits on this (struct nx2_sem) */
	int borrowed_by;             /* owner: how many fork children run in its memory */
	void *views;                 /* owner: the saved views of its memory (rt/mm/mm.c) */
	uint64_t restorer[65];       /* sa_restorer per signal (LKL has none) */
	volatile int exec_pending;
	/* fork relatives taking turns in one memory (rt/proc/share.c) */
	struct nx2_share *share;     /* the domain it takes part in, or NULL */
	void *stash;                 /* its view of the memory while another's is in place */
	void *tsem;                  /* struct nx2_sem: its turn */
	int share_state;
	struct nx2_proc *share_next, *share_member_next;
	int ghost;                   /* holds the memory of an owner that exec'd */
	/* fork in a multi-threaded process: the other threads wait at the
	 * system call boundary while the child runs in this memory */
	volatile uint32_t quiesce;   /* 0: open, TID: fork owner, UINT32_MAX: park all */
	int turn_waiter;             /* a thread waits on tsem (share.c) */
	int share_off;               /* NX2_NO_SHARE: the old way (parent waits) */
	uint32_t audio_rate, audio_channels;   /* of its own sound; 0: 48 kHz, stereo */
	int jit_ok;                  /* W^X JIT slabs enabled (LLVMpipe / NX2_WX_JIT) */
	int jit_maps;                /* active W^X JIT mappings in IMAGE_WINDOW */
	int jit_area;                /* may have a JavaScript engine's code range */
	int urgent;                  /* seen or heard at once: before other programs (nx2h_thread_class) */
};

/* ---- trampoline / entry (rt/arch/aarch64/tramp_*.S) ---- */
extern void nx2_tramp(void);
void nx2_enter_asm(struct nx2_thread *t) __attribute__((noreturn));
/* Runs the guest thread on the calling host thread until it exits. */
int nx2_run_thread(struct nx2_thread *t);
struct nx2_thread *nx2_dispatch(struct nx2_thread *t);
/* sim: the host thread's key the trampoline looks up */
void nx2_thread_register(struct nx2_thread *t);
void nx2_thread_unregister(struct nx2_thread *t);
struct nx2_thread *nx2_thread_by_key(uint64_t key);
uint64_t nx2_host_key(void);
void nx2_fault_switch_and_recover(uint64_t host_sp, uint64_t host_tp,
				  void (*fn)(void *), void *arg) __attribute__((noreturn));
void nx2_guest_fault_recover(void *arg) __attribute__((noreturn));
void nx2_fault_isolation_init(void);

/* ---- process start ---- */
int nx2_exec_first(struct nx2_proc *p, struct nx2_thread *t, const char *path,
		   char *const argv[], char *const envp[]);

/* ---- memory (rt/mm) ---- */
long nx2_mm_nursery_reserve(struct nx2_proc *p);
int nx2_mm_gc_commit(struct nx2_proc *p, uint64_t addr, uint64_t len);
long nx2_mm_mmap(struct nx2_proc *p, uint64_t addr, uint64_t len, int prot, int flags, int fd, uint64_t off);
long nx2_mm_munmap(struct nx2_proc *p, uint64_t addr, uint64_t len);
long nx2_mm_msync(struct nx2_proc *p, uint64_t addr, uint64_t len);   /* shared file objects -> file */
long nx2_mm_shmat(struct nx2_proc *p, int id, uint64_t addr, int flags);
long nx2_mm_shmdt(struct nx2_proc *p, uint64_t addr);
long nx2_mm_shmctl(int id, int cmd, void *buf);
extern int nx2_mm_strays;     /* files whose contents are not with the kernel yet */
void nx2_mm_forget_strays(void);
void nx2_mm_settle(int fd);   /* there with those of this one, before the kernel reads it */
long nx2_mm_mprotect(struct nx2_proc *p, uint64_t addr, uint64_t len, int prot);
long nx2_mm_brk(struct nx2_proc *p, uint64_t addr);
long nx2_mm_madvise(struct nx2_proc *p, uint64_t addr, uint64_t len, int advice);
long nx2_mm_mremap(struct nx2_proc *p, uint64_t old, uint64_t oldlen, uint64_t newlen, int flags, uint64_t newaddr);
int nx2_mm_init_proc(struct nx2_proc *p);
/* What this program may do: a JavaScript engine's code range (mm.c). */
void nx2_mm_set_program(struct nx2_proc *p, const char *path, char *const *envp);
uint64_t nx2_mm_alloc_data(struct nx2_proc *p, uint64_t len, int kind);
int nx2_mm_add_image(struct nx2_proc *p, struct nx2_image *img);   /* -ENOMEM: caller frees img */

/* ---- processes and signals (rt/proc/process.c, rt/sig/signal.c) ---- */
long nx2_sys_clone(struct nx2_thread *t, long *a);
long nx2_spawn(const char *path, char *const argv[], char *const envp[]);
/* Mark this process and all its descendants as one host-managed session. */
long nx2_spawn_session(const char *path, char *const argv[], char *const envp[]);
/* waits for a child nx2_spawn made (status as wait4); options: WNOHANG (1).
 * Use this, not wait4: nx2_reap_orphans may have collected the status. */
long nx2_wait_child(long pid, int *status, int options);
/* the host task reaps orphans the kernel gave it; statuses of nx2_spawn
 * children are kept for nx2_wait_child. Call from the thread that started
 * the kernel (the reaper task). */
void nx2_reap_orphans(void);
/* Signal all tracked guest processes in the session, including its leader.
 * Returns the number of live processes found. Signal 0 probes only. */
int nx2_signal_session(int sid, int sig);
/* Includes exited guest threads whose host thread still releases resources. */
int nx2_session_pending(int session);
void nx2_dump_threads(const char *why);
/* who used the cores during the next ms milliseconds, as text */
int nx2_cpu_top(int ms, char *out, size_t size);
/* Fair turns for threads that only compute (proc/turns.c). */
void nx2_turns_start(void);
void nx2_turns_stop(void);
void nx2_turns_after_call(struct nx2_thread *t, uint64_t since);
int nx2_turns_computes(const struct nx2_thread *t, uint64_t now);
int nx2_threads_computing(nx2h_thread_t *out, int max);   /* their host threads */
void nx2_dump_host_counts(const char *why);
/* memory per process (diagnostics, component mem 3060/3061) */
void nx2_dump_memory(const char *why, int min_mib);
void nx2_mm_report_shared(void);
void nx2_mm_usage(struct nx2_proc *p, uint64_t *images, uint64_t *data, int *nimages);
int nx2_mm_usage_try(struct nx2_proc *p, uint64_t *images, uint64_t *data, int *nimages);
int nx2_mm_describe_pc(struct nx2_proc *p, uint64_t pc, char *out, size_t n, uint64_t *off);
/* /proc/<pid>/maps of p as Linux writes it (malloc'd into *out): length or -errno */
long nx2_mm_maps_text(struct nx2_proc *p, char **out);
int nx2_reap_threads(void);
int nx2_guest_exec(const char *cmd, char *out, size_t size);
uint64_t nx2_live_syscalls(void);
int nx2_live_counts(int *processes);
void nx2_prof_collect_now(void);
long nx2_lkl_pread_chunked(int fd, void *buf, uint64_t len, uint64_t off);
long nx2_sys_execve(struct nx2_thread *t, const char *path, char *const *argv, char *const *envp);
void nx2_thread_exit(struct nx2_thread *t, int code) __attribute__((noreturn));
void nx2_proc_exit(struct nx2_thread *t, int wait_status) __attribute__((noreturn));
void nx2_thread_live_add(struct nx2_thread *t);
void nx2_thread_finish(struct nx2_thread *t);
void nx2_mn_resume_finish(struct nx2_thread *t);
void nx2_mn_enter_gate(struct nx2_thread *t);

/* ---- M:N userland thread multiplexer (rt/proc/mn_pool.c) ---- */
struct nx2_mn_stats {
	uint32_t active_guest;
	uint32_t peak_guest;
	uint32_t parked_now;
	uint32_t parked_peak;
	uint32_t pool_workers;
	uint32_t pool_workers_peak;
	uint64_t parks_total;
	uint64_t wakes_total;
};
int nx2_mn_enabled(void);
int nx2_mn_spawn_thread(struct nx2_thread *t);
long nx2_mn_park_futex(struct nx2_thread *t, uint32_t *uaddr, uint32_t val, int64_t timeout_ns,
		       uint32_t bitset, const long *args);
long nx2_mn_wake_futex(uint32_t *uaddr, int max_wake, uint32_t bitset);
long nx2_mn_park_sleep(struct nx2_thread *t, long nr, int64_t rel_ns, uint64_t rem_ptr, const long *args);
void nx2_mn_wake_proc(struct nx2_proc *p);
void nx2_mn_wake_pid(int pid);
void nx2_mn_wake_tid(int tid);
int nx2_mn_session_pending(int session);
void nx2_mn_reap_workers(void);
void nx2_mn_drain_idle(void);
void nx2_mn_stats(struct nx2_mn_stats *out);
int nx2_mn_shutdown(void);
int nx2_guest_drain(int limit_ms);
struct nx2_proc *nx2_mm_owner(struct nx2_proc *p);   /* p, or the parent it borrows from */
long nx2_sys_rt_sigaction(struct nx2_thread *t, long *a);
long nx2_sys_sigaltstack(struct nx2_thread *t, long *a);
long nx2_sys_rt_sigreturn(struct nx2_thread *t);
/* After a system call: deliver pending signals, restart or EINTR. */
long nx2_signal_after(struct nx2_thread *t, long nr, long *args, long ret);
void nx2_signal_ending(struct nx2_thread *t);   /* before the memory of its process goes */
/* Allocate or return the shared signal return stub. 0 on failure. */
uint64_t nx2_sigtramp(void);
void nx2_sigtramp_close(void);
/* the call again after a signal that needs no handler (parks like the first) */
long nx2_sys_redo(struct nx2_thread *t, long nr, long *args);
/* thread states for nx2_quiesce (a fork in a multi-threaded process) */
enum { Q_USER = 0, Q_SAFE = 1, Q_UNSAFE = 2, Q_GATED = 3 };
/* every other thread of p at a system call boundary where it touches no
 * guest memory (0), or not within the time (-1, nothing changed) */
int nx2_quiesce(struct nx2_proc *p, struct nx2_thread *self, uint64_t timeout_ns);
void nx2_unquiesce(struct nx2_proc *p);
void nx2_signal_trap(struct nx2_thread *t, int sig, uint64_t pc, uint32_t insn);
int nx2_thread_bind_kernel(struct nx2_thread *t);
void nx2_mm_free_all(struct nx2_proc *p);
void *nx2_mm_snapshot(struct nx2_proc *p);
void nx2_mm_restore(void *snapshot);
/* a view saved by nx2_mm_snapshot back in place, keeping every area (share.c) */
void nx2_mm_swap_restore(struct nx2_proc *owner, void *snapshot);
void nx2_mm_swap_free(void *snapshot);
void nx2_mm_views_move(struct nx2_proc *from, struct nx2_proc *to);   /* with its vmas */
/* host side (a compositor): the memory guest MAP_SHARED mappings of the file
 * lkl_fd (calling task's table) use, at least len bytes; same address as
 * theirs. Release with nx2_shared_put. */
void *nx2_shared_get(int lkl_fd, uint64_t len);
void nx2_shared_put(void *addr);

/* ---- fork relatives taking turns in memory (rt/proc/share.c) ---- */
struct nx2_share;
int nx2_share_eligible(struct nx2_proc *parent, int vm, int stopped);
/* a thread of a swapped-out multi-threaded member came back from a call */
void nx2_share_want(struct nx2_proc *p);
int nx2_try_quiesce(struct nx2_proc *p);   /* one look, no waiting, no log */
int nx2_share_active(struct nx2_proc *p);
int nx2_share_fork(struct nx2_proc *parent, struct nx2_proc *child, void *parent_view);
void nx2_share_wait_turn(struct nx2_proc *p);
void nx2_share_park(struct nx2_proc *p);
void nx2_share_unpark(struct nx2_proc *p);
void nx2_share_leave(struct nx2_proc *p);
int nx2_share_owner_exit(struct nx2_proc *p);   /* 1: memory stays for children */
int nx2_share_owner_exec(struct nx2_proc *p);   /* 1: memory moved to a ghost */
int nx2_image_check_fd(int fd, const char *path);

/* LKL extensions (kernel/patches/0002) */
#define NX2K_SYS_EXEC 247
#define NX2K_SYS_SIGNAL_DEQUEUE 248
#define NX2K_SYS_FLAGS_ADDR 249
#define NX2K_SYS_EXEC_THREADS 253
int lkl_task_clone_from(int parent_pid, unsigned long flags);
int lkl_task_exit(int code, int group);

/* ---- futex (rt/futex) ---- */
long nx2_futex(struct nx2_thread *t, uint32_t *uaddr, int op, uint32_t val, uint64_t utime,
	       uint32_t *uaddr2, uint32_t val3);

/* Linux errno values the runtime returns itself */
#define NX2_EPERM 1
#define NX2_ENOENT 2
#define NX2_EINTR 4
#define NX2_EIO 5
#define NX2_ENOEXEC 8
#define NX2_EAGAIN 11
#define NX2_ENOMEM 12
#define NX2_EACCES 13
#define NX2_EFAULT 14
#define NX2_EEXIST 17
#define NX2_ENODEV 19
#define NX2_EINVAL 22
#define NX2_ENOSYS 38
#define NX2_ETIMEDOUT 110

#endif
