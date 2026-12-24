/* SPDX-License-Identifier: GPL-2.0-or-later
 * Guest memory: mmap, munmap, mprotect, brk, mremap, madvise.
 *
 * Kinds of areas (struct nx2_vma):
 *   ANON/FILE/STACK/BRK  data window: fresh pages (nx2h_data_map), R/RW/none
 *   RESV                 image window: address space reserved, nothing
 *                        mapped (anonymous PROT_NONE mmap). Has hidden
 *                        slack before and after for veneer islands.
 *   IMAGE                an ELF object mapped as one image (rt/elf/image.c)
 *   WDATA                data inside a reservation (malloc's heaps grow by
 *                        mprotect inside a PROT_NONE reservation): mapped as
 *                        an RW-only image, 2 MiB at a time
 *   SHARED               MAP_SHARED of a file: one object per inode at one
 *                        address for every process (single address space)
 * No area is ever writable and executable (Horizon refuses it); PROT_EXEC on
 * anonymous memory (a JIT) is refused with EACCES and reported.
 */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lkl.h>

#include "../rt.h"
#include "../elf/rewrite.h"
#include "../elf/firefox.h"
#include "../elf/plan.h"
#include "va.h"
#include "shmem_size.h"
#include "nx2diag.h"
#include "../sync/sync.h"

#define PAGE 4096ULL
#define UP(x, a) (((x) + (a) - 1) & ~((uint64_t)(a) - 1))
#define DOWN(x, a) ((x) & ~((uint64_t)(a) - 1))
#define TWO_MB (2ULL << 20)
#define SLACK (1ULL << 20)
#define RESV_KEEP (8ULL << 20)   /* of a cut: ld.so aligns libraries that way, their veneers may need it */

#define L_PROT_READ 1
#define L_PROT_WRITE 2
#define L_PROT_EXEC 4
#define L_MAP_SHARED 0x01
#define L_MAP_PRIVATE 0x02
#define L_MAP_FIXED 0x10
#define L_MAP_ANONYMOUS 0x20
#define L_MAP_FIXED_NOREPLACE 0x100000
#define L_MREMAP_MAYMOVE 1
#define L_MADV_DONTNEED 4

enum { RESV = 100, WDATA, WDATA_JIT, };
#define NX2_JIT_MAX_MAPS 1024
#define NX2_JIT_MAX_ALLOC (256ULL << 10)
#define JIT_UNIT (64ULL << 10)
/* RO keeps 3584 mappings for all programs together, the images of a full
 * desktop with Firefox need up to 1800 of them (session 48) */
#define JIT_UNITS_MAX 1400

struct vma {
	uint64_t start, end;
	int kind, prot;
	int discarded;               /* replaced by anonymous MAP_FIXED NONE */
	struct nx2_image *img;
	uint64_t va_lo, va_hi;       /* address space owned (RESV: with slack) */
	void *stage;                 /* WDATA / WDATA_JIT */
	uint8_t *live;               /* WDATA: a bit per page the program may use */
	uint8_t *gone;               /* WDATA: a bit per page it has unmapped (behind live) */
	uint32_t nlive, ngone;       /* how many of either */
	uint64_t idle_seq;           /* WDATA without a live page: since when */
	uint8_t *jit_prot;           /* WDATA_JIT: per-4KiB-page Linux prot flags */
	int jit_area;                /* RESV, WDATA_JIT: part of a JavaScript engine's code range */
	void *stage_block;           /* unit of such a range: what stage lies in (JIT_UNIT + PAGE) */
	int born_borrowed;           /* made by a fork child in its parent's memory */
	uint64_t born_seq;           /* when (fork snapshots nest)*/
	struct hblock *hb;           /* data_anywhere: the host block behind it */
	struct shobj *sh;            /* NX2_VMA_SHARED */
	int sh_fd;                   /* SHARED: descriptor it was mapped through (hint) */
	int sh_rw;                   /* SHARED: counted in sh->rw_refs */
	struct vma *next;
};

/* ---- MAP_SHARED: one object per file (or per shared anonymous mapping)
 * at one address for every process - the single address space makes that
 * real sharing: a Wayland client's wl_shm pool and its compositor see the
 * same pixels, a fork child's writes reach its parent. Contents are read
 * from the file when the object is made and written back to the file when
 * the last mapping goes (and on msync): a compositor fills a memfd (keymap)
 * through a mapping, unmaps it, and its clients read or map the file. Room
 * for growth is reserved; a mapping beyond it moves the object (logged). */
struct shobj {
	uint64_t dev, ino;           /* 0/0: anonymous or detached */
	uint64_t addr, cap;
	int refs;
	int rw_refs;                 /* writable mappings among refs (sh_lock) */
	int unsaved;                 /* a writable mapping may have changed it since it was written back (sh_lock) */
	char *path;                  /* the file's name when it was mapped, or NULL */
	uint64_t born;               /* when the file was made, 0: not known */
	uint64_t stray_since;        /* not 0: nobody has it mapped, but its file lacks the contents (sh_lock) */
	int sysv;                    /* 1: a segment of shmget, stays without mappings; 2: removed, goes with the last */
	struct shobj *next;
};
static struct shobj *shobjs;
static struct nx2_mutex sh_lock;
static struct shobj *sh_get(int fd, uint64_t off, uint64_t len);
static void sh_put(struct shobj *o);

/* data_anywhere: a host data block may be split between areas by partial
 * munmap; it goes back to the host when the last part goes */
struct hblock {
	uint64_t addr, len;
	int refs;
	struct nx2h_hold hold;   /* len != 0: address reserved, no backing */
	struct rofile *ro;       /* the memory is this one's, shared with other processes */
};

/* ---- read-only program files: one copy for all processes ----
 * A private file mapping is a copy in memory here. Each of LibreWolf's larger
 * processes had its own of both omni.ja (245 MiB) and read it again to get it.
 * All processes share one address space, so they can use the same copy at the
 * same address. Only files below /usr, where nothing is changed in place: an
 * update writes a new file, and the key holds inode, size and both times. */
#define ROFILE_MIN (1ULL << 20)
struct rofile {
	struct nx2_file_key key;
	uint64_t off, len, addr;
	int refs;
	int state;                   /* 0: being read, 1: complete, -1: could not be read */
	struct rofile *next;
};
static struct rofile *rofiles;
static struct nx2_mutex ro_lock;

/* ro_lock held */
static void ro_unlink(struct rofile *r)
{
	for (struct rofile **q = &rofiles; *q; q = &(*q)->next)
		if (*q == r) {
			*q = r->next;
			return;
		}
}

/* ro_lock held */
static void ro_drop(struct rofile *r)
{
	if (--r->refs)
		return;
	ro_unlink(r);
	if (r->state > 0)
		nx2h_data_unmap(r->addr, r->len);
	free(r);
}

static void ro_put(struct rofile *r)
{
	nx2_mutex_lock(&ro_lock);
	ro_drop(r);
	nx2_mutex_unlock(&ro_lock);
}

/* The program changes such a mapping after all (mprotect, MAP_FIXED): only
 * when nobody else uses it, and from then on it is an ordinary block. */
static int ro_own(struct nx2_proc *p, struct hblock *hb)
{
	struct rofile *r = hb ? hb->ro : NULL;
	if (!r)
		return 0;
	nx2_mutex_lock(&ro_lock);
	int others = r->refs - 1;
	if (!others) {
		ro_unlink(r);
		hb->ro = NULL;
		free(r);
	}
	nx2_mutex_unlock(&ro_lock);
	if (others)
		NX2_LOGW(MEM, 3066, "pid %d: %#llx+%#llx is used by %d more, not made writable", p->pid,
			 (unsigned long long)hb->addr, (unsigned long long)hb->len, others);
	return others ? -1 : 0;
}

static int anywhere(void) { return nx2h_info()->data_anywhere; }

static void hb_put(struct hblock *hb)
{
	if (hb && --hb->refs == 0) {
		if (hb->ro)
			ro_put(hb->ro);
		else if (hb->hold.len)
			nx2h_data_forget(&hb->hold);
		else
			nx2h_data_unmap(hb->addr, hb->len);
		free(hb);
	}
}

/* Only whole anonymous host blocks. Neither an ordinary mprotect(NONE)
 * nor a guard page on a live huge allocation relinquishes its contents. */
static void hb_discard(struct nx2_proc *p, struct hblock *hb)
{
	if (!hb || hb->hold.len || hb->len < (1ULL << 20) || p->borrowed_by)
		return;
	uint64_t at = hb->addr;
	for (struct vma *v = (struct vma *)p->vmas; v && at < hb->addr + hb->len; v = v->next) {
		if (v->end <= at)
			continue;
		if (v->start != at || v->hb != hb || !v->discarded || v->kind != NX2_VMA_ANON)
			return;
		at = v->end;
	}
	if (at == hb->addr + hb->len)
		nx2h_data_discard(&hb->hold, hb->addr, hb->len, p->pid);
}

static int hb_reclaim(struct hblock *hb)
{
	if (!hb || !hb->hold.len)
		return 0;
	uint64_t addr = hb->addr;
	if (nx2h_data_map_private(&addr, hb->len, hb->hold.pid))
		return -NX2_ENOMEM;
	/* Only the requested subrange will subsequently become accessible. */
	if (nx2h_data_protect(addr, hb->len, 0)) {
		nx2h_data_unmap(addr, hb->len);
		return -NX2_ENOMEM;
	}
	nx2h_data_forget(&hb->hold);
	return 0;
}

static int hprot(int lprot)
{
	return (lprot & L_PROT_READ ? NX2H_PROT_R : 0) | (lprot & L_PROT_WRITE ? NX2H_PROT_W : 0);
}

static struct nx2_mutex *plock(struct nx2_proc *p) { return (struct nx2_mutex *)p->lock; }

int nx2_mm_init_proc(struct nx2_proc *p)
{
	p->vmas = NULL;
	const char *je = getenv("NX2_WX_JIT");
	p->jit_ok = (je && je[0] == '1') ? 1 : 0;
	p->jit_maps = 0;
	/* brk: 1 GiB of address space, committed in 2 MiB steps (none when the
	 * host places data: brk then never grows, glibc uses mmap) */
	if (anywhere()) {
		p->brk_start = p->brk_cur = p->brk_end = 0;
		return 0;
	}
	uint64_t b = nx2_va_alloc(NX2_VA_DATA, 1ULL << 30, TWO_MB, 0);
	if (!b)
		return -NX2_ENOMEM;
	p->brk_start = p->brk_cur = b;
	p->brk_end = b;   /* committed end */
	return 0;
}

static struct vma *find(struct nx2_proc *p, uint64_t a)
{
	for (struct vma *v = (struct vma *)p->vmas; v && v->start <= a; v = v->next)
		if (a < v->end)
			return v;
	return NULL;
}

static uint64_t vma_seq;

static void link_vma(struct nx2_proc *p, struct vma *nv)
{
	struct vma **pp = (struct vma **)&p->vmas;
	while (*pp && (*pp)->start < nv->start)
		pp = &(*pp)->next;
	nv->next = *pp;
	*pp = nv;
}

static void insert(struct nx2_proc *p, struct vma *nv)
{
	if (p->borrowed_by)
		nv->born_borrowed = 1;
	nv->born_seq = __atomic_add_fetch(&vma_seq, 1, __ATOMIC_RELAXED);
	link_vma(p, nv);
}

/* A part of an area is as old as the area. Until 0.5.5 it counted as new: when
 * a fork child had divided one of its parent's areas (mprotect of a part, a
 * commit in a reservation), the parent lost the part with the child's end. */
static void insert_part(struct nx2_proc *p, struct vma *nv, const struct vma *of)
{
	nv->born_borrowed = of->born_borrowed;
	nv->born_seq = of->born_seq;
	link_vma(p, nv);
}

static struct vma *new_vma(uint64_t s, uint64_t e, int kind, int prot)
{
	struct vma *v = calloc(1, sizeof(*v));
	if (v) {
		v->start = s;
		v->end = e;
		v->kind = kind;
		v->prot = prot;
		v->va_lo = s;
		v->va_hi = e;
	}
	return v;
}

/* Splits a data area (ANON/FILE/STACK) at `at` (start < at < end): v keeps
 * [start, at), the new area [at, end) gets the same kind, rights, host block
 * (one more reference) and fork bookkeeping. 0.4.1 changed the rights of a
 * whole area when a part was protected: a fork snapshot then copied pages it
 * believed readable that were PROT_NONE on the host (sandbox 0.5.0, Plasma:
 * fault in snap_add, the whole process ended). Lock held. */
static int split_data(struct nx2_proc *p, struct vma *v, uint64_t at)
{
	if (at <= v->start || at >= v->end)
		return 0;
	struct vma *t = new_vma(at, v->end, v->kind, v->prot);
	if (!t)
		return -NX2_ENOMEM;
	t->discarded = v->discarded;
	t->hb = v->hb;
	if (t->hb)
		t->hb->refs++;
	t->va_hi = v->va_hi > at ? v->va_hi : at;
	v->end = at;
	if (v->va_hi > at)
		v->va_hi = at;
	insert_part(p, t, v);
	return 0;
}

static int views_keep(struct nx2_proc *p, const struct vma *v);

/* fresh RW pages in the data window, then the requested rights */
static long commit_data(uint64_t a, uint64_t len, int lprot)
{
	uint64_t at = a;
	int rc = nx2h_data_map(&at, len);
	if (rc) {
		NX2_LOGW(MEM, 3011, "data map %llu KiB failed: %s", (unsigned long long)(len >> 10), nx2h_strerror(rc));
		return -NX2_ENOMEM;
	}
	if (hprot(lprot) != (NX2H_PROT_R | NX2H_PROT_W) && (rc = nx2h_data_protect(a, len, hprot(lprot)))) {
		nx2h_data_unmap(at, len);   /* do not leave the pages mapped */
		return -NX2_ENOMEM;
	}
	return 0;
}

/* ---- what the program uses of a WDATA piece ----
 * A piece can only be mapped and unmapped as a whole. mozjemalloc (Firefox
 * 162, LibreWolf) gives memory back in other portions than it asked for, by
 * munmap or MAP_FIXED PROT_NONE. Until 0.5.5 such a part stayed for as long as
 * the process ran: 1347 MiB in LibreWolf's main process after five minutes,
 * copied with every fork, until no tab could start any more. Now each piece
 * knows its live pages and goes back once it has none (wdata_sweep). A page
 * that is not live holds anything; it is cleared when it becomes live. */
#define WDATA_IDLE_MAX (32ULL << 20)   /* kept per process for the next commits: mapping costs ~1 ms per MiB */
#define WDATA_IDLE_PIECE (4ULL << 20)  /* larger pieces are never kept */

static int bit_get(const uint8_t *m, size_t i) { return m[i >> 3] >> (i & 7) & 1; }

/* sets or clears the bits [i, end); returns how many changed */
static uint32_t bits_put(uint8_t *m, size_t i, size_t end, int on)
{
	uint32_t n = 0;
	while (i < end) {
		if (!(i & 7) && end - i >= 8) {
			n += (uint32_t)__builtin_popcount(on ? (uint8_t)~m[i >> 3] : m[i >> 3]);
			m[i >> 3] = on ? 0xff : 0;
			i += 8;
			continue;
		}
		if (bit_get(m, i) != on) {
			m[i >> 3] ^= (uint8_t)(1 << (i & 7));
			n++;
		}
		i++;
	}
	return n;
}

/* the end of the run of equal bits that starts at i */
static size_t bits_run(const uint8_t *m, size_t i, size_t end)
{
	int on = bit_get(m, i);
	for (i++; i < end;) {
		if (!(i & 7) && end - i >= 8 && m[i >> 3] == (on ? 0xff : 0))
			i += 8;
		else if (bit_get(m, i) == on)
			i++;
		else
			break;
	}
	return i;
}

/* The program may use [lo, hi) of v from now on. fresh: with zero pages all
 * over (mmap); else what it has already keeps its contents (mprotect). */
static void wdata_use(struct vma *v, uint64_t lo, uint64_t hi, int fresh)
{
	size_t i = (lo - v->start) / PAGE, end = (hi - v->start) / PAGE;
	if (fresh) {
		memset((void *)lo, 0, hi - lo);
	} else if (v->nlive != (v->end - v->start) / PAGE) {
		for (size_t j = i, k; j < end; j = k) {
			k = bits_run(v->live, j, end);
			if (!bit_get(v->live, j))
				memset((void *)(v->start + j * PAGE), 0, (k - j) * PAGE);
		}
	}
	v->nlive += bits_put(v->live, i, end, 1);
	v->idle_seq = 0;
}

static void wdata_idle(struct vma *v)
{
	static uint64_t seq;
	v->idle_seq = v->nlive ? 0 : __atomic_add_fetch(&seq, 1, __ATOMIC_RELAXED);
}

/* The program gives [lo, hi) of v back: until its next commit, or for good
 * (gone: munmap). The caller sweeps when it is done with the list. Fork
 * relatives in the same memory have a map of live pages each (snapshots). */
static void wdata_unuse(struct nx2_proc *p, struct vma *v, uint64_t lo, uint64_t hi, int gone)
{
	size_t i = (lo - v->start) / PAGE, end = (hi - v->start) / PAGE;
	v->nlive -= bits_put(v->live, i, end, 0);
	if (gone && !p->borrowed_by)
		v->ngone += bits_put(v->gone, i, end, 1);
	if (!v->idle_seq)
		wdata_idle(v);
}

/* data inside a reservation: an RW-only image of fresh staging pages, of
 * which the program asked for [lo, hi) */
static struct vma *commit_wdata(uint64_t a, uint64_t len, uint64_t lo, uint64_t hi)
{
	size_t map = (len / PAGE + 7) / 8;
	uint8_t *live = calloc(2, map);
	void *st = live ? nx2h_stage_alloc(len) : NULL;
	if (!st) {
		free(live);
		return NULL;
	}
	memset(st, 0, len);
	struct nx2h_range r = { 0, len, NX2H_PROT_R | NX2H_PROT_W };
	NX2_OP(CODE, 4110, "image-window data %#llx %llu KiB", (unsigned long long)a, (unsigned long long)(len >> 10));
	int rc = nx2h_image_map(a, st, len, &r, 1);
	if (rc == NX2H_EAGAIN) {   /* once more from other pages, as for libraries (image.c) */
		void *other = nx2h_stage_alloc(len);
		if (other) {
			memset(other, 0, len);
			rc = nx2h_image_map(a, other, len, &r, 1);
			nx2h_stage_free(rc ? other : st, len);
			if (!rc)
				st = other;
		}
	}
	if (rc) {
		nx2h_stage_free(st, len);
		free(live);
		return NULL;
	}
	struct vma *v = new_vma(a, a + len, WDATA, L_PROT_READ | L_PROT_WRITE);
	if (!v) {
		if (!nx2h_image_unmap(a, st, len))
			nx2h_stage_free(st, len);
		free(live);
		return NULL;
	}
	v->stage = st;
	v->live = live;
	v->gone = live + map;
	v->nlive = bits_put(live, (lo - a) / PAGE, (hi - a) / PAGE, 1);
	return v;
}

static void drop_vma(struct nx2_proc *p, struct vma *v);

static void unlink_vma(struct nx2_proc *p, struct vma *v)
{
	struct vma **pp = (struct vma **)&p->vmas;
	while (*pp != v)
		pp = &(*pp)->next;
	*pp = v->next;
}

/* two parts of one reservation become one again, so the next commit there is
 * one piece */
static void resv_join(struct vma *a)
{
	struct vma *b = a ? a->next : NULL;
	if (!b || a->kind != RESV || b->kind != RESV || a->end != b->start || a->va_hi != a->end ||
	    b->va_lo != b->start || a->jit_area || b->jit_area || a->born_seq != b->born_seq)
		return;
	a->end = b->end;
	a->va_hi = b->va_hi;
	a->next = b->next;
	free(b);
}

/* The program cut a part off a reservation: its addresses go back at once,
 * not with the rest. Each sandbox of the browser reserves 16 GiB to keep 8
 * aligned ones; three of them filled the window. */
static void resv_cut(struct vma *v)
{
	uint64_t keep = v->end - v->start < NX2_VA_HUGE ? RESV_KEEP : 0;
	uint64_t lo = v->start - keep, hi = v->end + keep;
	if (v->va_lo < lo) {
		nx2_va_free(NX2_VA_IMAGE, v->va_lo, lo - v->va_lo);
		v->va_lo = lo;
	}
	if (v->va_hi > hi) {
		nx2_va_free(NX2_VA_IMAGE, hi, v->va_hi - hi);
		v->va_hi = hi;
	}
}

/* v has no live page: its memory goes back to the host, the addresses the
 * program still owns stay reserved. Returns 0 when v is gone. */
static int wdata_release(struct nx2_proc *p, struct vma *v)
{
	uint64_t start = v->start, end = v->end;
	size_t np = (end - start) / PAGE;
	struct vma *keep = NULL, **tail = &keep;
	for (size_t i = 0, j; i < np; i = j) {
		j = bits_run(v->gone, i, np);
		if (bit_get(v->gone, i))
			continue;
		if (!(*tail = new_vma(start + i * PAGE, start + j * PAGE, RESV, 0))) {
			while (keep) {
				struct vma *n = keep->next;
				free(keep);
				keep = n;
			}
			return -1;
		}
		tail = &(*tail)->next;
	}
	if (nx2h_image_unmap(start, v->stage, end - start)) {
		while (keep) {
			struct vma *n = keep->next;
			free(keep);
			keep = n;
		}
		v->idle_seq = UINT64_MAX;   /* stays mapped and can be committed again */
		return -1;
	}
	nx2h_stage_free(v->stage, end - start);
	for (size_t i = 0, j; i < np; i = j) {
		j = bits_run(v->gone, i, np);
		if (bit_get(v->gone, i))
			nx2_va_free(NX2_VA_IMAGE, start + i * PAGE, (j - i) * PAGE);
	}
	unlink_vma(p, v);
	while (keep) {
		struct vma *n = keep->next, *prev = NULL;
		insert_part(p, keep, v);
		resv_join(keep);
		for (struct vma *q = (struct vma *)p->vmas; q && q != keep; q = q->next)
			prev = q;
		resv_join(prev);
		keep = n;
	}
	free(v->live);
	free(v);
	return 0;
}

/* Pieces without a live page go back, except for a few small ones: the
 * oldest first. Lock held; the caller must not keep positions in the list. */
static void wdata_sweep(struct nx2_proc *p)
{
	if (p->borrowed_by)
		return;
	for (;;) {
		uint64_t idle = 0;
		struct vma *old = NULL;
		for (struct vma *v = (struct vma *)p->vmas; v; v = v->next) {
			if (v->kind != WDATA || v->nlive || v->idle_seq == UINT64_MAX)
				continue;
			uint64_t len = v->end - v->start;
			if (len > WDATA_IDLE_PIECE || v->ngone == len / PAGE) {
				old = v;
				idle = UINT64_MAX;
				break;
			}
			idle += len;
			if (!old || v->idle_seq < old->idle_seq)
				old = v;
		}
		if (!old || idle <= WDATA_IDLE_MAX || wdata_release(p, old))
			return;
	}
}

/* Transfer exactly [lo, hi) to a new image or WDATA. Trimmed visible
 * reservations must never own live veneer pages. Return unused hidden
 * slack immediately so the next aligned library can follow this one. */
static void consume_resv(struct nx2_proc *p, struct vma *r, uint64_t lo, uint64_t hi, struct vma *head)
{
	if (head) {
		head->va_lo = r->va_lo;
		insert_part(p, head, r);
	} else if (lo > r->va_lo) {
		nx2_va_free(NX2_VA_IMAGE, r->va_lo, lo - r->va_lo);
	}
	if (hi < r->end) {
		r->start = r->va_lo = hi;
	} else {
		if (hi < r->va_hi)
			nx2_va_free(NX2_VA_IMAGE, hi, r->va_hi - hi);
		struct vma **pp = (struct vma **)&p->vmas;
		while (*pp != r)
			pp = &(*pp)->next;
		*pp = r->next;
		free(r);
	}
}

/* The caller passes the single RESV covering a. Commit no more than
 * that area, and leave the reservation intact on allocation failure. */
static long resv_commit(struct nx2_proc *p, struct vma *v, uint64_t a, uint64_t len)
{
	if (len > v->end - a)
		return -NX2_ENOMEM;
	/* a chunk (mozjemalloc: 1 MiB) is a piece of its own and can go back
	 * alone; heaps that grow in small steps take 2 MiB at a time */
	uint64_t grain = len > (512ULL << 10) ? 1ULL << 20 : TWO_MB;
	uint64_t s = DOWN(a, grain), e = UP(a + len, grain);
	if (s < v->start) s = v->start;
	if (e > v->end) e = v->end;
	struct vma *head = NULL;
	if (v->start < s && !(head = new_vma(v->start, s, RESV, 0)))
		return -NX2_ENOMEM;
	struct vma *data = commit_wdata(s, e - s, a, a + len);
	if (!data) {
		free(head);
		return -NX2_ENOMEM;
	}
	struct vma of = *v;   /* consume_resv may free it */
	consume_resv(p, v, s, e, head);
	insert_part(p, data, &of);
	return 0;
}

/* Is fd an ELF object whose first PT_LOAD starts at file offset off? */
static int elf_first_segment(int fd, uint64_t off, int *first_prot, uint64_t *span)
{
	unsigned char eh[64];
	if (lkl_sys_pread64(fd, (char *)eh, 64, 0) != 64 || memcmp(eh, "\177ELF", 4) || eh[4] != 2)
		return 0;
	uint64_t phoff;
	uint16_t phnum, phentsize, type;
	memcpy(&type, eh + 16, 2);
	memcpy(&phoff, eh + 32, 8);
	memcpy(&phentsize, eh + 54, 2);
	memcpy(&phnum, eh + 56, 2);
	if (type != 3 || phentsize != 56 || phnum > 64)
		return 0;
	unsigned char ph[64 * 56];
	if (lkl_sys_pread64(fd, (char *)ph, (unsigned long)phnum * 56, phoff) != phnum * 56)
		return 0;
	int found = 0;
	uint64_t lo = ~0ULL, hi = 0;
	for (int i = 0; i < phnum; i++) {
		uint32_t pt, pf;
		uint64_t po, pv, pm;
		memcpy(&pt, ph + i * 56, 4);
		memcpy(&pf, ph + i * 56 + 4, 4);
		memcpy(&po, ph + i * 56 + 8, 8);
		memcpy(&pv, ph + i * 56 + 16, 8);
		memcpy(&pm, ph + i * 56 + 40, 8);
		if (pt != 1)
			continue;
		if (!found) {
			found = DOWN(po, PAGE) == off;
			*first_prot = (pf & 4 ? L_PROT_READ : 0) | (pf & 2 ? L_PROT_WRITE : 0) | (pf & 1 ? L_PROT_EXEC : 0);
		}
		if (pv < lo) lo = pv;
		if (pv + pm > hi) hi = pv + pm;
	}
	*span = UP(hi, PAGE) - DOWN(lo, PAGE);
	return found;
}

static long map_image(struct nx2_proc *p, int fd, uint64_t fixed, struct vma *resv)
{
	char path[64];
	snprintf(path, sizeof(path), "fd %d", fd);
	char link[160] = {0};
	char procp[64];
	snprintf(procp, sizeof(procp), "/proc/self/fd/%d", fd);
	lkl_sys_readlink(procp, link, sizeof(link) - 1);
	struct nx2_image *img;
	struct nx2_image_request r = { .existing = p->images };
	if (resv)
		r = (struct nx2_image_request){fixed, resv->end, resv->va_lo, resv->va_hi, p->images};
	long rc = nx2_image_load_fd(fd, link[0] ? link : path, &r, &img);
	if (rc)
		return rc;
	uint64_t s = DOWN(img->lo, PAGE), e = UP(img->hi, PAGE);
	/* everything that can fail first, so a failure changes nothing */
	struct vma *head = NULL, *v = new_vma(s, e, NX2_VMA_IMAGE, L_PROT_READ | L_PROT_EXEC);
	if (v && resv && resv->start < img->map_base &&
	    !(head = new_vma(resv->start, img->map_base, RESV, 0))) {
		free(v);
		v = NULL;
	}
	if (!v) {
		nx2_image_free(img);
		return -NX2_ENOMEM;
	}
	if (img->shared)
		v->prot = L_PROT_READ;
	if (resv) {
		consume_resv(p, resv, img->map_base, img->map_base + img->map_len, head);
		img->owns_va = 1;
	}
	v->img = img;
	v->va_lo = img->map_base;
	v->va_hi = img->map_base + img->map_len;
	insert(p, v);
	img->next = p->images;
	p->images = img;
	if (!p->jit_ok && strstr(img->path, "libLLVM")) {
		p->jit_ok = 1;
		NX2_LOGI(MEM, 3027, "pid %d: W^X JIT slabs enabled (%s)", p->pid, img->path);
	}
	return (long)s;
}

/* W^X JIT slab allocation in IMAGE_WINDOW: allocated RW via nx2h_image_map
 * and promoted strictly to RX on mprotect(PROT_READ|PROT_EXEC) without ever
 * creating an RWX mapping (ldr:ro MapJitImage compliant). Lies as near
 * to hint as there is room, if that is not 0. Lock held. */
static uint64_t jit_alloc_vma(struct nx2_proc *p, uint64_t len, uint64_t hint)
{
	size_t npages = (size_t)(len / PAGE);
	uint8_t *pp = malloc(npages ? npages : 1);
	if (!pp)
		return 0;
	memset(pp, L_PROT_READ | L_PROT_WRITE, npages ? npages : 1);
	uint64_t a = hint ? nx2_va_near(NX2_VA_IMAGE, hint, len) : nx2_va_alloc(NX2_VA_IMAGE, len, PAGE, 0);
	if (!a) {
		free(pp);
		return 0;
	}
	void *st = nx2h_stage_alloc(len);
	if (!st) {
		nx2_va_free(NX2_VA_IMAGE, a, len);
		free(pp);
		return 0;
	}
	memset(st, 0, len);
	struct nx2h_range r = { 0, len, NX2H_PROT_R | NX2H_PROT_W };
	if (nx2h_image_map(a, st, len, &r, 1)) {
		nx2h_stage_free(st, len);
		nx2_va_free(NX2_VA_IMAGE, a, len);
		free(pp);
		return 0;
	}
	struct vma *v = new_vma(a, a + len, WDATA_JIT, L_PROT_READ | L_PROT_WRITE);
	if (!v) {
		if (!nx2h_image_unmap(a, st, len)) {
			nx2h_stage_free(st, len);
			nx2_va_free(NX2_VA_IMAGE, a, len);
		}
		free(pp);
		return 0;
	}
	v->stage = st;
	v->jit_prot = pp;
	insert(p, v);
	p->jit_maps++;
	return a;
}

static int jit_hprot(int lprot)
{
	if (lprot & L_PROT_EXEC)
		return NX2H_PROT_R | NX2H_PROT_X;
	if (lprot & L_PROT_WRITE)
		return NX2H_PROT_R | NX2H_PROT_W;
	if (lprot & L_PROT_READ)
		return NX2H_PROT_R;
	return NX2H_PROT_NONE;
}

static int jit_build_ranges(const uint8_t *pp, size_t npages, struct nx2h_range *out, size_t cap)
{
	int nr = 0;
	size_t i = 0;
	while (i < npages) {
		int hp = jit_hprot(pp[i]);
		size_t j = i + 1;
		while (j < npages && jit_hprot(pp[j]) == hp)
			j++;
		if ((size_t)nr >= cap)
			return -1;
		out[nr++] = (struct nx2h_range){ (uint64_t)i * PAGE, (uint64_t)(j - i) * PAGE, hp };
		i = j;
	}
	return nr;
}

static long jit_protect_vma(struct nx2_proc *p, struct vma *v, uint64_t a, uint64_t e, int prot)
{
	if ((prot & L_PROT_WRITE) && (prot & L_PROT_EXEC)) {
		NX2_LOGW(MEM, 3028, "pid %d: W^X JIT refused RWX mprotect at %#llx", p->pid, (unsigned long long)a);
		return -NX2_EACCES;
	}
	uint64_t len = v->end - v->start;
	size_t npages = (size_t)(len / PAGE);
	size_t p0 = (size_t)((a - v->start) / PAGE);
	size_t p1 = (size_t)((e - v->start) / PAGE);
	if (!v->jit_prot || p1 > npages)
		return -NX2_EINVAL;
	int changed = 0;
	for (size_t i = p0; i < p1; i++) {
		if (v->jit_prot[i] != (uint8_t)prot) {
			changed = 1;
			break;
		}
	}
	if (!changed)
		return 0;
	/* At most 16 pages for SpiderMonkey and 64 for other JIT slabs.
	 * Avoid two allocations under the process lock on every RW/RX flip. */
	_Static_assert(JIT_UNIT <= NX2_JIT_MAX_ALLOC, "JIT scratch too small");
	uint8_t next_pp[NX2_JIT_MAX_ALLOC / PAGE];
	struct nx2h_range rr[NX2_JIT_MAX_ALLOC / PAGE];
	if (npages > sizeof(next_pp))
		return -NX2_EINVAL;
	memcpy(next_pp, v->jit_prot, npages);
	for (size_t i = p0; i < p1; i++)
		next_pp[i] = (uint8_t)prot;
	int nr = jit_build_ranges(next_pp, npages, rr, npages);
	if (nr <= 0 || nx2h_image_unmap(v->start, v->stage, len))
		return -NX2_ENOMEM;
	/* This loop only reports diagnostics. Once full, do not keep the
	 * unit unmapped to construct messages that can no longer be logged.
	 * The mandatory W^X check above and the SVC scan below are separate.
	 * The engine keeps tables between its code. Read as instructions, their
	 * words are often ones for the kernel or a debugger; no program contains
	 * those, and they are not reported (60 false alarms in 12 sessions). Nor
	 * is a system call with a number in it: Linux knows only svc #0. */
	static _Atomic int told;
	if ((prot & L_PROT_EXEC) && v->jit_area && atomic_load_explicit(&told, memory_order_relaxed) < 40) {
		const uint32_t *w = (const uint32_t *)((uint8_t *)v->stage + (a - v->start));
		for (size_t i = 0; i < (e - a) / 4; i++) {
			struct nx2_site site;
			uint32_t insn = w[i];
			int kind = nx2_classify(&insn, &site);
			if ((kind == NX2_SITE_SVC && w[i] == 0xd4000001) || kind == NX2_SITE_INPLACE ||
			    (kind == NX2_SITE_MRS_EMU && ((w[i] >> 16) & 0xf) == 0xb)) {   /* a register for programs */
				if (atomic_fetch_add(&told, 1) >= 40)
					break;
				NX2_LOGW(MEM, 3083, "pid %d: generated code at %#llx: %08x (kind %d)", p->pid,
					 (unsigned long long)(a + i * 4), w[i], kind);
			}
		}
	}
	if ((prot & L_PROT_EXEC) && !v->jit_area) {
		/* Only the one Linux knows: between the code are numbers, and one
		 * in 65536 looks like a system call with some number in it. */
		const uint32_t *w = (const uint32_t *)((uint8_t *)v->stage + (a - v->start));
		int svc = 0;
		for (size_t i = 0; i < (e - a) / 4; i++)
			svc += w[i] == 0xd4000001;
		if (svc) {
			NX2_LOGW(MEM, 3029, "pid %d: JIT page at %#llx contains %d SVC instruction(s), refused",
				 p->pid, (unsigned long long)a, svc);
			int old_nr = jit_build_ranges(v->jit_prot, npages, rr, npages);
			if (old_nr > 0)
				nx2h_image_map(v->start, v->stage, len, rr, old_nr);
			return -NX2_EACCES;
		}
	}
	if (nx2h_image_map(v->start, v->stage, len, rr, nr)) {
		int old_nr = jit_build_ranges(v->jit_prot, npages, rr, npages);
		if (old_nr > 0)
			nx2h_image_map(v->start, v->stage, len, rr, old_nr);
		return -NX2_ENOMEM;
	}
	memcpy(v->jit_prot, next_pp, npages);
	if (p0 == 0 && p1 == npages)
		v->prot = prot;
	return 0;
}

/* ---- the code range of a JavaScript engine (SpiderMonkey) ----
 * It reserves the range once (PROT_NONE), makes units of 64 KiB executable
 * in it (mmap MAP_FIXED, PROT_READ | PROT_EXEC) and turns single pages of
 * them writable and back (mprotect), never both at once. ldr:ro can do
 * that: each unit is a mapping of its own, made anew with the pages' rights
 * at every change (about 100 us on the console). For that moment it is away.
 * The engine gives a unit to one runtime only, and the thread that changes
 * its code is the one that runs it; no other unit is touched.
 *
 * The memory behind a unit is never aligned like its address. The kernel
 * would otherwise make one entry of 16 pages or 2 MiB and take it apart at
 * the next change, with the neighbours' code away as well: another thread
 * running that faults, and a fault ends the host program (found by Firefox
 * Ounce, gx/host_nx.c).
 *
 * For Firefox, and for programs that ask for it with NX2_JIT=1. Firefox has
 * it whatever its settings say: refused the memory for its code, it ends
 * itself by writing to address 0, and that ends the host program. */
static _Atomic int jit_units;

void nx2_mm_set_program(struct nx2_proc *p, const char *path, char *const *envp)
{
	const char *base = strrchr(path, '/');
	const char *name = base ? base + 1 : path;
	p->jit_area = !strcmp(name, "firefox") || !strcmp(name, "librewolf") || !strcmp(name, "librewolf-bin");
	for (; envp && *envp; envp++)
		if (!strcmp(*envp, "NX2_JIT=1"))
			p->jit_area = 1;
}

static void jit_unit_free(void *block) { nx2h_stage_free(block, JIT_UNIT + PAGE); }

/* Makes the unit at a, inside the reservation r. Lock held. */
static long jit_unit_map(struct nx2_proc *p, struct vma *r, uint64_t a, int prot)
{
	size_t np = JIT_UNIT / PAGE;
	if (atomic_fetch_add(&jit_units, 1) >= JIT_UNITS_MAX) {
		static _Atomic int said;
		if (!atomic_exchange(&said, 1))
			NX2_LOGW(MEM, 3080, "pid %d: no more code for JavaScript, %d units are in use", p->pid, JIT_UNITS_MAX);
		atomic_fetch_sub(&jit_units, 1);
		return -NX2_ENOMEM;
	}
	struct vma *head = NULL, *v = new_vma(a, a + JIT_UNIT, WDATA_JIT, prot);
	uint8_t *pp = malloc(np), *block = nx2h_stage_alloc(JIT_UNIT + PAGE);
	if (!v || !pp || !block || (r->start < a && !(head = new_vma(r->start, a, RESV, 0))))
		goto fail;
	uint8_t *st = block + (((uint64_t)block - a) % JIT_UNIT ? 0 : PAGE);
	memset(st, 0, JIT_UNIT);
	memset(pp, prot, np);
	struct nx2h_range range = { 0, JIT_UNIT, jit_hprot(prot) };
	if (nx2h_image_map(a, st, JIT_UNIT, &range, 1))
		goto fail;
	if (head)
		head->jit_area = 1;
	if (!r->jit_area)
		NX2_LOGI(MEM, 3081, "pid %d: code range of a JavaScript engine, %llu MiB", p->pid,
			 (unsigned long long)((r->end - r->start) >> 20));
	r->jit_area = 1;
	consume_resv(p, r, a, a + JIT_UNIT, head);
	v->stage = st;
	v->stage_block = block;
	v->jit_prot = pp;
	v->jit_area = 1;
	insert(p, v);
	return 0;
fail:
	atomic_fetch_sub(&jit_units, 1);
	free(v);
	free(pp);
	free(head);
	if (block)
		jit_unit_free(block);
	return -NX2_ENOMEM;
}

/* The unit v is a piece of its reservation again. Lock held. */
static long jit_unit_unmap(struct nx2_proc *p, struct vma *v)
{
	if (nx2h_image_unmap(v->start, v->stage, JIT_UNIT))
		return -NX2_ENOMEM;
	atomic_fetch_sub(&jit_units, 1);
	jit_unit_free(v->stage_block);
	free(v->jit_prot);
	v->stage = v->stage_block = NULL;
	v->jit_prot = NULL;
	v->kind = RESV;
	v->prot = 0;
	struct vma *n = v->next;
	if (n && n->kind == RESV && n->jit_area && n->start == v->end && n->va_lo == v->end) {
		v->end = n->end;
		v->va_hi = n->va_hi;
		v->next = n->next;
		free(n);
	}
	for (struct vma *b = (struct vma *)p->vmas; b && b != v; b = b->next)
		if (b->next == v && b->kind == RESV && b->jit_area && b->end == v->start && b->va_hi == v->start) {
			b->end = v->end;
			b->va_hi = v->va_hi;
			b->next = v->next;
			free(v);
			break;
		}
	return 0;
}

/* mmap MAP_FIXED of anonymous memory: new contents and rights for units of a
 * code range. 1: this is no code range. Lock held. */
static long jit_area_mmap(struct nx2_proc *p, uint64_t addr, uint64_t len, int prot)
{
	if (addr % JIT_UNIT || len % JIT_UNIT)
		return 1;
	for (uint64_t a = addr; a < addr + len; a += JIT_UNIT) {
		struct vma *v = find(p, a);
		if (!v || a + JIT_UNIT > v->end || !(v->kind == RESV || (v->kind == WDATA_JIT && v->jit_area)) ||
		    (!v->jit_area && !(prot & L_PROT_EXEC)))
			return 1;
	}
	if ((prot & L_PROT_WRITE) && (prot & L_PROT_EXEC)) {
		NX2_LOGW(MEM, 3082, "pid %d: memory both writable and executable refused", p->pid);
		return -NX2_EACCES;
	}
	for (uint64_t a = addr; a < addr + len; a += JIT_UNIT) {
		struct vma *v = find(p, a);
		long r = v->kind == WDATA_JIT ? jit_unit_unmap(p, v) : 0;
		if (!r && prot)
			r = jit_unit_map(p, find(p, a), a, prot);
		if (r)
			return r;
	}
	return (long)addr;
}

/* The contents of a private file mapping: from the file, unless the file
 * is mapped shared somewhere - then that object holds the current data (a
 * compositor writes a keymap or a memfd through MAP_SHARED; the client
 * maps it MAP_PRIVATE). */
static long priv_read(int fd, char *dst, uint64_t len, uint64_t off)
{
	struct lkl_stat st;
	nx2_mm_settle(fd);
	if (!lkl_sys_fstat(fd, &st)) {
		nx2_mutex_lock(&sh_lock);
		struct shobj *o = shobjs;
		while (o && !(o->dev == st.st_dev && o->ino == st.st_ino))
			o = o->next;
		if (o) {
			uint64_t have = off < o->cap ? o->cap - off : 0, n = len < have ? len : have;
			memcpy(dst, (const char *)o->addr + off, n);
			if (n < len)
				memset(dst + n, 0, len - n);
			nx2_mutex_unlock(&sh_lock);
			return (long)n;
		}
		nx2_mutex_unlock(&sh_lock);
	}
	return nx2_lkl_pread_chunked(fd, dst, len, off);
}

/* The shared copy of [off, off + len) of the file, or NULL: map it privately */
static struct rofile *ro_get(struct nx2_proc *p, int fd, uint64_t off, uint64_t len)
{
	struct nx2_file_key key;
	char procp[40], dir[5];
	snprintf(procp, sizeof(procp), "/proc/self/fd/%d", fd);
	if (lkl_sys_readlink(procp, dir, sizeof(dir)) != sizeof(dir) || memcmp(dir, "/usr/", sizeof(dir)) ||
	    !nx2_file_key(fd, &key) || off >= key.size)
		return NULL;
	nx2_mutex_lock(&ro_lock);
	struct rofile *r = rofiles;
	while (r && (r->off != off || r->len != len || memcmp(&r->key, &key, sizeof(key))))
		r = r->next;
	if (r) {
		r->refs++;
		while (!r->state) {   /* another process is just reading it */
			nx2_mutex_unlock(&ro_lock);
			nx2h_sleep_ns(1000000);
			nx2_mutex_lock(&ro_lock);
		}
		/* A discarded block keeps its address in the process it belongs
		 * to, and the copy may lie just there. The same file mapped twice
		 * needs two addresses, too. */
		int usable = r->state > 0;
		for (struct vma *v = (struct vma *)p->vmas; v && usable; v = v->next)
			usable = v->start >= r->addr + len || v->end <= r->addr;
		if (!usable) {
			ro_drop(r);
			r = NULL;
		}
		nx2_mutex_unlock(&ro_lock);
		return r;
	}
	if ((r = calloc(1, sizeof(*r)))) {
		*r = (struct rofile){ .key = key, .off = off, .len = len, .refs = 1, .next = rofiles };
		rofiles = r;
	}
	nx2_mutex_unlock(&ro_lock);
	if (!r)
		return NULL;
	uint64_t want = key.size - off < len ? key.size - off : len;
	int ok = !nx2h_data_map_private(&r->addr, len, p->pid);
	if (ok && (priv_read(fd, (char *)r->addr, len, off) != (long)want ||
		   nx2h_data_protect(r->addr, len, NX2H_PROT_R))) {
		nx2h_data_unmap(r->addr, len);
		ok = 0;
	}
	nx2_mutex_lock(&ro_lock);
	r->state = ok ? 1 : -1;
	if (!ok) {
		ro_drop(r);
		r = NULL;
	}
	nx2_mutex_unlock(&ro_lock);
	return r;
}

/* MAP_FIXED on one or several contiguous private VMAs. Split the ends and
 * reclaim every required block before touching any bytes: a discarded block
 * can now belong to another process, even in the middle of the range. */
static long replace_data(struct nx2_proc *p, struct vma *first, uint64_t a, uint64_t len,
			 int prot, int anon, int fd, uint64_t off)
{
	uint64_t end = a + len, covered = a;
	struct vma *last = NULL;
	for (struct vma *q = first; covered < end; q = q->next) {
		if (!q || q->start > covered || q->end <= covered ||
		    (q->kind != NX2_VMA_ANON && q->kind != NX2_VMA_FILE && q->kind != NX2_VMA_STACK)) {
			NX2_LOGW(MEM, 3024, "pid %d: fixed mapping %#llx+%#llx over %s (kind %d, %#llx-%#llx, jit %d)", p->pid,
				 (unsigned long long)a, (unsigned long long)len, q ? "a non-data area" : "a hole",
				 q ? q->kind : -1, q ? (unsigned long long)q->start : 0ULL,
				 q ? (unsigned long long)q->end : 0ULL, q ? q->jit_area : 0);
			return -NX2_ENOMEM;
		}
		if (ro_own(p, q->hb))
			return -NX2_ENOMEM;
		last = q;
		covered = q->end;
	}
	if (split_data(p, last, end) || split_data(p, first, a))
		return -NX2_ENOMEM;
	if (first->start < a)
		first = first->next;
	for (struct vma *q = first; q && q->start < end; q = q->next)
		if (views_keep(p, q))
			return -NX2_ENOMEM;

	int discard = anon && !prot;
	if (!discard) {
		for (struct vma *q = first; q && q->start < end; q = q->next)
			if (hb_reclaim(q->hb))
				return -NX2_ENOMEM;
		if (nx2h_data_protect(a, len, NX2H_PROT_R | NX2H_PROT_W))
			return -NX2_ENOMEM;
		memset((void *)a, 0, len);
		if (!anon)
			priv_read(fd, (char *)a, len, off);
		if (hprot(prot) != (NX2H_PROT_R | NX2H_PROT_W) && nx2h_data_protect(a, len, hprot(prot)))
			return -NX2_ENOMEM;
	}
	for (struct vma *q = first; q && q->start < end; q = q->next) {
		/* Avoid clearing and protecting a whole block just to give it
		 * back. Reclaim always supplies fresh zero pages. */
		if (discard && !p->borrowed_by && q->kind == NX2_VMA_ANON && q->hb &&
		    !q->hb->hold.len && q->hb->len >= (1ULL << 20) &&
		    a <= q->hb->addr && end >= q->hb->addr + q->hb->len)
			nx2h_data_discard(&q->hb->hold, q->hb->addr, q->hb->len, p->pid);
		if (discard && !(q->hb && q->hb->hold.len)) {
			/* A partial discard stays backed. Zero even if the previous
			 * mapping was mprotected NONE (which preserves contents). */
			uint64_t bytes = q->end - q->start;
			if (!q->discarded) {
				if (!(q->prot & L_PROT_WRITE) && nx2h_data_protect(q->start, bytes, NX2H_PROT_R | NX2H_PROT_W))
					return -NX2_ENOMEM;
				memset((void *)q->start, 0, bytes);
				if (nx2h_data_protect(q->start, bytes, 0))
					return -NX2_ENOMEM;
			}
		}
		q->prot = prot;
		q->discarded = discard;
		if (q->kind != NX2_VMA_STACK)
			q->kind = anon ? NX2_VMA_ANON : NX2_VMA_FILE;
	}
	for (struct vma *q = first; q && q->start < end; q = q->next) {
		while (q->next && q->next->start == q->end && q->next->start < end &&
		       q->kind == q->next->kind && q->hb == q->next->hb &&
		       q->born_seq == q->next->born_seq) {   /* parts of one area again */
			struct vma *n = q->next;
			q->end = n->end;
			q->va_hi = n->va_hi;
			q->next = n->next;
			if (q->hb)
				q->hb->refs--;
			free(n);
		}
		if (discard)
			hb_discard(p, q->hb);
	}
	return (long)a;
}

long nx2_mm_mmap(struct nx2_proc *p, uint64_t addr, uint64_t len, int prot, int flags, int fd, uint64_t off)
{
	if (!len || len > UINT64_MAX - (PAGE - 1) || (off & (PAGE - 1)) || (addr & (PAGE - 1)))
		return -NX2_EINVAL;
	len = UP(len, PAGE);
	int fixed = flags & (L_MAP_FIXED | L_MAP_FIXED_NOREPLACE);
	int anon = flags & L_MAP_ANONYMOUS;
	if (fixed && addr > UINT64_MAX - len)
		return -NX2_EINVAL;
	long ret;
	nx2_mutex_lock(plock(p));

	/* ---- a file as code that others can write to ----
	 * Programs that make code at run time and may not have memory for both
	 * try this next: one mapping to write to, one to run (libffi, orc). The
	 * second would hold the bytes and could not run. Told so, they go on
	 * without; told that it worked, they end with the first call. */
	if ((flags & L_MAP_SHARED) && !anon && (prot & L_PROT_EXEC)) {
		NX2_LOGW(MEM, 3021, "executable shared file memory refused (JIT): %llu KiB", (unsigned long long)(len >> 10));
		ret = -NX2_EACCES;
		goto out;
	}

	/* ---- MAP_SHARED (not at a fixed address): the one shared object ---- */
	if ((flags & L_MAP_SHARED) && !fixed && !(prot & L_PROT_EXEC)) {
		/* KMS buffers (/dev/dri, major 226): the kernel's own memory, which
		 * the display scans out (nx2drm, syscall nx2_dev_map).
		 * Also refuse fake shobj copies of kernel dma-buf FDs.
		 * dma-buf has no LKL get_unmapped_area, so returning -EINVAL lets Mesa
		 * llvmpipe fall back cleanly to kms_swrast PRIME->MAP_DUMB on /dev/dri/card0. */
		struct lkl_stat dst;
		if (!anon && !lkl_sys_fstat(fd, &dst)) {
			if ((dst.st_mode & 0170000) == 0020000 && ((dst.st_rdev >> 8) & 0xfff) == 226) {
				long dm[6] = { fd, (long)len, (long)(off >> 12), 0, 0, 0 };
				long k = lkl_syscall(251 /* nx2_dev_map */, dm);
				if (k < 0 && k > -4096) {
					NX2_LOGW(MEM, 3042, "device mapping of %llu KiB at offset %#llx: %ld", (unsigned long long)(len >> 10),
						 (unsigned long long)off, k);
					ret = k;
					goto out;
				}
				struct vma *dv = new_vma((uint64_t)k, (uint64_t)k + len, NX2_VMA_SHARED, prot);
				if (!dv) {
					ret = -NX2_ENOMEM;
					goto out;
				}
				dv->sh = NULL;   /* kernel memory: nothing to release */
				insert(p, dv);
				ret = k;
				goto out;
			}
			/* LKL exports /dmabuf:<name>, not just anonymous inodes.
			 * Identify the backing filesystem independent of /proc and of
			 * names such as KWin's memfd:kwin-dmabuf-feedback-table. */
			struct lkl_statfs fs;
			if (!lkl_sys_fstatfs(fd, &fs) && fs.f_type == 0x444d4142 /* DMA_BUF_MAGIC */) {
				ret = -NX2_EINVAL;
				goto out;
			}
			/* eventfd, timerfd, perf ...: no file, but memory of the kernel
			 * if anything. All of them share one inode number, too. */
			if (!(dst.st_mode & 0170000)) {
				ret = -NX2_ENODEV;
				goto out;
			}
		}
		struct shobj *o = sh_get(anon ? -1 : fd, anon ? 0 : off, len);
		if (!o) {
			ret = -NX2_ENOMEM;
			goto out;
		}
		uint64_t a = o->addr + (anon ? 0 : off);
		struct vma *nv = new_vma(a, a + len, NX2_VMA_SHARED, prot);
		if (!nv) {
			sh_put(o);
			ret = -NX2_ENOMEM;
			goto out;
		}
		nv->sh = o;
		nv->sh_fd = anon ? -1 : fd;
		if (prot & L_PROT_WRITE) {
			nv->sh_rw = 1;
			nx2_mutex_lock(&sh_lock);
			o->rw_refs++;
			o->unsaved = 1;
			nx2_mutex_unlock(&sh_lock);
		}
		insert(p, nv);
		ret = (long)a;
		goto out;
	}

	/* ---- an ELF object mapped by ld.so ---- */
	if (!anon && !(flags & L_MAP_SHARED)) {
		struct vma *r = fixed ? find(p, addr) : NULL;
		/* ld.so maps the remaining segments of an image already loaded.
		 * Avoid reparsing its ELF header on every MAP_FIXED. */
		if (r && r->kind == NX2_VMA_IMAGE && len <= r->end - addr) {
			ret = r->img->shared && prot != L_PROT_READ ? -NX2_EACCES : (long)addr;
			goto out;
		}
		int first_prot;
		uint64_t span;
		if (elf_first_segment(fd, off, &first_prot, &span) && first_prot == prot && len >= span) {
			if (fixed && (!r || r->kind != RESV || addr + span > r->end)) {
				NX2_LOGW(MEM, 3020, "ELF object at fixed %#llx outside a reservation", (unsigned long long)addr);
				ret = -NX2_ENOMEM;
				goto out;
			}
			ret = map_image(p, fd, fixed ? addr : 0, r);
			goto out;
		}
	}
	if (anon && fixed && p->jit_area && (ret = jit_area_mmap(p, addr, len, prot)) != 1)
		goto out;
	if ((prot & L_PROT_EXEC) && anon) {
		NX2_LOGW(MEM, 3021, "executable anonymous memory refused (JIT): %llu KiB", (unsigned long long)(len >> 10));
		ret = -NX2_EACCES;
		goto out;
	}

	/* ---- anonymous zero pages over part of an image (ld.so's bss) ---- */
	struct vma *at = fixed ? find(p, addr) : NULL;
	if (at && at->kind == NX2_VMA_IMAGE) {
		if (len > at->end - addr || at->img->shared) {
			ret = -NX2_EACCES;
			goto out;
		}
		if (prot & L_PROT_WRITE) {
			uint64_t off = addr - at->img->map_base;
			int writable = 0;
			for (int i = 0; i < at->img->nranges; i++) {
				struct nx2h_range range = at->img->ranges[i];
				if ((range.prot & NX2H_PROT_W) && off >= range.offset &&
				    off + len <= range.offset + range.size)
					writable = 1;
			}
			if (!writable) {
				ret = -NX2_EACCES;
				goto out;
			}
			memset((void *)addr, 0, len);
		}
		ret = (long)addr;
		goto out;
	}

	/* ---- inside reservations: RESV and its committed pieces (WDATA) ----
	 * The range may cross several pieces: mozjemalloc (Firefox 162,
	 * LibreWolf) reserves chunks PROT_NONE and commits (PROT_READ|WRITE) and
	 * decommits (PROT_NONE) them with MAP_FIXED, 2 MiB at a time over 1 MiB
	 * pieces. Reserved parts are committed; committed parts get fresh zero
	 * pages in place, or are given back (wdata_unuse). */
	if (at && (at->kind == RESV || at->kind == WDATA)) {
		uint64_t end = addr + len, c = addr;
		for (struct vma *q = at; c < end; q = q->next) {
			if (!q || q->start > c || (q->kind != RESV && q->kind != WDATA) || q->jit_area) {
				ret = -NX2_ENOMEM;
				goto out;
			}
			c = q->end;
		}
		for (c = addr; c < end;) {
			struct vma *q = find(p, c);
			uint64_t piece_end = q->end < end ? q->end : end;
			if (q->kind == RESV) {
				if (prot && (ret = resv_commit(p, q, c, piece_end - c)))
					goto out;
			} else if (prot) {
				wdata_use(q, c, piece_end, 1);
			} else {
				wdata_unuse(p, q, c, piece_end, 0);
			}
			c = piece_end;
		}
		if (!prot)
			wdata_sweep(p);
		if (!anon && prot) {
			long r = nx2_lkl_pread_chunked(fd, (char *)addr, len, off);
			if (r < 0) {
				ret = r;
				goto out;
			}
		}
		ret = (long)addr;
		goto out;
	}

	/* ---- a new reservation (anonymous PROT_NONE) ---- */
	if (anon && prot == 0 && !fixed) {
		/* AArch64 ld.so over-reserves to meet ELF p_align. Small
		 * images only use a post-island (branch reach > 8 MiB).
		 * Keep the original alignment for large arenas. */
		int small = len <= (8ULL << 20), huge = len >= NX2_VA_HUGE;   /* no library lies there: no slack */
		uint64_t before = small || huge ? 0 : SLACK;
		uint64_t total = before + len + (huge ? 0 : SLACK);
		if (total < len || !len) {
			ret = -NX2_ENOMEM;
			goto out;
		}
		uint64_t a = nx2_va_alloc(NX2_VA_IMAGE, total, small ? 65536 : TWO_MB, before);
		if (!a) {
			ret = -NX2_ENOMEM;
			goto out;
		}
		struct vma *v = new_vma(a + before, a + before + len, RESV, 0);
		if (!v) {
			nx2_va_free(NX2_VA_IMAGE, a, total);
			ret = -NX2_ENOMEM;
			goto out;
		}
		v->va_lo = a;
		v->va_hi = a + total;
		insert(p, v);
		ret = (long)(a + before);
		goto out;
	}

	/* ---- W^X JIT slab in IMAGE_WINDOW (LLVMpipe / opt-in JIT) ----
	 * and for whoever wants memory beside a library: that is LuaJIT (mpv,
	 * Luanti). Its code has to be within 62 MiB of the library's, and it is
	 * writable or executable, never both. */
	uint64_t beside = addr && nx2_va_window_of(addr) == NX2_VA_IMAGE ? DOWN(addr, PAGE) : 0;
	if ((p->jit_ok || beside) && anon && !fixed && prot == (L_PROT_READ | L_PROT_WRITE) &&
	    len <= NX2_JIT_MAX_ALLOC && p->jit_maps < NX2_JIT_MAX_MAPS) {
		uint64_t ja = jit_alloc_vma(p, len, beside);
		if (ja) {
			ret = (long)ja;
			goto out;
		}
	}

	/* ---- data window ---- */
	uint64_t a = addr;
	if (fixed) {
		if (nx2_va_window_of(a) != NX2_VA_DATA && !(anywhere() && find(p, a))) {
			NX2_LOGW(MEM, 3022, "fixed mapping outside the guest windows: %#llx", (unsigned long long)a);
			ret = -NX2_ENOMEM;
			goto out;
		}
		struct vma *v = find(p, a);
		if (v && (flags & L_MAP_FIXED_NOREPLACE)) {
			ret = -NX2_EEXIST;
			goto out;
		}
		if (v) {
			ret = replace_data(p, v, a, len, prot, anon, fd, off);
			goto out;
		}
		if (anywhere() || nx2_va_claim(NX2_VA_DATA, a, len)) {
			NX2_LOGW(MEM, 3023, "fixed mapping over foreign pages at %#llx", (unsigned long long)a);
			ret = -NX2_ENOMEM;
			goto out;
		}
	} else if (anywhere()) {
		/* the host chooses: one block of its own */
		struct hblock *hb = calloc(1, sizeof(*hb));
		uint64_t at = 0;
		if (hb && !anon && prot == L_PROT_READ && !(flags & L_MAP_SHARED) && len >= ROFILE_MIN)
			hb->ro = ro_get(p, fd, off, len);
		if (hb && hb->ro) {
			at = hb->ro->addr;
		} else if (!hb || nx2h_data_map_private(&at, len, p->pid)) {
			free(hb);
			ret = -NX2_ENOMEM;
			goto out;
		}
		hb->addr = at;
		hb->len = len;
		hb->refs = 1;
		a = at;
		if (!anon && !hb->ro && priv_read(fd, (char *)a, len, off) < 0) {
			hb_put(hb);
			ret = -NX2_EIO;
			goto out;
		}
		if (!hb->ro && hprot(prot) != (NX2H_PROT_R | NX2H_PROT_W) && nx2h_data_protect(a, len, hprot(prot))) {
			hb_put(hb);
			ret = -NX2_ENOMEM;
			goto out;
		}
		struct vma *nv = new_vma(a, a + len, anon ? NX2_VMA_ANON : NX2_VMA_FILE, prot);
		if (!nv) {
			hb_put(hb);
			ret = -NX2_ENOMEM;
			goto out;
		}
		nv->hb = hb;
		insert(p, nv);
		ret = (long)a;
		goto out;
	} else {
		a = nx2_va_alloc(NX2_VA_DATA, len, len >= TWO_MB ? TWO_MB : PAGE, 0);
		if (!a) {
			ret = -NX2_ENOMEM;
			goto out;
		}
	}
	if ((ret = commit_data(a, len, L_PROT_READ | L_PROT_WRITE))) {
		nx2_va_free(NX2_VA_DATA, a, len);
		goto out;
	}
	if (!anon) {
		long r = priv_read(fd, (char *)a, len, off);
		if (r < 0) {
			nx2h_data_unmap(a, len);
			nx2_va_free(NX2_VA_DATA, a, len);
			ret = r;
			goto out;
		}
	}
	if (hprot(prot) != (NX2H_PROT_R | NX2H_PROT_W) && nx2h_data_protect(a, len, hprot(prot))) {
		nx2h_data_unmap(a, len);
		nx2_va_free(NX2_VA_DATA, a, len);
		ret = -NX2_ENOMEM;
		goto out;
	}
	struct vma *nv = new_vma(a, a + len, anon ? NX2_VMA_ANON : NX2_VMA_FILE, prot);
	if (!nv) {
		nx2h_data_unmap(a, len);
		nx2_va_free(NX2_VA_DATA, a, len);
		ret = -NX2_ENOMEM;
		goto out;
	}
	insert(p, nv);
	if (flags & L_MAP_SHARED)
		NX2_LOGD(MEM, 3024, "MAP_SHARED handled as private (%llu KiB)", (unsigned long long)(len >> 10));
	ret = (long)a;
out:
	if (ret == -NX2_ENOMEM && fixed) {
		struct vma *w = find(p, addr);
		NX2_LOGW(MEM, 3025, "pid %d: mmap fixed %#llx+%#llx prot %d flags %#x: no memory (%s kind %d %#llx-%#llx jit %d)",
			 p->pid, (unsigned long long)addr, (unsigned long long)len, prot, flags, w ? "in" : "outside any area",
			 w ? w->kind : -1, w ? (unsigned long long)w->start : 0ULL, w ? (unsigned long long)w->end : 0ULL,
			 w ? w->jit_area : 0);
	}
	nx2_mutex_unlock(plock(p));
	return ret;
}

static uint64_t sh_mem(uint64_t cap)
{
	uint64_t at = 0;
	if (anywhere())
		return nx2h_data_map(&at, cap) ? 0 : at;
	at = nx2_va_alloc(NX2_VA_DATA, cap, TWO_MB, 0);
	if (at && commit_data(at, cap, L_PROT_READ | L_PROT_WRITE)) {
		nx2_va_free(NX2_VA_DATA, at, cap);
		at = 0;
	}
	return at;
}

/* ---- contents that could not be written back ----
 * A program fills a memfd through a mapping, sends the descriptor to another
 * one, closes its own and unmaps last (glycin, which loads the pictures of
 * GTK programs). Then no descriptor is left to write through, and a memfd has
 * no name. On Linux the pages belong to the file anyway; here they were lost
 * until 0.5.5, and the picture was black unless the receiver was faster.
 * Such an object now stays without a mapping, a stray, until somebody comes
 * with a descriptor of that file (sh_get, nx2_mm_settle). If nobody does, the
 * file is gone as well: the oldest go when there are too many or after a while. */
#define STRAY_BYTES (64ULL << 20)
#define STRAY_NS 20000000000ULL
int nx2_mm_strays;                   /* how many (sh_lock; read without it to save a look) */

static void sh_unlink(struct shobj *o)   /* sh_lock held */
{
	for (struct shobj **q = &shobjs; *q; q = &(*q)->next)
		if (*q == o) {
			*q = o->next;
			break;
		}
	if (o->stray_since)
		__atomic_store_n(&nx2_mm_strays, nx2_mm_strays - 1, __ATOMIC_RELEASE);
	o->stray_since = 0;
}

static void sh_free(struct shobj *o)     /* unlinked; no lock */
{
	nx2h_data_unmap(o->addr, o->cap);
	if (!anywhere())
		nx2_va_free(NX2_VA_DATA, o->addr, o->cap);
	free(o->path);
	free(o);
}

/* takes the strays that have to go out of the list: a chain for sh_free. sh_lock held */
static struct shobj *sh_expired(uint64_t now)
{
	struct shobj *gone = NULL;
	for (;;) {
		struct shobj *old = NULL;
		uint64_t bytes = 0;
		for (struct shobj *o = shobjs; o; o = o->next)
			if (o->stray_since) {
				bytes += o->cap;
				if (!old || o->stray_since < old->stray_since)
					old = o;
			}
		if (!old || (bytes <= STRAY_BYTES && now - old->stray_since < STRAY_NS))
			return gone;
		sh_unlink(old);
		old->next = gone;
		gone = old;
	}
}

static void sh_free_all(struct shobj *gone)
{
	while (gone) {
		struct shobj *o = gone;
		gone = o->next;
		sh_free(o);
	}
}

/* no program is left that could come for one */
void nx2_mm_forget_strays(void)
{
	nx2_mutex_lock(&sh_lock);
	struct shobj *gone = sh_expired(UINT64_MAX);
	nx2_mutex_unlock(&sh_lock);
	sh_free_all(gone);
}

static void sh_put(struct shobj *o)
{
	struct shobj *gone = NULL;
	nx2_mutex_lock(&sh_lock);
	if (--o->refs > 0 || o->sysv == 1) {
		nx2_mutex_unlock(&sh_lock);
		return;
	}
	if (o->unsaved && (o->dev || o->ino) && !o->sysv) {
		o->stray_since = nx2h_monotonic_ns() | 1;
		__atomic_store_n(&nx2_mm_strays, nx2_mm_strays + 1, __ATOMIC_RELEASE);
		gone = sh_expired(o->stray_since);
	} else {
		sh_unlink(o);
		o->next = NULL;
		gone = o;
	}
	nx2_mutex_unlock(&sh_lock);
	sh_free_all(gone);
}

/* A mapping outlives its descriptor: most programs close that right after
 * mmap(). The file is then written back by its name. */
static char *sh_path(int fd)
{
	char link[32], name[1024];
	snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
	long n = lkl_sys_readlinkat(LKL_AT_FDCWD, link, name, sizeof(name) - 1);
	if (n <= 0 || n >= (long)sizeof(name) - 1 || name[0] != '/')
		return NULL;
	name[n] = 0;
	return strdup(name);
}

/* The kernel does not know about the mapping: once the file is deleted, its
 * inode number may belong to a new one, even at the same name. */
static uint64_t sh_born(int fd)
{
	struct lkl_statx sx;
	if (lkl_sys_statx(fd, "", LKL_AT_EMPTY_PATH, LKL_STATX_BTIME, &sx) || !(sx.stx_mask & LKL_STATX_BTIME))
		return 0;
	return (uint64_t)sx.stx_btime.tv_sec * 1000000000ULL + sx.stx_btime.tv_nsec;
}

/* the object for fd (in the calling task's table; fd < 0: anonymous) with
 * at least off+len bytes; a reference is taken */
static struct shobj *sh_get(int fd, uint64_t off, uint64_t len)
{
	if (!len || len > UINT64_MAX - (PAGE - 1) || off > UINT64_MAX - (PAGE - 1) - len)
		return NULL;
	uint64_t need = UP(off + len, PAGE), dev = 0, ino = 0, size = 0;
	int named = 0;               /* not a memfd or an unlinked file */
	if (fd >= 0) {
		struct lkl_stat st;
		if (lkl_sys_fstat(fd, &st))
			return NULL;
		dev = st.st_dev;
		ino = st.st_ino;
		size = (uint64_t)st.st_size;
		named = st.st_nlink > 0;
		if (size > UINT64_MAX - (PAGE - 1))
			return NULL;
	}
	nx2_mutex_lock(&sh_lock);
	struct shobj *o = NULL;
	if (fd >= 0)
		for (o = shobjs; o && !(o->dev == dev && o->ino == ino); o = o->next)
			;
	struct shobj *stray = o && o->stray_since ? o : NULL;
	if (stray) {   /* found its file again, unless that number belongs to a new one */
		sh_unlink(stray);
		if (stray->born && sh_born(fd) != stray->born) {
			o = NULL;
		} else if (need <= stray->cap) {
			stray->next = shobjs;
			shobjs = stray;
			stray = NULL;
		}
	}
	if (o && need <= o->cap) {
		o->refs++;
		nx2_mutex_unlock(&sh_lock);
		return o;
	}
	uint64_t want = need > size ? need : UP(size, PAGE);
	uint64_t cap = nx2_sh_capacity(want, fd < 0);
	struct shobj *n = calloc(1, sizeof(*n));
	uint64_t a = n ? sh_mem(cap) : 0;
	if (!a && n && cap > want) {
		cap = want;
		a = sh_mem(cap);
		if (a)
			NX2_LOGI(MEM, 3046, "shared mapping without growth reserve: %llu KiB",
				 (unsigned long long)(cap >> 10));
	}
	if (!a) {
		free(n);
		nx2_mutex_unlock(&sh_lock);
		if (stray)
			sh_free(stray);
		struct nx2h_stats st;
		nx2h_stats(&st);
		NX2_LOGW(MEM, 3040, "shared mapping of %llu KiB: no memory, need=%llu file=%llu free=%llu KiB maps=%llu",
			 (unsigned long long)(cap >> 10), (unsigned long long)(need >> 10),
			 (unsigned long long)(size >> 10), (unsigned long long)(st.mem_free >> 10),
			 (unsigned long long)st.data_maps);
		return NULL;
	}
	n->dev = dev;
	n->ino = ino;
	n->addr = a;
	n->cap = cap;
	n->refs = 1;
	n->path = named ? sh_path(fd) : NULL;
	n->born = fd >= 0 ? sh_born(fd) : 0;
	memset((void *)a, 0, cap);
	if (o) {
		/* grew beyond its room: the contents move; mappings made before
		 * keep the old copy (the compositor maps again on a pool resize) */
		memcpy((void *)a, (void *)o->addr, o->cap);
		o->dev = o->ino = 0;
		n->unsaved = stray != NULL;
		NX2_LOGW(MEM, 3041, "shared object of inode %llu moved: %llu -> %llu KiB", (unsigned long long)ino,
			 (unsigned long long)(o->cap >> 10), (unsigned long long)(cap >> 10));
	} else if (fd >= 0 && size) {
		nx2_lkl_pread_chunked(fd, (char *)a, size < cap ? size : cap, 0);
	}
	n->next = shobjs;
	shobjs = n;
	nx2_mutex_unlock(&sh_lock);
	if (stray)
		sh_free(stray);
	return n;
}

void *nx2_shared_get(int lkl_fd, uint64_t len)
{
	struct shobj *o = sh_get(lkl_fd, 0, len);
	return o ? (void *)o->addr : NULL;
}

void nx2_shared_put(void *addr)
{
	nx2_mutex_lock(&sh_lock);
	struct shobj *o = shobjs;
	while (o && o->addr != (uint64_t)addr)
		o = o->next;
	nx2_mutex_unlock(&sh_lock);
	if (o)
		sh_put(o);
}

/* Writes all of the object through fd if fd is a writable descriptor of its
 * file. 1: written, 0: not this file or not writable, -1: write failed. */
static int sh_write_fd(struct shobj *o, int fd)
{
	struct lkl_stat st;
	if (fd < 0 || lkl_sys_fstat(fd, &st) || st.st_dev != o->dev || st.st_ino != o->ino ||
	    (o->born && sh_born(fd) != o->born))
		return 0;
	/* O_RDONLY descriptors of the same inode exist (Firefox reopens its
	 * memfd through /proc/self/fd read-only before sealing): skip them */
	long fl = lkl_sys_fcntl(fd, LKL_F_GETFL, 0);
	if (fl < 0 || (fl & 3) == 0 /* O_RDONLY */)
		return 0;
	uint64_t n = (uint64_t)st.st_size < o->cap ? (uint64_t)st.st_size : o->cap, done = 0;
	int interrupted = 0;
	while (done < n) {
		long w = lkl_sys_pwrite64(fd, (const char *)o->addr + done, n - done, (long)done);
		/* No return to guest signal delivery during exit. A pending
		 * SIGKILL can interrupt every retry while we own the mm lock. */
		if (w == -LKL_EINTR && ++interrupted < 4)
			continue;
		if (w == -LKL_EINTR)
			NX2_LOGW(MEM, 3047, "interrupted shared writeback, fd=%d", fd);
		interrupted = 0;
		if (w <= 0) {
			NX2_LOGD(MEM, 3045, "shared object of inode %llu: write back through fd %d failed (%ld)",
				 (unsigned long long)o->ino, fd, w);
			return -1;
		}
		done += (uint64_t)w;
	}
	NX2_LOGD(MEM, 3043, "shared object of inode %llu: %llu bytes written back through fd %d",
		 (unsigned long long)o->ino, (unsigned long long)n, fd);
	return 1;
}

/* No descriptor is left. sh_write_fd makes sure that the name still means
 * the same file. Closing one also ends the task's POSIX locks on the file,
 * so this comes last: whoever holds a write lock has a descriptor. */
static int sh_write_path(struct shobj *o)
{
	int fd = o->path ? (int)lkl_sys_open(o->path, LKL_O_RDWR | LKL_O_NONBLOCK | LKL_O_NOFOLLOW | LKL_O_NOCTTY |
					     LKL_O_CLOEXEC, 0) : -1;
	if (fd < 0)
		return 0;
	int r = sh_write_fd(o, fd);
	lkl_sys_close(fd);
	return r;
}

/* writes a file-backed shared object back to its file: through a writable
 * descriptor of the calling task that refers to the same file (map, fill,
 * unmap, then seal or send), else by its name. hint: the descriptor the
 * mapping was made through, tried first. Until 0.6.4 the scan stopped at
 * the first descriptor of the inode even when that was a read-only one
 * (pwrite: EBADF): Firefox's shared string map then read back zeros and
 * ended in MOZ_RELEASE_ASSERT(mMagic == kSharedStringMapMagic).
 * 0: the file does not have the contents yet. */
static int sh_writeback(struct shobj *o, int hint)
{
	if (!o || (!o->dev && !o->ino) || o->sysv)
		return 1;
	if (sh_write_fd(o, hint) > 0)
		return 1;
	/* Shared mappings often outlive the fd (Wayland, PipeWire). Do not
	 * probe 1280 mostly closed descriptors per mapping while draining
	 * a desktop. /proc also finds sparse high-numbered duplicates. */
	long dir = lkl_sys_open("/proc/self/fd", LKL_O_RDONLY | LKL_O_DIRECTORY | LKL_O_CLOEXEC, 0);
	if (dir >= 0) {
		uint64_t buf[256];
		long n;
		int written = 0;
		while (!written && (n = lkl_sys_getdents64(dir, (void *)buf, sizeof(buf))) > 0) {
			for (long at = 0; at < n;) {
				struct lkl_linux_dirent64 *d = (void *)((char *)buf + at);
				at += d->d_reclen;
				if (d->d_name[0] == '.')
					continue;
				int fd = atoi(d->d_name);
				if (fd != dir && fd != hint && sh_write_fd(o, fd) > 0) {
					written = 1;
					break;
				}
			}
		}
		lkl_sys_close(dir);
		if (written)
			return 1;
		if (n == 0)
			goto by_name;
	}
	int misses = 0;
	for (int fd = 0; fd < 65536 && misses < 256; fd++) {
		if (fd == hint)
			continue;
		struct lkl_stat st;
		if (lkl_sys_fstat(fd, &st)) {
			/* past 1024: stop after a long run of unused numbers */
			if (fd >= 1024)
				misses++;
			continue;
		}
		misses = 0;
		if (sh_write_fd(o, fd) > 0)
			return 1;
	}
by_name:
	if (sh_write_path(o) > 0)
		return 1;
	NX2_LOGD(MEM, 3044, "shared object of inode %llu: no writable descriptor and no name, contents not written back",
		 (unsigned long long)o->ino);
	return 0;
}

/* ---- shared memory of System V: shmget, shmat, shmdt, shmctl ----
 * The kernel keeps the numbers, sizes and rights, but it cannot map a segment
 * for a program. The memory is one of our objects, found by the number (which
 * the kernel never gives out twice). Audacity looks this way for a copy of
 * itself, and crashed at the refusal, which it does not expect. */
#define SYSV_DEV UINT64_MAX
#define SYS_SHMCTL 195
struct sysv_ds { uint8_t perm[48]; uint64_t size, atime, dtime, ctime; int32_t cpid, lpid; uint64_t attached, unused[2]; };

static long shm_stat(int id, struct sysv_ds *ds)
{
	long a[6] = { id, 2 /* IPC_STAT */, (long)ds, 0, 0, 0 };
	memset(ds, 0, sizeof(*ds));
	return lkl_syscall(SYS_SHMCTL, a);
}

static struct shobj *shm_find(int id)   /* sh_lock held */
{
	struct shobj *o = shobjs;
	while (o && !(o->sysv && o->ino == (uint64_t)(uint32_t)id))
		o = o->next;
	return o;
}

long nx2_mm_shmat(struct nx2_proc *p, int id, uint64_t addr, int flags)
{
	struct sysv_ds ds;
	long r = shm_stat(id, &ds);
	if (r < 0)
		return r;
	if (addr || !ds.size)
		return -NX2_EINVAL;   /* at an address of its choice: nobody does that */
	uint64_t len = UP(ds.size, PAGE);
	nx2_mutex_lock(plock(p));
	nx2_mutex_lock(&sh_lock);
	struct shobj *o = shm_find(id);
	if (o) {
		o->refs++;
	} else if ((o = calloc(1, sizeof(*o)))) {
		o->addr = sh_mem(len);
		if (!o->addr) {
			free(o);
			o = NULL;
		} else {
			memset((void *)o->addr, 0, len);
			*o = (struct shobj){ .dev = SYSV_DEV, .ino = (uint32_t)id, .addr = o->addr, .cap = len, .refs = 1,
					     .sysv = 1, .next = shobjs };
			shobjs = o;
		}
	}
	nx2_mutex_unlock(&sh_lock);
	struct vma *v = o ? new_vma(o->addr, o->addr + len, NX2_VMA_SHARED,
				    flags & 010000 /* SHM_RDONLY */ ? L_PROT_READ : L_PROT_READ | L_PROT_WRITE) : NULL;
	if (v) {
		v->sh = o;
		v->sh_fd = -1;
		insert(p, v);
	} else if (o) {
		sh_put(o);
	}
	nx2_mutex_unlock(plock(p));
	return v ? (long)o->addr : -NX2_ENOMEM;
}

long nx2_mm_shmdt(struct nx2_proc *p, uint64_t addr)
{
	uint64_t len = 0;
	nx2_mutex_lock(plock(p));
	for (struct vma *v = (struct vma *)p->vmas; v && !len; v = v->next)
		if (v->start == addr && v->kind == NX2_VMA_SHARED && v->sh && v->sh->sysv)
			len = v->end - v->start;
	nx2_mutex_unlock(plock(p));
	return len ? nx2_mm_munmap(p, addr, len) : -NX2_EINVAL;
}

/* after the kernel's part: how many have it attached, and its end */
long nx2_mm_shmctl(int id, int cmd, void *buf)
{
	long a[6] = { id, cmd, (long)buf, 0, 0, 0 };
	long r = lkl_syscall(SYS_SHMCTL, a);
	if (r < 0 || (cmd != 0 /* IPC_RMID */ && cmd != 2 /* IPC_STAT */))
		return r;
	struct shobj *gone = NULL;
	nx2_mutex_lock(&sh_lock);
	struct shobj *o = shm_find(id);
	if (cmd == 2) {
		((struct sysv_ds *)buf)->attached = o ? (uint64_t)o->refs : 0;
	} else if (o) {
		o->sysv = 2;
		if (!o->refs) {
			sh_unlink(o);
			gone = o;
		}
	}
	nx2_mutex_unlock(&sh_lock);
	if (gone)
		sh_free(gone);
	return r;
}

/* fd is about to be read by the kernel, which knows nothing of a stray: if
 * there is one for this file, its contents go there first. */
void nx2_mm_settle(int fd)
{
	struct lkl_stat st;
	if (!__atomic_load_n(&nx2_mm_strays, __ATOMIC_ACQUIRE) || fd < 0 || lkl_sys_fstat(fd, &st))
		return;
	nx2_mutex_lock(&sh_lock);
	struct shobj *o = shobjs;
	while (o && !(o->stray_since && o->dev == st.st_dev && o->ino == st.st_ino))
		o = o->next;
	uint64_t since = o ? o->stray_since : 0;
	if (o) {   /* ours while it is written; back in the list as it was if that fails */
		o->stray_since = 0;
		__atomic_store_n(&nx2_mm_strays, nx2_mm_strays - 1, __ATOMIC_RELEASE);
		o->refs = 1;
	}
	nx2_mutex_unlock(&sh_lock);
	if (!o)
		return;
	int done = sh_write_fd(o, fd);
	if (done <= 0) {   /* this descriptor is read-only; the file is not, unless it was sealed */
		char link[32];
		snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
		int w = (int)lkl_sys_open(link, LKL_O_RDWR | LKL_O_CLOEXEC, 0);
		if (w >= 0) {
			done = sh_write_fd(o, w);
			lkl_sys_close(w);
		}
	}
	nx2_mutex_lock(&sh_lock);
	if (done > 0) {
		o->unsaved = 0;
	} else if (o->refs == 1) {
		o->refs = 0;
		o->stray_since = since;
		__atomic_store_n(&nx2_mm_strays, nx2_mm_strays + 1, __ATOMIC_RELEASE);
		o = NULL;
	}
	nx2_mutex_unlock(&sh_lock);
	if (o)
		sh_put(o);
}

long nx2_mm_msync(struct nx2_proc *p, uint64_t addr, uint64_t len)
{
	nx2_mutex_lock(plock(p));
	for (struct vma *v = (struct vma *)p->vmas; v; v = v->next)
		if (v->kind == NX2_VMA_SHARED && v->sh && v->start < addr + len && v->end > addr)
			sh_writeback(v->sh, v->sh_fd);
	nx2_mutex_unlock(plock(p));
	return 0;
}

static void drop_vma(struct nx2_proc *p, struct vma *v)
{
	switch (v->kind) {
	case NX2_VMA_SHARED:
		if (v->sh) {   /* NULL: a device buffer of the kernel */
			/* the last writable mapping goes: the file keeps the data, also
			 * while read-only mappings of it stay (decided under sh_lock;
			 * written while our reference keeps the object alive). The last
			 * mapping of all tries again if that failed, and only then: the
			 * file may have been changed by write() since. */
			int due = 0;
			nx2_mutex_lock(&sh_lock);
			if (v->sh_rw)
				due = --v->sh->rw_refs == 0;
			due |= v->sh->refs == 1 && v->sh->unsaved;
			if (due)
				v->sh->unsaved = 0;
			nx2_mutex_unlock(&sh_lock);
			v->sh_rw = 0;
			if (due && !sh_writeback(v->sh, v->sh_fd)) {
				nx2_mutex_lock(&sh_lock);
				v->sh->unsaved = 1;
				nx2_mutex_unlock(&sh_lock);
			}
			sh_put(v->sh);
		}
		break;
	case NX2_VMA_ANON:
	case NX2_VMA_FILE:
	case NX2_VMA_STACK:
		if (v->hb) {
			hb_put(v->hb);
			break;
		}
		nx2h_data_unmap(v->start, v->end - v->start);
		nx2_va_free(NX2_VA_DATA, v->start, v->end - v->start);
		break;
	case RESV:
		if (v->va_hi > v->va_lo)
			nx2_va_free(NX2_VA_IMAGE, v->va_lo, v->va_hi - v->va_lo);
		break;
	case WDATA:
	case WDATA_JIT:
		if (!nx2h_image_unmap(v->start, v->stage, v->end - v->start)) {
			if (v->jit_area) {
				jit_unit_free(v->stage_block);
				atomic_fetch_sub(&jit_units, 1);
			} else {
				nx2h_stage_free(v->stage, v->end - v->start);
			}
			nx2_va_free(NX2_VA_IMAGE, v->start, v->end - v->start);
		} else {
			NX2_LOGE(MEM, 3054, "retaining mapped image data");
		}
		free(v->live);
		if (v->kind == WDATA_JIT) {
			free(v->jit_prot);
			if (!v->jit_area && p->jit_maps > 0)
				p->jit_maps--;
		}
		break;
	case NX2_VMA_IMAGE: {
		struct nx2_image **pp = &p->images;
		while (*pp && *pp != v->img)
			pp = &(*pp)->next;
		if (*pp)
			*pp = v->img->next;
		nx2_image_free(v->img);
		break;
	}
	}
}

long nx2_mm_munmap(struct nx2_proc *p, uint64_t addr, uint64_t len)
{
	if (addr & (PAGE - 1))
		return -NX2_EINVAL;
	len = UP(len, PAGE);
	uint64_t end = addr + len;
	long n = 0;
	struct shobj *unmapped_sh[16];
	int n_unmapped_sh = 0, unused = 0;
	const struct shobj *exact = NULL;
	nx2_mutex_lock(plock(p));
	/* Parts of one file that a program maps one by one lie over each other
	 * here, elsewhere on Linux. The one that goes is that of this very range:
	 * PipeWire maps a buffer as a whole and in two overlapping halves, lost
	 * a half for the whole, and every sound left 0.4 MB behind. */
	for (const struct vma *v = (struct vma *)p->vmas; v && !exact; v = v->next)
		if (v->kind == NX2_VMA_SHARED && v->start == addr && v->end == end)
			exact = v->sh;
	for (struct vma **pp = (struct vma **)&p->vmas; *pp;) {
		struct vma *v = *pp;
		if (v->end <= addr || v->start >= end) {
			pp = &v->next;
			continue;
		}
		/* a fork child in its parent's memory: the parent's areas stay
		 * (their contents come back from the snapshot) */
		if (p->borrowed_by && (!v->born_borrowed || nx2_share_active(p))) {
			NX2_LOGD(MEM, 3032, "fork child: munmap of parent memory %#llx deferred", (unsigned long long)addr);
			pp = &v->next;
			continue;
		}
		int whole = addr <= v->start && end >= v->end;
		if (v->kind == NX2_VMA_SHARED) {
			if (!whole || (exact && v->sh == exact && (v->start != addr || v->end != end))) {
				/* part of a shared mapping: the object stays until the whole goes */
				pp = &v->next;
				continue;
			}
			/* In NX2PC's single address space, two MAP_SHARED mmap() calls of
			 * the same (fd, off) in one process return the same VA (PipeWire's
			 * pw_mempool activation/ring buffers, Wayland shm pools). A single
			 * munmap() corresponds to ONE of those mmap() calls, so drop at most
			 * one VMA per shobj per munmap() instead of unmapping all aliases! */
			if (v->sh) {
				int seen = 0;
				for (int k = 0; k < n_unmapped_sh; k++)
					if (unmapped_sh[k] == v->sh) {
						seen = 1;
						break;
					}
				if (seen) {
					pp = &v->next;
					continue;
				}
				if (n_unmapped_sh < 16)
					unmapped_sh[n_unmapped_sh++] = v->sh;
				/* Aliases are indistinguishable by address. Drop a writable
				 * one first: a producer unmaps its writable view after filling
				 * it (and may close that descriptor), the read-only view stays
				 * (Firefox, compositor keymaps). Its write back then still
				 * finds the writable descriptor. */
				if (!v->sh_rw)
					for (struct vma *q = v->next; q && q->start == v->start; q = q->next)
						if (q->kind == NX2_VMA_SHARED && q->sh == v->sh && q->end == v->end && q->sh_rw) {
							int t_prot = v->prot, t_fd = v->sh_fd, t_bb = v->born_borrowed;
							uint64_t t_seq = v->born_seq;
							v->prot = q->prot; v->sh_fd = q->sh_fd; v->sh_rw = 1;
							v->born_borrowed = q->born_borrowed; v->born_seq = q->born_seq;
							q->prot = t_prot; q->sh_fd = t_fd; q->sh_rw = 0;
							q->born_borrowed = t_bb; q->born_seq = t_seq;
							break;
						}
			}
		}
		if (v->kind == NX2_VMA_IMAGE || v->kind == WDATA || v->kind == WDATA_JIT) {
			if (!whole) {   /* ld.so trims around images: the image stays */
				if (v->kind == WDATA) {
					wdata_unuse(p, v, addr > v->start ? addr : v->start, end < v->end ? end : v->end, 1);
					unused = 1;
				}
				pp = &v->next;
				continue;
			}
		} else if (!whole) {
			/* partial unmap of data/reservation: split */
			uint64_t cs = addr > v->start ? addr : v->start, ce = end < v->end ? end : v->end;
			if (v->kind == RESV) {
				if (cs == v->start)
					v->start = ce;
				else if (ce == v->end)
					v->end = cs;
				else {
					struct vma *tail = new_vma(ce, v->end, RESV, 0);
					if (!tail) {
						n = -NX2_ENOMEM;
						break;
					}
					tail->va_lo = ce;
					tail->va_hi = v->va_hi;
					v->end = cs;
					v->va_hi = ce;   /* the hole goes with this part */
					insert_part(p, tail, v);
				}
				resv_cut(v);
			} else {
				/* the tail first: a failed split must leave the pages mapped */
				struct vma *tail = NULL;
				if (cs != v->start && ce != v->end && !(tail = new_vma(ce, v->end, v->kind, v->prot))) {
					n = -NX2_ENOMEM;
					break;
				}
				if (!v->hb) {
					nx2h_data_unmap(cs, ce - cs);
					nx2_va_free(NX2_VA_DATA, cs, ce - cs);
				}
				/* host block: the part stays allocated until the block goes */
				if (cs == v->start)
					v->start = ce;
				else if (ce == v->end)
					v->end = cs;
				else {
					tail->discarded = v->discarded;
					tail->hb = v->hb;
					if (tail->hb)
						tail->hb->refs++;
					v->end = cs;
					insert_part(p, tail, v);
				}
			}
			pp = &v->next;
			continue;
		}
		*pp = v->next;
		drop_vma(p, v);
		free(v);
	}
	if (unused)
		wdata_sweep(p);
	nx2_mutex_unlock(plock(p));
	return n;
}

long nx2_mm_mprotect(struct nx2_proc *p, uint64_t addr, uint64_t len, int prot)
{
	if (addr & (PAGE - 1))
		return -NX2_EINVAL;
	len = UP(len, PAGE);
	long ret = 0;
	nx2_mutex_lock(plock(p));
	for (uint64_t a = addr; a < addr + len;) {
		struct vma *v = find(p, a);
		if (!v) {
			ret = -NX2_ENOMEM;
			break;
		}
		uint64_t e = v->end < addr + len ? v->end : addr + len;
		switch (v->kind) {
		case NX2_VMA_IMAGE:
			ret = nx2_image_protect(v->img, a, e - a, hprot(prot) | (prot & L_PROT_EXEC ? NX2H_PROT_X : 0));
			break;
		case RESV:
			if (prot) {
				ret = resv_commit(p, v, a, e - a);
				if (!ret && hprot(prot) != (NX2H_PROT_R | NX2H_PROT_W))
					NX2_LOGD(MEM, 3025, "reservation data stays RW (prot %d)", prot);
			}
			break;
		case WDATA:
			if (prot & L_PROT_EXEC)
				ret = -NX2_EACCES;
			else if (prot)
				wdata_use(v, a, UP(e, PAGE), 0);
			/* RW-only image: R or none requests keep RW (no rights change
			 * inside RO images); reported at debug level */
			break;
		case WDATA_JIT:
			ret = jit_protect_vma(p, v, a, e, prot);
			break;
		case NX2_VMA_SHARED:
			/* shared by every mapper: its pages stay RW for all of them */
			if (prot & L_PROT_EXEC) {
				ret = -NX2_EACCES;
			} else {
				/* made writable later: written back like a writable mapping
				 * (never uncounted by PROT_READ: what was written stays due) */
				if ((prot & L_PROT_WRITE) && v->sh && !v->sh_rw) {
					nx2_mutex_lock(&sh_lock);
					v->sh->rw_refs++;
					v->sh->unsaved = 1;
					nx2_mutex_unlock(&sh_lock);
					v->sh_rw = 1;
				}
				v->prot = prot;
			}
			break;
		default:
			if (prot & L_PROT_EXEC) {
				NX2_LOGW(MEM, 3026, "mprotect PROT_EXEC on data refused (JIT)");
				ret = -NX2_EACCES;
			} else if (v->prot == prot) {
				break;   /* nothing changes (also no split) */
			} else if (split_data(p, v, a) || (v = find(p, a)) == NULL || split_data(p, v, e) ||
				   views_keep(p, v)) {
				ret = -NX2_ENOMEM;
			} else if (v->hb && v->hb->ro && !(prot & L_PROT_WRITE)) {
				v->prot = prot;   /* the pages stay readable for the others */
			} else if (ro_own(p, v->hb) || hb_reclaim(v->hb) || nx2h_data_protect(a, e - a, hprot(prot))) {
				ret = -NX2_ENOMEM;
			} else {
				v->prot = prot;   /* exactly [a, e) after the splits */
				v->discarded = 0;
			}
		}
		if (ret)
			break;
		a = e;
	}
	nx2_mutex_unlock(plock(p));
	return ret;
}

long nx2_mm_nursery_reserve(struct nx2_proc *p)
{
	long r = nx2_mm_mmap(p, 0, NX2_NURSERY_BYTES, 0, L_MAP_PRIVATE | L_MAP_ANONYMOUS, -1, 0);
	return r < 0 ? 0 : r;
}

/* MarkPagesInUseHard returns bool. Already writable GC chunks need no
 * change. A nursery RESV grows in 2 MiB WDATA pieces before first use. */
int nx2_mm_gc_commit(struct nx2_proc *p, uint64_t addr, uint64_t len)
{
	return len && !((addr | len) & (PAGE - 1)) && addr <= UINT64_MAX - len &&
	       !nx2_mm_mprotect(p, addr, len, L_PROT_READ | L_PROT_WRITE);
}

long nx2_mm_brk(struct nx2_proc *p, uint64_t addr)
{
	if (!p->brk_start)
		return 0;   /* no break area (host-placed data): glibc falls back to mmap */
	nx2_mutex_lock(plock(p));
	if (addr < p->brk_start || addr > p->brk_start + (1ULL << 30)) {
		uint64_t cur = p->brk_cur;
		nx2_mutex_unlock(plock(p));
		return (long)cur;
	}
	uint64_t need = UP(addr, TWO_MB);
	if (need > p->brk_end) {
		if (commit_data(p->brk_end, need - p->brk_end, L_PROT_READ | L_PROT_WRITE)) {
			uint64_t cur = p->brk_cur;
			nx2_mutex_unlock(plock(p));
			return (long)cur;   /* Linux: brk returns the old break on failure */
		}
		p->brk_end = need;
	}
	p->brk_cur = addr;
	nx2_mutex_unlock(plock(p));
	return (long)addr;
}

long nx2_mm_madvise(struct nx2_proc *p, uint64_t addr, uint64_t len, int advice)
{
	if (advice != L_MADV_DONTNEED)
		return 0;   /* hints */
	/* Writable pages stay accessible without a fault. A GC range may
	 * span multiple WDATA commits. Never zero outside the rounded range. */
	if ((addr & (PAGE - 1)) || len > UINT64_MAX - (PAGE - 1) || addr > UINT64_MAX - UP(len, PAGE))
		return -NX2_EINVAL;
	uint64_t end = addr + UP(len, PAGE);
	nx2_mutex_lock(plock(p));
	for (struct vma *v = (struct vma *)p->vmas; v && v->start < end; v = v->next) {
		if (v->end <= addr || !(v->prot & L_PROT_WRITE) ||
		    !(v->kind == NX2_VMA_ANON || v->kind == NX2_VMA_STACK || v->kind == WDATA))
			continue;
		uint64_t lo = v->start > addr ? v->start : addr, hi = v->end < end ? v->end : end;
		memset((void *)lo, 0, hi - lo);
	}
	nx2_mutex_unlock(plock(p));
	return 0;
}

long nx2_mm_mremap(struct nx2_proc *p, uint64_t old, uint64_t oldlen, uint64_t newlen, int flags, uint64_t newaddr)
{
	oldlen = UP(oldlen, PAGE);
	newlen = UP(newlen, PAGE);
	if (newlen <= oldlen) {
		if (newlen < oldlen)
			nx2_mm_munmap(p, old + newlen, oldlen - newlen);
		return (long)old;
	}
	if (!(flags & L_MREMAP_MAYMOVE))
		return -NX2_ENOMEM;
	nx2_mutex_lock(plock(p));
	struct vma *v = find(p, old);
	int prot = v ? v->prot : 0;
	int ok = v && prot && oldlen <= v->end - old && (v->kind == NX2_VMA_ANON || v->kind == NX2_VMA_FILE);
	nx2_mutex_unlock(plock(p));
	if (!ok)
		return -NX2_EINVAL;
	long n = nx2_mm_mmap(p, 0, newlen, prot | L_PROT_READ | L_PROT_WRITE, L_MAP_PRIVATE | L_MAP_ANONYMOUS, -1, 0);
	if (n < 0)
		return n;
	memcpy((void *)n, (void *)old, oldlen);
	if (!(prot & L_PROT_WRITE))
		nx2_mm_mprotect(p, (uint64_t)n, newlen, prot);
	nx2_mm_munmap(p, old, oldlen);
	(void)newaddr;
	return n;
}

/* an image the runtime mapped itself (program and interpreter at exec) */
int nx2_mm_add_image(struct nx2_proc *p, struct nx2_image *img)
{
	nx2_mutex_lock(plock(p));
	struct vma *v = new_vma(DOWN(img->lo, PAGE), UP(img->hi, PAGE), NX2_VMA_IMAGE, L_PROT_READ | L_PROT_EXEC);
	if (!v) {
		NX2_LOGE(MEM, 3013, "no memory for the vma of an image");
		nx2_mutex_unlock(plock(p));
		return -NX2_ENOMEM;
	}
	v->img = img;
	v->va_lo = img->map_base;
	v->va_hi = img->map_base + img->map_len;
	insert(p, v);
	nx2_mutex_unlock(plock(p));
	return 0;
}

uint64_t nx2_mm_alloc_data(struct nx2_proc *p, uint64_t len, int kind)
{
	long a = nx2_mm_mmap(p, 0, len, L_PROT_READ | L_PROT_WRITE, L_MAP_PRIVATE | L_MAP_ANONYMOUS, -1, 0);
	if (a < 0)
		return 0;
	nx2_mutex_lock(plock(p));
	struct vma *v = find(p, (uint64_t)a);
	if (v)
		v->kind = kind;
	nx2_mutex_unlock(plock(p));
	return (uint64_t)a;
}

/* Everything of a process' memory goes (exit, execve). */
void nx2_mm_free_all(struct nx2_proc *p)
{
	nx2_mutex_lock(plock(p));
	struct vma *v = (struct vma *)p->vmas;
	p->vmas = NULL;
	while (v) {
		struct vma *n = v->next;
		drop_vma(p, v);
		free(v);
		v = n;
	}
	if (p->brk_end > p->brk_start)
		nx2h_data_unmap(p->brk_start, p->brk_end - p->brk_start);
	if (p->brk_start)
		nx2_va_free(NX2_VA_DATA, p->brk_start, 1ULL << 30);   /* none when the host places data */
	p->brk_start = p->brk_cur = p->brk_end = 0;
	p->images = NULL;
	nx2_mutex_unlock(plock(p));
}

/* fork by snapshot: the writable memory of p, copied aside */
struct snap_piece { uint64_t addr, len; void *copy; };
struct snap_live { uint64_t start, end; uint32_t nlive; uint8_t *live; struct snap_live *next; };   /* a WDATA piece */
/* A data range somebody else has changed since, as it was; no two overlap.
 * Pages that could not be written are in no piece: their contents are here,
 * 64 KiB at most (no copy: zero, or they are in the pieces). */
struct snap_was { uint64_t start, end; int prot, kind, discarded; void *copy; struct snap_was *next; };
struct snapshot {
	int n, cap;
	struct snap_piece *v;
	struct snap_live *w;
	struct snap_was *was;
	struct snapshot *next;       /* the other saved views of this memory (its owner's views) */
	uint64_t bytes;
	struct nx2_proc *p;
	uint64_t brk_cur, brk_end, seq;
};

/* Large, mostly empty stacks must not require contiguous shadow allocations.
 * A NULL copy denotes a zero extent, which must be cleared on restore. */
static const unsigned char snap_zero[65536];

static int snap_add_piece(struct snapshot *s, uint64_t a, uint64_t len)
{
	if (!len)
		return 0;
	if (s->n == s->cap) {
		int cap = s->cap ? s->cap * 2 : 32;
		void *nv = realloc(s->v, (size_t)cap * sizeof(*s->v));
		if (!nv)
			return -1;
		s->v = nv;
		s->cap = cap;
	}
	void *c = NULL;
	if (memcmp((void *)a, snap_zero, len)) {
		c = malloc(len);
		if (!c)
			return -1;
		memcpy(c, (void *)a, len);
		s->bytes += len;
	}
	s->v[s->n++] = (struct snap_piece){ a, len, c };
	return 0;
}

static int snap_add(struct snapshot *s, uint64_t a, uint64_t len)
{
	while (len) {
		uint64_t n = len < sizeof(snap_zero) ? len : sizeof(snap_zero);
		if (snap_add_piece(s, a, n))
			return -1;
		a += n;
		len -= n;
	}
	return 0;
}

/* the live pages of v as they are now */
static int snap_save_live(struct snapshot *s, const struct vma *v)
{
	size_t map = ((v->end - v->start) / PAGE + 7) / 8;
	struct snap_live *w = malloc(sizeof(*w) + map);
	if (!w)
		return -1;
	*w = (struct snap_live){ v->start, v->end, v->nlive, (uint8_t *)(w + 1), s->w };
	memcpy(w->live, v->live, map);
	s->w = w;
	return 0;
}

/* Every piece gets the live pages of this view back; one that did not exist
 * then has none. Lock held. */
static void snap_restore_live(struct nx2_proc *p, struct snapshot *s)
{
	for (struct vma *v = (struct vma *)p->vmas; v; v = v->next) {
		if (v->kind != WDATA)
			continue;
		struct snap_live *w = s->w;
		while (w && (w->start != v->start || w->end != v->end))
			w = w->next;
		size_t map = ((v->end - v->start) / PAGE + 7) / 8;
		if (w)
			memcpy(v->live, w->live, map);
		else
			memset(v->live, 0, map);
		v->nlive = w ? w->nlive : 0;
		wdata_idle(v);
	}
}

static void snap_free_live(struct snapshot *s)
{
	while (s->w) {
		struct snap_live *w = s->w;
		s->w = w->next;
		free(w);
	}
}

static void snap_restore_part(const struct snap_piece *v, uint64_t a, uint64_t e)
{
	if (v->copy)
		memcpy((void *)a, (const char *)v->copy + (a - v->addr), e - a);
	else
		memset((void *)a, 0, e - a);
}

/* v is about to get other rights or contents. Fork relatives take turns in
 * this memory (rt/proc/share.c), and to the others v stays what it is: every
 * saved view that knows v gets the present state, once. Until 0.5.5 the parent
 * kept what its child had done: it faulted, or lost up to 64 KiB. Lock held. */
static int views_keep(struct nx2_proc *p, const struct vma *v)
{
	uint64_t len = v->end - v->start;
	int contents = !(v->prot & L_PROT_WRITE) && !v->discarded, opened = 0;
	for (struct snapshot *s = p->views; s; s = s->next) {
		if (v->born_seq > s->seq)
			continue;
		for (uint64_t c = v->start, e; c < v->end; c = e) {
			struct snap_was *w = s->was;
			e = contents && v->end - c > sizeof(snap_zero) ? c + sizeof(snap_zero) : v->end;
			for (; w && !(w->start <= c && c < w->end); w = w->next)
				if (w->start > c && w->start < e)
					e = w->start;
			if (w) {
				e = w->end;
				continue;
			}
			if (contents && !(v->prot & L_PROT_READ) && !opened) {
				if (nx2h_data_protect(v->start, len, NX2H_PROT_R))
					return -NX2_ENOMEM;
				opened = 1;
			}
			int filled = contents && memcmp((void *)c, snap_zero, e - c);
			void *copy = filled ? malloc(e - c) : NULL;
			if ((filled && !copy) || !(w = malloc(sizeof(*w)))) {
				free(copy);
				if (opened)
					nx2h_data_protect(v->start, len, 0);
				return -NX2_ENOMEM;
			}
			if (copy)
				memcpy(copy, (void *)c, e - c);
			*w = (struct snap_was){ c, e, v->prot, v->kind, v->discarded, copy, s->was };
			s->was = w;
		}
	}
	return 0;
}

/* One changed area of a view back to how it was; what the pieces hold comes
 * after this. The views of the others learn of it. The one copy of a program
 * file for all processes never changes. Lock held. */
static int was_put_back(struct nx2_proc *p, struct vma *v, const struct snap_was *w)
{
	uint64_t len = v->end - v->start;
	int writable = v->prot & w->prot & L_PROT_WRITE, common = v->hb && v->hb->ro;
	const void *copy = w->copy ? (const char *)w->copy + (v->start - w->start) : (const void *)snap_zero;
	int contents = !(w->prot & L_PROT_WRITE) && !w->discarded;
	if (v->prot == w->prot && v->discarded == w->discarded &&
	    (v->discarded || (contents && (v->prot & L_PROT_READ) && !memcmp((void *)v->start, copy, len))))
		return 0;   /* the same for both */
	if (!writable && !common) {
		if (views_keep(p, v) || hb_reclaim(v->hb) || nx2h_data_protect(v->start, len, NX2H_PROT_R | NX2H_PROT_W))
			return -1;
		if (contents)
			memcpy((void *)v->start, copy, len);
		else if (w->discarded)
			memset((void *)v->start, 0, len);
		if (hprot(w->prot) != (NX2H_PROT_R | NX2H_PROT_W) && nx2h_data_protect(v->start, len, hprot(w->prot)))
			return -1;
	}
	v->prot = w->prot;
	v->kind = w->kind;
	v->discarded = w->discarded;
	return 0;
}

/* everything of s goes back in place; lock held */
static void snap_put_back(struct nx2_proc *p, struct snapshot *s)
{
	struct vma *v;
	for (struct snap_was *w = s->was; w; w = w->next)
		for (uint64_t at = w->start; at < w->end && (v = find(p, at)); at = v->end)
			if ((v->kind != NX2_VMA_ANON && v->kind != NX2_VMA_FILE && v->kind != NX2_VMA_STACK) ||
			    split_data(p, v, at) || !(v = find(p, at)) || split_data(p, v, w->end) ||
			    was_put_back(p, v, w)) {
				NX2_LOGW(MEM, 3034, "swap: %#llx-%#llx keeps what another process made of it",
					 (unsigned long long)at, (unsigned long long)w->end);
				break;
			}
	for (int i = 0; i < s->n; i++) {
		const struct snap_piece *q = &s->v[i];
		uint64_t end = q->addr + q->len;
		if (p->brk_end > p->brk_start && q->addr >= p->brk_start && end <= p->brk_end) {
			snap_restore_part(q, q->addr, end);   /* committed up to brk_end, never shrinks */
			continue;
		}
		for (uint64_t c = q->addr, e; c < end; c = e) {
			v = find(p, c);
			e = v && v->end < end ? v->end : end;
			if (v && v->kind == WDATA_JIT) {
				/* A page of code: written by the one process that runs it, and
				 * complete once it is executable. */
				e = c + PAGE;
				if (v->jit_prot && (v->jit_prot[(c - v->start) / PAGE] & L_PROT_WRITE))
					snap_restore_part(q, c, e);
			} else if (v && ((v->kind == NX2_VMA_IMAGE && !v->img->shared) || v->kind == WDATA ||
					 (v->prot & L_PROT_WRITE))) {
				snap_restore_part(q, c, e);
			} else {
				NX2_LOGW(MEM, 3033, "swap: %#llx+%llu no longer writable, view not restored there",
					 (unsigned long long)c, (unsigned long long)(e - c));
			}
		}
	}
}

static void snap_free(struct snapshot *s)
{
	for (int i = 0; i < s->n; i++)
		free(s->v[i].copy);
	while (s->was) {
		struct snap_was *w = s->was;
		s->was = w->next;
		free(w->copy);
		free(w);
	}
	snap_free_live(s);
	free(s->v);
	free(s);
}

/* s is no longer a view others have to respect. Lock held. */
static void snap_unlink(struct nx2_proc *p, struct snapshot *s)
{
	for (struct snapshot **q = (struct snapshot **)&p->views; *q; q = &(*q)->next)
		if (*q == s) {
			*q = s->next;
			return;
		}
}

void *nx2_mm_snapshot(struct nx2_proc *p)
{
	struct snapshot *s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->p = p;
	s->brk_cur = p->brk_cur;
	s->brk_end = p->brk_end;
	s->seq = __atomic_load_n(&vma_seq, __ATOMIC_RELAXED);
	uint64_t t0 = nx2h_monotonic_ns();
	nx2_mutex_lock(plock(p));
	int ok = 1;
	for (struct vma *v = (struct vma *)p->vmas; v && ok; v = v->next) {
		switch (v->kind) {
		case NX2_VMA_ANON: case NX2_VMA_FILE: case NX2_VMA_STACK:
			if (v->prot & L_PROT_WRITE)
				ok = !snap_add(s, v->start, v->end - v->start);
			break;
		case WDATA:
			ok = !snap_save_live(s, v);
			for (size_t i = 0, j, np = (v->end - v->start) / PAGE; i < np && ok; i = j) {
				j = bits_run(v->live, i, np);
				if (bit_get(v->live, i))
					ok = !snap_add(s, v->start + i * PAGE, (j - i) * PAGE);
			}
			break;
		case WDATA_JIT:
			if (v->jit_prot) {
				size_t np = (size_t)((v->end - v->start) / PAGE);
				for (size_t i = 0; i < np && ok; ) {
					if (!(v->jit_prot[i] & L_PROT_WRITE)) {
						i++;
						continue;
					}
					size_t j = i + 1;
					while (j < np && (v->jit_prot[j] & L_PROT_WRITE))
						j++;
					ok = !snap_add(s, v->start + (uint64_t)i * PAGE, (uint64_t)(j - i) * PAGE);
					i = j;
				}
			}
			break;
		case NX2_VMA_IMAGE:
			for (int i = 0; i < v->img->nranges && ok; i++)
				if (v->img->ranges[i].prot & NX2H_PROT_W)
					ok = !snap_add(s, v->img->map_base + v->img->ranges[i].offset, v->img->ranges[i].size);
			break;
		}
	}
	if (ok && p->brk_end > p->brk_start)
		ok = !snap_add(s, p->brk_start, p->brk_end - p->brk_start);
	if (ok) {
		s->next = p->views;
		p->views = s;
	}
	nx2_mutex_unlock(plock(p));
	if (!ok) {
		NX2_LOGW(MEM, 3030, "fork snapshot of pid %d failed (%llu KiB)", p->pid, (unsigned long long)(s->bytes >> 10));
		snap_free(s);   /* never restore a partial snapshot */
		return NULL;
	}
	NX2_LOGD(MEM, 3031, "fork snapshot pid %d: %d pieces, %llu KiB, %.2f ms", p->pid, s->n,
		 (unsigned long long)(s->bytes >> 10), (nx2h_monotonic_ns() - t0) / 1e6);
	return s;
}

/* Restore against the current owner of the saved mappings. After exec,
 * the original process may have a different address space view. */
void nx2_mm_swap_restore(struct nx2_proc *p, void *sp)
{
	struct snapshot *s = sp;
	nx2_mutex_lock(plock(p));
	snap_unlink(p, s);
	p->brk_cur = s->brk_cur;
	snap_restore_live(p, s);
	snap_put_back(p, s);
	nx2_mutex_unlock(plock(p));
	snap_free(s);
}

void nx2_mm_swap_free(void *sp)
{
	struct snapshot *s = sp;
	nx2_mutex_lock(plock(s->p));
	snap_unlink(s->p, s);
	nx2_mutex_unlock(plock(s->p));
	snap_free(s);
}

/* the memory of one owner, with the views saved of it, goes to another */
void nx2_mm_views_move(struct nx2_proc *from, struct nx2_proc *to)
{
	to->views = from->views;
	from->views = NULL;
	for (struct snapshot *s = to->views; s; s = s->next)
		s->p = to;
}

void nx2_mm_restore(void *sp)
{
	struct snapshot *s = sp;
	struct nx2_proc *p = s->p;
	/* what the child made in the parent's memory goes */
	nx2_mutex_lock(plock(p));
	snap_unlink(p, s);
	for (struct vma **pp = (struct vma **)&p->vmas; *pp;) {
		struct vma *v = *pp;
		if (v->born_borrowed && v->born_seq > s->seq) {
			*pp = v->next;
			drop_vma(p, v);
			free(v);
		} else {
			pp = &v->next;
		}
	}
	p->brk_cur = s->brk_cur;   /* committed brk pages beyond stay committed */
	snap_restore_live(p, s);
	snap_put_back(p, s);
	nx2_mutex_unlock(plock(p));
	snap_free(s);
}

/* /proc/<pid>/maps text of a process: LKL's procfs knows nothing of the
 * guest's memory (the runtime maps it), so its maps file is empty. glibc's
 * pthread_getattr_np() looks for the main thread's stack there (the line
 * that contains __libc_stack_end, its end and the end of the line before);
 * without it the call fails, and Firefox's JavaScript engine then aborts
 * with a write to address 0 - which ends the whole runtime. Lines in address
 * order without overlaps, as Linux writes them; file names for program and
 * library images, [heap] for brk, [stack] for the main stack. Returns the
 * length of *out (malloc'd, caller frees) or a negative errno. */
struct maps_text { char *buf; size_t len, cap; uint64_t prev; int err; };

static void maps_line(struct maps_text *m, uint64_t s, uint64_t e, int prot, int shared, const char *name)
{
	if (s < m->prev)
		s = m->prev;   /* reservations and the pieces inside them */
	if (s >= e || m->err)
		return;
	size_t need = 96 + strlen(name);
	if (m->cap - m->len < need) {
		size_t nc = m->cap * 2 + need;
		char *nb = realloc(m->buf, nc);
		if (!nb) {
			m->err = 1;
			return;
		}
		m->buf = nb;
		m->cap = nc;
	}
	int n = snprintf(m->buf + m->len, m->cap - m->len, "%llx-%llx %c%c%c%c 00000000 00:00 0%s%s\n",
			 (unsigned long long)s, (unsigned long long)e, prot & L_PROT_READ ? 'r' : '-',
			 prot & L_PROT_WRITE ? 'w' : '-', prot & L_PROT_EXEC ? 'x' : '-', shared ? 's' : 'p',
			 *name ? "                          " : "", name);
	if (n > 0 && (size_t)n < m->cap - m->len)
		m->len += (size_t)n;
	m->prev = e;
}

long nx2_mm_maps_text(struct nx2_proc *p, char **out)
{
	struct maps_text m = { malloc(16384), 0, 16384, 0, 0 };
	if (!m.buf)
		return -NX2_ENOMEM;
	nx2_mutex_lock(plock(p));
	uint64_t heap_lo = p->brk_start, heap_hi = UP(p->brk_cur, PAGE);
	int heap = heap_hi > heap_lo;
	for (struct vma *v = (struct vma *)p->vmas; v; v = v->next) {
		if (heap && v->start >= heap_lo) {
			maps_line(&m, heap_lo, heap_hi, L_PROT_READ | L_PROT_WRITE, 0, "[heap]");
			heap = 0;
		}
		const char *name = "";
		int prot = v->prot;
		if (v->kind == NX2_VMA_IMAGE && v->img)
			name = v->img->path;
		else if (v->kind == NX2_VMA_STACK)
			name = "[stack]";
		else if (v->kind == RESV)
			prot = 0;
		maps_line(&m, v->start, v->end, prot, v->kind == NX2_VMA_SHARED, name);
	}
	if (heap)
		maps_line(&m, heap_lo, heap_hi, L_PROT_READ | L_PROT_WRITE, 0, "[heap]");
	nx2_mutex_unlock(plock(p));
	if (m.err) {
		free(m.buf);
		return -NX2_ENOMEM;
	}
	*out = m.buf;
	return (long)m.len;
}

/* memory of one process by kind (diagnostics: which programs fill the
 * budget): code images incl. their data, data areas, reserved image-window
 * data, shared objects (counted for every mapper) */
static int mm_usage_gather(struct nx2_proc *p, uint64_t *images, uint64_t *data, int *nimages, int trylock)
{
	uint64_t discarded = 0;
	uint64_t im = 0, d = 0, wdata = 0, wfree = 0, stack = 0, shared = 0, anon = 0, file = 0, rof = 0, hsum[5] = { 0 }, tops[8] = { 0 };
	int topc[8] = { 0 };
	int n = 0, nw = 0, hist[5] = { 0 };
	if (trylock) {
		if (!nx2_mutex_trylock(plock(p)))
			return -1;
	} else {
		nx2_mutex_lock(plock(p));
	}
	uint64_t brk = p->brk_end - p->brk_start;
	uint64_t reserved = p->brk_start ? (1ULL << 30) - brk : 0;
	d += brk;
	for (struct vma *v = (struct vma *)p->vmas; v; v = v->next) {
		uint64_t len = v->end - v->start;
		if (v->hb && v->hb->hold.len) {
			discarded += len;
			reserved += len;
			continue;
		}
		switch (v->kind) {
		case NX2_VMA_IMAGE: im += len; n++; break;
		case RESV: reserved += len; break;
		case WDATA: wfree += len - v->nlive * PAGE;   /* fall through */
		case WDATA_JIT: wdata += len; nw++; d += len; break;
		case NX2_VMA_STACK: stack += len; d += len; break;
		case NX2_VMA_SHARED: shared += len; d += len; break;
		case NX2_VMA_FILE:
			if (v->hb && v->hb->ro)
				rof += len;   /* counted once, in nx2_mm_report_shared */
			else
				file += len, d += len;
			break;
		default:
			anon += len;
			d += len;
			for (int k = 0; k < 8; k++)   /* most frequent sizes */
				if (!topc[k] || tops[k] == len) {
					tops[k] = len;
					topc[k]++;
					break;
				}
			hist[len < (1ULL << 20) ? 0 : len < (4ULL << 20) ? 1 : len < (8ULL << 20) ? 2 : len <= (9ULL << 20) ? 3 : 4]++;
			hsum[len < (1ULL << 20) ? 0 : len < (4ULL << 20) ? 1 : len < (8ULL << 20) ? 2 : len <= (9ULL << 20) ? 3 : 4] += len;
			break;
		}
	}
	nx2_mutex_unlock(plock(p));
	if (discarded)
		NX2_LOGI(MEM, 3075, "pid %d: %llu MiB discarded, addresses retained", p->pid,
			 (unsigned long long)(discarded >> 20));
	if (d >= (40ULL << 20))
		NX2_LOGI(MEM, 3062, "pid %d %s data: image-window %llu MiB (%d pieces, %llu MiB unused), stack %llu, shared %llu, "
			 "file %llu (+%llu in common), anonymous %llu MiB, brk %llu MiB, reserved virtual %llu MiB", p->pid, p->exe,
			 (unsigned long long)(wdata >> 20), nw, (unsigned long long)(wfree >> 20),
			 (unsigned long long)(stack >> 20), (unsigned long long)(shared >> 20), (unsigned long long)(file >> 20),
			 (unsigned long long)(rof >> 20), (unsigned long long)(anon >> 20), (unsigned long long)(brk >> 20), (unsigned long long)(reserved >> 20));
	if (d >= (40ULL << 20))
		NX2_LOGI(MEM, 3063, "pid %d anonymous areas: <1 MiB %d (%llu MiB), 1-4 MiB %d (%llu), 4-8 MiB %d (%llu), "
			 "8-9 MiB %d (%llu), larger %d (%llu MiB)", p->pid, hist[0], (unsigned long long)(hsum[0] >> 20),
			 hist[1], (unsigned long long)(hsum[1] >> 20), hist[2], (unsigned long long)(hsum[2] >> 20), hist[3],
			 (unsigned long long)(hsum[3] >> 20), hist[4], (unsigned long long)(hsum[4] >> 20));
	if (d >= (40ULL << 20)) {
		int b = 0;
		for (int k = 1; k < 8; k++)
			if (topc[k] > topc[b])
				b = k;
		NX2_LOGI(MEM, 3064, "pid %d most frequent anonymous size: %llu bytes x %d", p->pid, (unsigned long long)tops[b],
			 topc[b]);
	}
	*images = im;
	*data = d;
	*nimages = n;
	return 0;
}

void nx2_mm_usage(struct nx2_proc *p, uint64_t *images, uint64_t *data, int *nimages)
{
	mm_usage_gather(p, images, data, nimages, 0);
}

int nx2_mm_usage_try(struct nx2_proc *p, uint64_t *images, uint64_t *data, int *nimages)
{
	return mm_usage_gather(p, images, data, nimages, 1);
}

void nx2_mm_report_shared(void)
{
	uint64_t backed = 0;
	unsigned objects = 0, references = 0;
	nx2_mutex_lock(&sh_lock);
	for (const struct shobj *o = shobjs; o; o = o->next) {
		backed += o->cap;
		objects++;
		references += o->refs;
	}
	struct shobj *gone = sh_expired(nx2h_monotonic_ns());
	nx2_mutex_unlock(&sh_lock);
	sh_free_all(gone);
	NX2_LOGI(MEM, 3065, "shared objects: %u objects, %u references, %llu bytes backed (each object counted once)",
		 objects, references, (unsigned long long)backed);
	backed = objects = references = 0;
	if (!nx2_mutex_trylock(&ro_lock))
		return;
	for (const struct rofile *r = rofiles; r; r = r->next) {
		backed += r->len;
		objects++;
		references += r->refs;
	}
	nx2_mutex_unlock(&ro_lock);
	NX2_LOGI(MEM, 3067, "read-only files in common: %u files, %u references, %llu MiB (each counted once)",
		 objects, references, (unsigned long long)(backed >> 20));
}

int nx2_mm_describe_pc(struct nx2_proc *p, uint64_t pc, char *out, size_t n, uint64_t *off)
{
	if (!out || !n)
		return 0;
	out[0] = 0;
	if (off)
		*off = 0;
	if (!p || !p->lock) {
		snprintf(out, n, "<no-proc>");
		return 0;
	}
	struct nx2_proc *own = nx2_mm_owner(p);
	nx2_mutex_lock(plock(own));
	int found = 0;
	for (struct vma *v = (struct vma *)own->vmas; v; v = v->next) {
		if (pc >= v->start && pc < v->end) {
			if (v->kind == NX2_VMA_IMAGE && v->img) {
				snprintf(out, n, "%s", v->img->path[0] ? v->img->path : "<image>");
				if (off)
					*off = pc - v->img->bias;
			} else if (v->kind == NX2_VMA_STACK) {
				snprintf(out, n, "[stack]");
				if (off)
					*off = pc - v->start;
			} else if (v->kind == WDATA_JIT) {
				snprintf(out, n, "[jit]");
				if (off)
					*off = pc - v->start;
			} else if (v->kind == WDATA) {
				snprintf(out, n, "[wdata]");
				if (off)
					*off = pc - v->start;
			} else if (v->kind == NX2_VMA_SHARED) {
				snprintf(out, n, "[shared]");
				if (off)
					*off = pc - v->start;
			} else {
				snprintf(out, n, "[anon]");
				if (off)
					*off = pc - v->start;
			}
			found = 1;
			break;
		}
	}
	nx2_mutex_unlock(plock(own));
	if (!found)
		snprintf(out, n, "<unmapped>");
	return found;
}
