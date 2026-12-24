/* SPDX-License-Identifier: GPL-2.0-or-later
 * Signals. The kernel (LKL) keeps everything about signals - actions, masks,
 * pending queues, job-control and SIGCHLD generation - except running a
 * handler, which needs the guest's registers. After every system call the
 * runtime looks at the task's TIF_SIGPENDING flag; if set, it takes the
 * signal off the queue (kernel/patches/0002: nx2_signal_dequeue) and either
 * performs the default action or builds an arm64 rt_sigframe exactly as
 * Linux does and enters the handler. rt_sigreturn restores from that frame.
 *
 * Limit: a signal reaches a thread at its next system call (or while it
 * waits in one). A thread that computes without system calls is not
 * interrupted (Horizon offers no way to stop another thread of the process
 * for certain; see docs/ARCHITEKTUR.md R8).
 */
#include <stdio.h>
#include <string.h>
#include <lkl.h>

#include "../rt.h"
#include "../elf/rewrite.h"
#include "nx2diag.h"
#include "../mm/va.h"
#include "../sync/sync.h"

#define SA_SIGINFO 4
#define SA_ONSTACK 0x08000000
#define SA_RESTART 0x10000000
#define SA_NODEFER 0x40000000
#define SA_RESTORER 0x04000000
#define SS_ONSTACK 1
#define SS_DISABLE 2
#define ERESTARTSYS 512
#define ERESTARTNOINTR 513
#define ERESTARTNOHAND 514
#define ERESTART_RESTARTBLOCK 516
#define SYS_restart_syscall 128
#define SYS_rt_sigprocmask 135
#define FPSIMD_MAGIC 0x46508001

/* the kernel's struct sigaction (no sa_restorer in LKL) */
struct ksigaction { uint64_t handler, flags, mask; };
/* arm64's, as the guest passes it */
struct gsigaction { uint64_t handler, flags, restorer, mask; };

long nx2_sys_rt_sigaction(struct nx2_thread *t, long *a)
{
	int sig = (int)a[0];
	if (sig < 1 || sig > 64 || a[3] != 8)
		return -NX2_EINVAL;
	struct ksigaction kn, ko;
	struct gsigaction *gn = (struct gsigaction *)a[1], *go = (struct gsigaction *)a[2];
	if (gn) {
		kn.handler = gn->handler;
		kn.flags = gn->flags;
		kn.mask = gn->mask;
	}
	long b[6] = { sig, gn ? (long)&kn : 0, go ? (long)&ko : 0, 8, 0, 0 };
	long r = lkl_syscall(134, b);
	if (r)
		return r;
	if (go) {
		go->handler = ko.handler;
		go->flags = ko.flags;
		go->restorer = t->proc->restorer[sig];
		go->mask = ko.mask;
	}
	if (gn)
		t->proc->restorer[sig] = (gn->flags & SA_RESTORER) ? gn->restorer : 0;
	return 0;
}

long nx2_sys_sigaltstack(struct nx2_thread *t, long *a)
{
	struct { uint64_t sp; int32_t flags; int32_t pad; uint64_t size; } *ss = (void *)a[0], *old = (void *)a[1];
	uint64_t sp = t->f.sp;
	int on = !(t->ss_flags & SS_DISABLE) && sp > t->ss_sp && sp <= t->ss_sp + t->ss_size;
	if (old) {
		old->sp = t->ss_sp;
		old->size = t->ss_size;
		old->flags = (t->ss_size ? 0 : SS_DISABLE) | (on ? SS_ONSTACK : 0);
		if (t->ss_flags & SS_DISABLE)
			old->flags = SS_DISABLE;
	}
	if (ss) {
		if (on)
			return -NX2_EPERM;
		if (ss->flags & SS_DISABLE) {
			t->ss_flags = SS_DISABLE;
			t->ss_sp = t->ss_size = 0;
		} else {
			if (ss->size < 2048)
				return -NX2_ENOMEM;
			t->ss_sp = ss->sp;
			t->ss_size = ss->size;
			t->ss_flags = 0;
		}
	}
	return 0;
}

/* ---- the arm64 signal frame ---- */
struct sigctx {
	uint64_t fault_address, regs[31], sp, pc, pstate;
	uint8_t reserved[4096] __attribute__((aligned(16)));
};
struct ucontext_a64 {
	uint64_t uc_flags, uc_link;
	struct { uint64_t sp; int32_t flags; int32_t pad; uint64_t size; } uc_stack;
	uint64_t uc_sigmask;
	uint8_t unused[1024 / 8 - 8];
	struct sigctx mc __attribute__((aligned(16)));
};
struct rt_sigframe { uint8_t info[128]; struct ucontext_a64 uc; };
struct fpsimd_ctx { uint32_t magic, size, fpsr, fpcr; __uint128_t v[32]; };
_Static_assert(__builtin_offsetof(struct ucontext_a64, mc) == 176, "ucontext layout");
_Static_assert(sizeof(struct fpsimd_ctx) == 528, "fpsimd_context");

static long sigprocmask(int how, const uint64_t *set, uint64_t *old)
{
	long a[6] = { how, (long)set, (long)old, 8, 0, 0 };
	return lkl_syscall(SYS_rt_sigprocmask, a);
}

static int default_terminates(int sig, int *core, int *stop)
{
	*core = 0;
	*stop = 0;
	switch (sig) {
	case 17: case 23: case 28: case 18:   /* SIGCHLD, SIGURG, SIGWINCH, SIGCONT */
		return 0;
	case 19: case 20: case 21: case 22:   /* SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU */
		*stop = 1;
		return 0;
	case 3: case 4: case 5: case 6: case 7: case 8: case 11: case 24: case 25: case 31:
		*core = 1;
		return 1;
	default:
		return 1;
	}
}

/* The signal return trampoline. On arm64 glibc does not set sa_restorer: the
 * kernel returns from handlers through __kernel_rt_sigreturn in the vDSO.
 * NX2PC maps one such stub for every process (pure code, nothing to
 * keep per process): mov x8, #139 ; svc #0 -> rt_sigreturn. */
static uint64_t sigtramp;
static void *sigtramp_stage;
static struct nx2_mutex sigtramp_lock;

static uint64_t map_sigtramp(void)
{
	const uint64_t len = 4096;
	uint8_t *st = nx2h_stage_alloc(len);
	if (!st)
		return 0;
	memset(st, 0, len);
	uint32_t *w = (uint32_t *)st;
	w[0] = 0xd2801168u;   /* mov x8, #139 */
	w[1] = 0;             /* b veneer (below) */
	/* veneer for the svc at offset 4, at offset 64 */
	uint32_t *v = (uint32_t *)(st + 64);
	int ok;
	v[0] = NX2_INSN_STP_X16_X30_PRE;
	v[1] = nx2_enc_ldr_lit(16, 64 + 4, 64 + 24, &ok);
	v[2] = NX2_INSN_BLR_X16;
	v[3] = NX2_INSN_LDP_X16_X30_POST;
	v[4] = nx2_enc_b(64 + 16, 8, &ok);
	v[5] = NX2_INSN_NOP;
	*(uint64_t *)(st + 64 + 24) = (uint64_t)nx2_tramp;
	w[1] = nx2_enc_b(4, 64, &ok);
	uint64_t dst = nx2_va_alloc(NX2_VA_IMAGE, len, 65536, 0);
	struct nx2h_range r = { 0, len, NX2H_PROT_R | NX2H_PROT_X };
	if (!dst || nx2h_image_map(dst, st, len, &r, 1)) {
		if (dst)
			nx2_va_free(NX2_VA_IMAGE, dst, len);
		nx2h_stage_free(st, len);
		NX2_LOGE(SIG, 7020, "signal return stub not mapped");
		return 0;
	}
	sigtramp_stage = st;
	return dst;
}

/* The process-wide signal return stub must outlive the last guest. */
void nx2_sigtramp_close(void)
{
	if (!sigtramp)
		return;
	if (nx2h_image_unmap(sigtramp, sigtramp_stage, 4096)) {
		NX2_LOGE(SIG, 7021, "cannot unmap signal trampoline");
		return;
	}
	nx2h_stage_free(sigtramp_stage, 4096);
	nx2_va_free(NX2_VA_IMAGE, sigtramp, 4096);
	sigtramp = 0;
	sigtramp_stage = NULL;
}

uint64_t nx2_sigtramp(void)
{
	nx2_mutex_lock(&sigtramp_lock);
	if (!sigtramp)
		sigtramp = map_sigtramp();
	uint64_t addr = sigtramp;
	nx2_mutex_unlock(&sigtramp_lock);
	return addr;
}

static void enter_handler(struct nx2_thread *t, int sig, const uint8_t *info, const struct ksigaction *ka,
			  uint64_t old_mask)
{
	uint64_t restorer = t->proc->restorer[sig];
	if (!restorer)
		restorer = nx2_sigtramp();
	if (!restorer)
		nx2_proc_exit(t, sig);
	struct nx2_frame *f = &t->f;
	uint64_t sp = f->sp;
	int on_alt = !(t->ss_flags & SS_DISABLE) && t->ss_size && sp > t->ss_sp && sp <= t->ss_sp + t->ss_size;
	if ((ka->flags & SA_ONSTACK) && t->ss_size && !(t->ss_flags & SS_DISABLE) && !on_alt)
		sp = t->ss_sp + t->ss_size;
	sp -= 16;   /* frame record {fp, lr} */
	uint64_t rec = sp & ~15ULL;
	sp = (rec - sizeof(struct rt_sigframe)) & ~15ULL;
	struct rt_sigframe *fr = (struct rt_sigframe *)sp;
	memset(fr, 0, sizeof(*fr));
	memcpy(fr->info, info, 128);
	fr->uc.uc_stack.sp = t->ss_sp;
	fr->uc.uc_stack.size = t->ss_size;
	fr->uc.uc_stack.flags = t->ss_size ? (on_alt ? SS_ONSTACK : 0) : SS_DISABLE;
	fr->uc.uc_sigmask = old_mask;
	struct sigctx *mc = &fr->uc.mc;
	memcpy(mc->regs, f->x, sizeof(mc->regs));
	mc->sp = f->sp;
	mc->pc = f->pc;
	mc->pstate = f->nzcv;
	struct fpsimd_ctx *fp = (struct fpsimd_ctx *)mc->reserved;
	fp->magic = FPSIMD_MAGIC;
	fp->size = sizeof(*fp);
	fp->fpsr = (uint32_t)f->fpsr;
	fp->fpcr = (uint32_t)f->fpcr;
	memcpy(fp->v, f->q, sizeof(fp->v));
	/* terminator: zero header after it (already zero) */
	((uint64_t *)rec)[0] = f->x[29];
	((uint64_t *)rec)[1] = f->x[30];

	f->x[0] = (uint64_t)sig;
	f->x[1] = (uint64_t)fr->info;
	f->x[2] = (uint64_t)&fr->uc;
	f->x[29] = rec;
	f->x[30] = restorer;
	f->sp = sp;
	f->pc = ka->handler;
	f->resume = 0;
	NX2_LOGD(SIG, 7031, "pid %d signal %d -> handler %#llx, frame %#llx, interrupted pc %#llx (resume %#llx, sigtramp %#llx)",
		 t->proc->pid, sig, (unsigned long long)ka->handler, (unsigned long long)sp,
		 (unsigned long long)fr->uc.mc.pc, (unsigned long long)t->f.resume, (unsigned long long)restorer);
	t->frame_replaced = 1;
}

/* The calling thread is the last one of a process that ends: takes the
 * SIGKILL off its queue, as get_signal() does before do_exit(). The kernel
 * gives it to every thread that is still there when the process ends, and
 * while it is pending each write to a file breaks off with -EINTR: what the
 * program had changed in its shared file mappings did not reach the file. */
void nx2_signal_ending(struct nx2_thread *t)
{
	if (!t->kflags || !(*t->kflags & (1UL << 2)))
		return;
	uint8_t info[128];
	struct ksigaction ka;
	uint64_t all = ~0ULL, old;
	long b[6] = { (long)info, (long)&ka, 0, 0, 0, 0 };
	sigprocmask(2 /* SIG_SETMASK */, &all, &old);   /* no other signal comes first */
	lkl_syscall(NX2K_SYS_SIGNAL_DEQUEUE, b);
}

/* Called after every system call. Returns the value for x0. */
long nx2_signal_after(struct nx2_thread *t, long nr, long *args, long ret)
{
	for (int round = 0; round < 8; round++) {
		int restart = ret == -ERESTARTSYS || ret == -ERESTARTNOINTR || ret == -ERESTARTNOHAND ||
			      ret == -ERESTART_RESTARTBLOCK;
		if (!restart && !(t->kflags && (*t->kflags & (1UL << 2))))
			return ret;
		uint8_t info[128];
		struct ksigaction ka;
		long b[6] = { (long)info, (long)&ka, 0, 0, 0, 0 };
		/* a stop signal stops the task inside this call (job control):
		 * relatives taking turns in its memory go on meanwhile */
		int park = t->proc->share && t->proc->nthreads <= 1 && nx2_share_active(t->proc);
		if (park)
			nx2_share_park(t->proc);
		long sig = lkl_syscall(NX2K_SYS_SIGNAL_DEQUEUE, b);
		if (park)
			nx2_share_unpark(t->proc);
		if (sig <= 0) {
			if (!restart)
				return ret;
			/* nothing to deliver (ignored signal): restart transparently */
			if (ret == -ERESTART_RESTARTBLOCK) {
				long z[6] = { 0 };
				ret = lkl_syscall(SYS_restart_syscall, z);
			} else {
				ret = nx2_sys_redo(t, nr, args);
			}
			continue;
		}
		if (ka.handler == 0) {   /* SIG_DFL */
			int core, stop;
			if (!default_terminates((int)sig, &core, &stop)) {
				if (stop)
					NX2_LOGW(SIG, 7011, "pid %d: stop signal %ld not supported, ignored", t->proc->pid, sig);
				if (restart) {
					ret = nx2_sys_redo(t, nr, args);
					continue;
				}
				continue;
			}
			NX2_LOGI(SIG, 7012, "pid %d killed by signal %ld", t->proc->pid, sig);
			nx2_proc_exit(t, (int)sig | (core ? 0x80 : 0));
		}
		/* a handler: decide what the interrupted call returns */
		uint64_t saved_x0 = (uint64_t)ret;
		if (restart) {
			if (ret == -ERESTARTNOINTR || (ret == -ERESTARTSYS && (ka.flags & SA_RESTART))) {
				/* resume at the svc again with the original first argument */
				t->f.pc -= 4;
				saved_x0 = (uint64_t)args[0];
			} else {
				saved_x0 = (uint64_t)-NX2_EINTR;
			}
		}
		t->f.x[0] = saved_x0;
		uint64_t old, add = ka.mask | ((ka.flags & SA_NODEFER) ? 0 : (1ULL << (sig - 1)));
		sigprocmask(0 /* SIG_BLOCK */, &add, &old);
		enter_handler(t, (int)sig, info, &ka, old);
		return (long)saved_x0;
	}
	return ret;
}

/* resume point for a pc after an svc site: the site's veneer, or 0. Only
 * addresses inside one of the process' images are looked at (a fault here
 * would end everything). */
static uint64_t veneer_for(struct nx2_proc *p, uint64_t pc)
{
	struct nx2_image *img = NULL;
	for (struct nx2_image *i = p->images; i; i = i->next)
		if (pc - 4 >= i->map_base && pc <= i->map_base + i->map_len)
			img = i;
	if (!img)
		return 0;
	uint32_t b, w5;
	memcpy(&b, (void *)(pc - 4), 4);
	if ((b & 0xfc000000u) != 0x14000000u)
		return 0;
	uint64_t v = nx2_dec_b_target(pc - 4, b);
	if (v < img->map_base || v + 24 > img->map_base + img->map_len)
		return 0;
	uint32_t first;
	memcpy(&first, (void *)v, 4);
	memcpy(&w5, (void *)(v + 20), 4);
	if (first != NX2_INSN_STP_X16_X30_PRE || w5 != NX2_INSN_NOP)
		return 0;
	return v + 12;
}

long nx2_sys_rt_sigreturn(struct nx2_thread *t)
{
	struct nx2_frame *f = &t->f;
	struct rt_sigframe *fr = (struct rt_sigframe *)f->sp;
	struct sigctx *mc = &fr->uc.mc;
	memcpy(f->x, mc->regs, sizeof(f->x));
	f->sp = mc->sp;
	f->pc = mc->pc;
	f->nzcv = mc->pstate & 0xf0000000ULL;
	for (uint8_t *p = mc->reserved; p < mc->reserved + sizeof(mc->reserved) - 8;) {
		uint32_t magic, size;
		memcpy(&magic, p, 4);
		memcpy(&size, p + 4, 4);
		if (!magic || size < 8)
			break;
		if (magic == FPSIMD_MAGIC && size >= sizeof(struct fpsimd_ctx)) {
			struct fpsimd_ctx *fp = (struct fpsimd_ctx *)p;
			f->fpsr = fp->fpsr;
			f->fpcr = fp->fpcr;
			memcpy(f->q, fp->v, sizeof(f->q));
		}
		p += size;
	}
	uint64_t mask = fr->uc.uc_sigmask & ~((1ULL << 8) | (1ULL << 18));   /* never block KILL, STOP */
	sigprocmask(2 /* SIG_SETMASK */, &mask, NULL);
	t->ss_flags = fr->uc.uc_stack.flags & SS_DISABLE;
	f->resume = veneer_for(nx2_mm_owner(t->proc), f->pc);
	t->frame_replaced = 1;
	NX2_LOGD(SIG, 7030, "pid %d sigreturn: pc %#llx sp %#llx resume %#llx x30 %#llx", t->proc->pid,
		 (unsigned long long)f->pc, (unsigned long long)f->sp, (unsigned long long)f->resume,
		 (unsigned long long)f->x[30]);
	return (long)f->x[0];
}

/* A trapping instruction (BRK, HVC, privileged register): the signal goes
 * to this thread through the kernel, so it is handled like any other. */
void nx2_signal_trap(struct nx2_thread *t, int sig, uint64_t pc, uint32_t insn)
{
	NX2_LOGW(SIG, 7001, "pid %d tid %d: instruction %08x at %#llx -> signal %d", t->proc->pid, t->tid, insn,
		 (unsigned long long)pc, sig);
	long a[6] = { t->proc->pid, t->tid, sig, 0, 0, 0 };
	lkl_syscall(131 /* tgkill */, a);
}
