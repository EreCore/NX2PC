/* SPDX-License-Identifier: GPL-2.0-or-later
 * Threads and program start.
 * - nx2_run_thread: a host thread enters its guest thread and returns when
 *   the guest thread exits (exit, exit_group).
 * - clone(CLONE_VM|CLONE_THREAD): a new host thread continues at the same
 *   svc site with x0 = 0 on the new stack.
 * - nx2_exec_first: what the kernel does for execve: map the program and its
 *   interpreter, build the stack (argv, envp, auxv), set the entry state.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>

#include "nx2flight.h"
#include "../rt.h"
#include "../sync/sync.h"
#include "nx2diag.h"

/* ---- host thread -> guest thread table (sim trampoline lookup) ---- */
extern struct { uint64_t key; struct nx2_thread *t; } nx2_key_table[4096];
static struct nx2_mutex key_lock;


#ifdef NX2_SIM
#include <unistd.h>
#include <sys/syscall.h>
uint64_t nx2_host_key(void) { return (uint64_t)syscall(SYS_gettid); }
#endif   /* Horizon: host/horizon/horizon.c */

static void trace_start(struct nx2_thread *t, const struct nx2_proc *p, const char *path)
{
	const char *base = strrchr(path, '/');
	t->trace = (struct nx2h_trace){ .pid = p->pid, .tid = t->tid, .sys_nr = -1, .vm_nr = -1 };
	snprintf(t->trace.exe, sizeof(t->trace.exe), "%.47s", base ? base + 1 : path);
#ifdef NX2_DEV_BUILD
	if (__atomic_load_n(&nx2flight_on, __ATOMIC_RELAXED)) {
		char msg[128], clean[128];
		snprintf(msg, sizeof(msg), "task pid=%d tid=%d exe=%s", p->pid, t->tid, t->trace.exe);
		nx2flight_note(nx2diag_sanitize(msg, clean, sizeof(clean)));
	}
#endif
}

void nx2_thread_register(struct nx2_thread *t)
{
	if (!t->trace.tid)
		trace_start(t, t->proc, t->proc->exe);
	nx2h_thread_class(t->proc->urgent);
	__atomic_store_n(&t->run_since, nx2h_monotonic_ns(), __ATOMIC_RELAXED);
	nx2flight(NX2F_RUN, t->tid, (uint64_t)t->proc->pid);
	nx2_fault_isolation_init();
	t->in_guest = 0;
	t->in_fault_recovery = 0;
	t->host_key = nx2_host_key();
	__atomic_store_n(&t->bound_host, nx2h_thread_self(), __ATOMIC_RELAXED);
	nx2_mutex_lock(&key_lock);
	for (uint64_t i = t->host_key & 4095;; i = (i + 1) & 4095) {
		if (!nx2_key_table[i].key || nx2_key_table[i].key == t->host_key ||
		    nx2_key_table[i].key == ~0ULL) {
			nx2_key_table[i].t = t;
			__atomic_store_n(&nx2_key_table[i].key, t->host_key, __ATOMIC_RELEASE);
			break;
		}
	}
	nx2_mutex_unlock(&key_lock);
}

void nx2_thread_unregister(struct nx2_thread *t)
{
	__atomic_store_n(&t->bound_host, 0, __ATOMIC_RELAXED);
	t->in_guest = 0;
	nx2_mutex_lock(&key_lock);
	for (uint64_t i = t->host_key & 4095;; i = (i + 1) & 4095) {
		if (!nx2_key_table[i].key)
			break;
		if (nx2_key_table[i].key == t->host_key && nx2_key_table[i].t == t) {
			nx2_key_table[i].key = ~0ULL;   /* tombstone keeps probe chains */
			nx2_key_table[i].t = NULL;
			break;
		}
	}
	nx2_mutex_unlock(&key_lock);
}

/* Lock-free lookup safe from hardware exception / signal handlers (no TLS, no locks). */
struct nx2_thread *nx2_thread_by_key(uint64_t key)
{
	if (!key || key == ~0ULL)
		return NULL;
	uint64_t idx = key & 4095;
	for (uint64_t step = 0; step < 4096; step++) {
		uint64_t k = __atomic_load_n(&nx2_key_table[idx].key, __ATOMIC_ACQUIRE);
		if (!k)
			return NULL;
		if (k == key)
			return __atomic_load_n(&nx2_key_table[idx].t, __ATOMIC_ACQUIRE);
		idx = (idx + 1) & 4095;
	}
	return NULL;
}

/* The compositor and sound: late by a frame or a
 * buffer, and everybody notices. */
static int urgent_program(const char *path)
{
	static const char *const names[] = { "kwin_wayland", "pipewire", "nx2-audio" };
	const char *base = strrchr(path, '/');
	base = base ? base + 1 : path;
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if (!strcmp(base, names[i]))
			return 1;
	return 0;
}

int nx2_run_thread(struct nx2_thread *t)
{
	nx2_thread_register(t);
	if (setjmp(t->exit_jb) == 0)
		nx2_enter_asm(t);
	nx2_thread_unregister(t);
	return t->exit_code;
}

/* ---- program start ---- */
#define AT_NULL 0
#define AT_PHDR 3
#define AT_PHENT 4
#define AT_PHNUM 5
#define AT_PAGESZ 6
#define AT_BASE 7
#define AT_FLAGS 8
#define AT_ENTRY 9
#define AT_UID 11
#define AT_EUID 12
#define AT_GID 13
#define AT_EGID 14
#define AT_PLATFORM 15
#define AT_HWCAP 16
#define AT_CLKTCK 17
#define AT_SECURE 23
#define AT_RANDOM 25
#define AT_HWCAP2 26
#define AT_EXECFN 31
#define AT_MINSIGSTKSZ 51

#define STACK_SIZE (8ULL << 20)

static int open_exec(const char *path)
{
	return (int)lkl_sys_open(path, LKL_O_RDONLY | LKL_O_CLOEXEC, 0);
}

/* The name of the program's file itself, for /proc/self/exe. Programs look
 * beside it for what belongs to them: /usr/bin/java is only a link, and Java
 * did not find its libraries. */
static void own_name(char *out, size_t cap, const char *path)
{
	char link[32];
	long n = -1;
	int fd = (int)lkl_sys_open(path, LKL_O_PATH | LKL_O_CLOEXEC, 0);
	if (fd >= 0) {
		snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
		n = lkl_sys_readlinkat(LKL_AT_FDCWD, link, out, cap - 1);
		lkl_sys_close(fd);
	}
	if (n > 0 && n < (long)cap - 1 && out[0] == '/')
		out[n] = 0;
	else
		snprintf(out, cap, "%s", path);
}

int nx2_exec_first(struct nx2_proc *p, struct nx2_thread *t, const char *path, char *const argv[],
		   char *const envp[])
{
	trace_start(t, p, path);
	NX2_OP(PROC, 8010, "exec %s pid=%d tid=%d", path, p->pid, t->tid);
	int fd = open_exec(path);
	if (fd < 0) {
		NX2_LOGE(PROC, 8011, "exec %s: open failed %d", path, fd);
		return fd;
	}
	struct nx2_image *exe = NULL, *interp = NULL;
	int rc = nx2_image_load_fd(fd, path, 0, &exe);
	lkl_sys_close(fd);
	if (rc)
		return rc;
	if (exe->interp[0]) {
		int ifd = open_exec(exe->interp);
		if (ifd < 0) {
			NX2_LOGE(PROC, 8012, "interpreter %s: open failed %d", exe->interp, ifd);
			nx2_image_free(exe);
			return ifd;
		}
		rc = nx2_image_load_fd(ifd, exe->interp, 0, &interp);
		lkl_sys_close(ifd);
		if (rc) {
			nx2_image_free(exe);
			return rc;
		}
	}
	if (nx2_mm_add_image(p, exe)) {
		nx2_image_free(exe);
		if (interp)
			nx2_image_free(interp);
		return -NX2_ENOMEM;
	}
	if (interp && nx2_mm_add_image(p, interp)) {
		/* exe is owned by its vma now and goes with the process' memory */
		nx2_image_free(interp);
		exe->next = NULL;
		p->images = exe;
		return -NX2_ENOMEM;
	}
	exe->next = interp;
	p->images = exe;
	own_name(p->exe, sizeof(p->exe), path);
	p->urgent = urgent_program(path);
	nx2h_thread_class(p->urgent);

	uint64_t stack = nx2_mm_alloc_data(p, STACK_SIZE, NX2_VMA_STACK);
	if (!stack)
		return -NX2_ENOMEM;
	uint64_t top = stack + STACK_SIZE;

	/* strings at the top */
	int argc = 0, envc = 0;
	while (argv[argc]) argc++;
	while (envp[envc]) envc++;
	uint64_t sp = top;
	uint64_t *argp = calloc((size_t)argc + 1, 8), *envpp = calloc((size_t)envc + 1, 8);
	for (int i = envc - 1; i >= 0; i--) {
		sp -= strlen(envp[i]) + 1;
		strcpy((char *)sp, envp[i]);
		envpp[i] = sp;
	}
	for (int i = argc - 1; i >= 0; i--) {
		sp -= strlen(argv[i]) + 1;
		strcpy((char *)sp, argv[i]);
		argp[i] = sp;
	}
	sp -= strlen(path) + 1;
	strcpy((char *)sp, path);
	uint64_t execfn = sp;
	sp -= 8;
	strcpy((char *)sp, "aarch64");
	uint64_t platform = sp;
	sp &= ~15ULL;
	sp -= 16;
	nx2h_random((void *)sp, 16);
	uint64_t rnd = sp;

	const struct nx2h_info *hi = nx2h_info();
	uint64_t auxv[][2] = {
		{ AT_PHDR, exe->phdr }, { AT_PHENT, 56 }, { AT_PHNUM, (uint64_t)exe->phnum },
		{ AT_PAGESZ, 4096 }, { AT_BASE, interp ? interp->bias : 0 }, { AT_FLAGS, 0 },
		{ AT_ENTRY, exe->entry }, { AT_UID, 0 }, { AT_EUID, 0 }, { AT_GID, 0 }, { AT_EGID, 0 },
		{ AT_PLATFORM, platform }, { AT_HWCAP, hi->hwcap }, { AT_HWCAP2, hi->hwcap2 },
		{ AT_CLKTCK, 100 }, { AT_SECURE, 0 }, { AT_RANDOM, rnd }, { AT_EXECFN, execfn },
		{ AT_MINSIGSTKSZ, 5120 }, { AT_NULL, 0 },
	};
	size_t nauxv = sizeof(auxv) / sizeof(auxv[0]);
	size_t words = 1 + (size_t)argc + 1 + (size_t)envc + 1 + nauxv * 2;
	sp -= words * 8;
	sp &= ~15ULL;
	uint64_t *w = (uint64_t *)sp;
	*w++ = (uint64_t)argc;
	for (int i = 0; i < argc; i++) *w++ = argp[i];
	*w++ = 0;
	for (int i = 0; i < envc; i++) *w++ = envpp[i];
	*w++ = 0;
	memcpy(w, auxv, nauxv * 16);
	free(argp);
	free(envpp);

	uint64_t host_sp = t->f.host_sp, host_tp = t->f.host_tp;   /* execve runs on them */
	memset(&t->f, 0, sizeof(t->f));
	t->f.host_sp = host_sp;
	t->f.host_tp = host_tp;
	t->f.sp = sp;
	t->f.pc = interp ? interp->entry : exe->entry;
	t->f.resume = 0;
	t->proc = p;
	t->cur_nr = -1;
	if (!p->threads) {
		p->threads = t;
		p->nthreads = 1;
	}
	/* Only known child roles. Never log URLs, profiles or other arguments. */
	const char *role = "";
	if (argc > 1 && (!strcmp(path, "/usr/lib/firefox/firefox") || !strcmp(path, "/usr/lib/librewolf/librewolf"))) {
		static const char *const roles[] = {"tab", "rdd", "utility", "socket", "gpu", "forkserver", NULL};
		for (int i = 0; roles[i]; i++)
			if (!strcmp(argv[argc - 1], roles[i]))
				role = roles[i];
	}
	NX2_LOGI(PROC, 8013, "exec %s: entry %#llx (%s), stack %#llx, %d args pid=%d%s%s", path,
		 (unsigned long long)t->f.pc, interp ? exe->interp : "static", (unsigned long long)sp, argc,
		 p->pid, *role ? " role=" : "", role);
	return 0;
}
