/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Real LKL file descriptors, no root filesystem or writable SD required. */
#include <drm/drm.h>
#include <elf.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <lkl.h>
#include "rt.h"
#include "elf/plan.h"
#include "elf/firefox.h"
#include "elf/rewrite.h"
#include "metrics.h"
#include "mm/va.h"
#include "sync/sync.h"
#include "nx2kernel.h"
#include "nx2diag.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define SHARED 1
#define PRIVATE 2
#define FIXED 16
#define ANON 32

struct object {
	Elf64_Ehdr eh;
	Elf64_Phdr ph[2];
	uint32_t code[4];
};

static struct object object(int flags)
{
	struct object o = {
		.eh = { .e_ident = {0x7f, 'E', 'L', 'F', ELFCLASS64, ELFDATA2LSB, EV_CURRENT},
			.e_type = ET_DYN, .e_machine = EM_AARCH64, .e_phoff = sizeof(Elf64_Ehdr),
			.e_phentsize = sizeof(Elf64_Phdr), .e_phnum = 1 },
		.ph = {{ .p_type = PT_LOAD, .p_flags = flags, .p_filesz = sizeof(o),
			 .p_memsz = 4096, .p_align = 65536 }},
		.code = {0xd4000001, 0xd503205f, 0xd65f03c0, 0}
	};
	return o;
}

static int empty_window(void)
{
	uint64_t used;
	int fragments;
	nx2_va_stats(NX2_VA_IMAGE, &used, &fragments);
	CHECK(!used && fragments == 1);
	return 0;
}

/* the heap beside the guest's memory without a large piece, as the graphics
 * driver leaves it after some games */
static int no_large_piece, refused;
void *__real_calloc(size_t n, size_t size);
void *__wrap_calloc(size_t n, size_t size)
{
	if (no_large_piece && n * size >= 32 << 20) {
		refused++;
		return NULL;
	}
	return __real_calloc(n, size);
}

/* The first load of a library as large as libxul.so (LibreWolf). */
static int large_first_load(void)
{
	enum { SPAN = 96 << 20 };
	struct object o = object(PF_R | PF_W);
	o.ph[0].p_memsz = SPAN;
	struct nx2h_stats before, st;
	struct nx2_image *img;
	struct { void *p; uint64_t len; } full[256];
	int blocks = 0;
	for (int round = 0; round < 2; round++) {
		int fd = lkl_sys_memfd_create("large", 0);
		CHECK(fd >= 0 && lkl_sys_pwrite64(fd, (char *)&o, sizeof(o), 0) == sizeof(o));
		nx2_image_cache_clear();
		nx2h_stats(&before);
		no_large_piece = !round;
		st = before;
		/* round 1: the guest has room for the image, not for the copy as well */
		for (uint64_t len = 512 << 20; round && len >= 8 << 20; len /= 2)
			while (blocks < 256 && st.mem_free >= SPAN + (4u << 20) + len && (full[blocks].p = nx2h_stage_alloc(len))) {
				full[blocks++].len = len;
				nx2h_stats(&st);
			}
		CHECK(!round || (st.mem_free >= SPAN + 4096 && st.mem_free < 2 * (uint64_t)SPAN));
		CHECK(!nx2_image_load_fd(fd, "large", NULL, &img));
		CHECK(img->hi - img->lo == SPAN && !memcmp((void *)img->lo, &o, sizeof(o)));
		for (uint64_t at = 4096; at < SPAN; at += 65536)
			CHECK(!*(uint64_t *)(img->lo + at));
		nx2_image_free(img);
		while (blocks--)
			nx2h_stage_free(full[blocks].p, full[blocks].len);
		blocks = 0;
		no_large_piece = 0;
		nx2h_stats(&st);
		CHECK(st.mem_used == before.mem_used);
		CHECK(!lkl_sys_close(fd));
	}
	CHECK(!refused);   /* it was not even asked */
	return empty_window();
}

static int map_error, fail_count, attempts, bad_copy;
static void *first_stage;
static uint64_t first_dst, first_len;

int __real_nx2h_image_map(uint64_t, void *, uint64_t, const struct nx2h_range *, int);
int __wrap_nx2h_image_map(uint64_t dst, void *stage, uint64_t len, const struct nx2h_range *r, int count)
{
	if (map_error) {
		if (!attempts) {
			first_stage = stage;
			first_dst = dst;
			first_len = len;
		} else if (stage == first_stage || dst != first_dst || len != first_len || memcmp(stage, first_stage, len)) {
			bad_copy = 1;
		}
		if (++attempts <= fail_count)
			return map_error;
	}
	return __real_nx2h_image_map(dst, stage, len, r, count);
}

static int restage(int fd)
{
	struct object o = object(PF_R | PF_X);
	CHECK(lkl_sys_pwrite64(fd, (char *)&o, sizeof(o), 0) == sizeof(o));
	const struct { int error, failures, calls, result; } cases[] = {
		{NX2H_EAGAIN, 1, 2, 0}, {NX2H_EAGAIN, 2, 2, -NX2_ENOMEM},
		{NX2H_EMAPS, 1, 1, -NX2_ENOMEM}, {NX2H_EINVAL, 1, 1, -NX2_EINVAL}
	};
	struct nx2h_stats before, after;
	nx2h_stats(&before);
	for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
		struct nx2_image *img = NULL;
		attempts = bad_copy = 0;
		map_error = cases[i].error;
		fail_count = cases[i].failures;
		CHECK(nx2_image_load_fd(fd, "restage", NULL, &img) == cases[i].result);
		map_error = 0;
		CHECK(attempts == cases[i].calls && !bad_copy);
		if (!cases[i].result) {
			CHECK(img && img->map_base == first_dst);
			CHECK(((struct object *)img->lo)->code[1] == 0xd503203f);
			nx2_image_free(img);
		}
		nx2h_stats(&after);
		CHECK(before.mem_used == after.mem_used && before.image_maps == after.image_maps);
		CHECK(!empty_window());
	}
	return 0;
}

/* The same for data in a reservation; refused twice, it stays reserved. */
static int commit_restage(struct nx2_proc *p)
{
	const uint64_t MB = 1 << 20;
	struct nx2h_stats before, st;
	nx2h_stats(&before);
	long r = nx2_mm_mmap(p, 0, 12 * MB, 0, PRIVATE | ANON, -1, 0);
	CHECK(r > 0);
	for (int refused = 2; refused; refused--) {
		attempts = bad_copy = 0;
		map_error = NX2H_EAGAIN;
		fail_count = refused;
		long a = nx2_mm_mmap(p, r + 4 * MB, MB, 3, PRIVATE | ANON | FIXED, -1, 0);
		map_error = 0;
		CHECK(attempts == 2 && !bad_copy && a == (refused == 2 ? -NX2_ENOMEM : (long)(r + 4 * MB)));
		nx2h_stats(&st);
		CHECK(st.mem_used == before.mem_used + (refused == 2 ? 0 : MB));
	}
	for (uint64_t i = 4 * MB; i < 5 * MB; i += 4096)
		CHECK(!((char *)r)[i]);
	memset((void *)(r + 4 * MB), 1, MB);
	CHECK(!nx2_mm_munmap(p, r, 12 * MB));
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used && st.image_maps == before.image_maps);
	return empty_window();
}

/* A program reserves twice what it needs to align it and cuts off the rest:
 * a sandbox of the browser (wasm2c_rt_mem.c) 16 GiB for 8, an arena of the C
 * library 128 MiB for 64. The rest must be free for the next one. */
static long aligned_resv(struct nx2_proc *p, uint64_t want)
{
	long r = nx2_mm_mmap(p, 0, 2 * want, 0, PRIVATE | ANON, -1, 0);
	if (r <= 0)
		return 0;
	uint64_t a = ((uint64_t)r + want - 1) & ~(want - 1), end = (uint64_t)r + 2 * want;
	if ((a > (uint64_t)r && nx2_mm_munmap(p, (uint64_t)r, a - (uint64_t)r)) ||
	    (end > a + want && nx2_mm_munmap(p, a + want, end - a - want)) ||
	    nx2_mm_mprotect(p, a, 1 << 20, 3))
		return -1;
	*(volatile char *)a = 1;
	return (long)a;
}

static int cut_reservations(struct nx2_proc *p)
{
	const uint64_t GB = 1 << 30, MB = 1 << 20;
	long box[24], arena[40];
	uint64_t used;
	int n = 0, fragments;
	while (n < 24 && (box[n] = aligned_resv(p, 8 * GB)))
		CHECK(box[n++] > 0);
	/* a window has 7 or 8 places, the last needs room for the cut */
	int windows = 1 + !!nx2h_info()->huge_hi[0] + !!nx2h_info()->huge_hi[1];
	CHECK(n >= 6 * windows && n < 24);
	nx2_va_stats(NX2_VA_IMAGE, &used, &fragments);
	CHECK(used == (uint64_t)n * 8 * GB);
	/* one in the middle goes: smaller reservations use its place */
	CHECK(!nx2_mm_munmap(p, (uint64_t)box[2], 8 * GB));
	for (int i = 0; i < 40; i++)
		CHECK((arena[i] = aligned_resv(p, 64 * MB)) > 0);
	nx2_va_stats(NX2_VA_IMAGE, &used, &fragments);
	CHECK(used <= (uint64_t)(n - 1) * 8 * GB + 40 * 80 * MB);
	for (int i = 0; i < 40; i++)
		CHECK(!nx2_mm_munmap(p, (uint64_t)arena[i], 64 * MB));
	for (int i = 0; i < n; i++)
		CHECK(i == 2 || !nx2_mm_munmap(p, (uint64_t)box[i], 8 * GB));
	CHECK(!empty_window());
	/* a hole in the middle, then the two parts */
	long r = nx2_mm_mmap(p, 0, 256 * MB, 0, PRIVATE | ANON, -1, 0);
	CHECK(r > 0 && !nx2_mm_munmap(p, (uint64_t)r + 64 * MB, 128 * MB));
	nx2_va_stats(NX2_VA_IMAGE, &used, &fragments);
	CHECK(used <= 128 * MB + 12 * MB);
	CHECK(!nx2_mm_munmap(p, (uint64_t)r, 64 * MB) && !nx2_mm_munmap(p, (uint64_t)r + 192 * MB, 64 * MB));
	return empty_window();
}

static int packing(int fd, struct nx2_proc *p)
{
	struct object o = object(PF_R | PF_X);
	CHECK(lkl_sys_write(fd, (char *)&o, sizeof(o)) == sizeof(o));
	long base = 0;
	for (int i = 0; i < 32; i++) {
		long a = nx2_mm_mmap(p, 0, 69632, 0, PRIVATE | ANON, -1, 0);
		CHECK(a > 0 && !(a % 65536));
		if (!i)
			base = a;
		CHECK(a == base + 65536 * i);
		CHECK(nx2_mm_mmap(p, a, 4096, 5, PRIVATE | FIXED, fd, 0) == a);
		struct object *loaded = (void *)a;
		CHECK(loaded->code[1] == 0xd503203f); /* WFE -> YIELD, also on cache hits */
		CHECK(nx2_dec_b_target((uint64_t)&loaded->code[0], loaded->code[0]) == (uint64_t)a + 4096);
		CHECK(!nx2_mm_munmap(p, a + 4096, 65536)); /* trim, leave the island live */
		CHECK(nx2_va_claim(NX2_VA_IMAGE, a + 4096, 4096) < 0);
	}
	nx2_mm_free_all(p);
	CHECK(!empty_window());
	long a = nx2_mm_mmap(p, 0, 8 << 20, 0, PRIVATE | ANON, -1, 0);
	CHECK(a > 0);
	CHECK(!nx2_mm_mprotect(p, a + (2 << 20), 4096, 3));
	CHECK(!nx2_mm_mprotect(p, a, 8 << 20, 3));
	nx2_mm_free_all(p);
	return empty_window();
}

/* mozjemalloc (Firefox 162 / LibreWolf): PROT_NONE chunk reservations,
 * committed and decommitted with MAP_FIXED across several pieces. */
static int jemalloc_chunks(struct nx2_proc *p)
{
	const uint64_t MB = 1 << 20;
	long r = nx2_mm_mmap(p, 0, 4 * MB, 0, PRIVATE | ANON, -1, 0);
	CHECK(r > 0);
	CHECK(nx2_mm_mmap(p, r + MB, MB, 3, PRIVATE | ANON | FIXED, -1, 0) == (long)(r + MB));   /* commit */
	memset((void *)(r + MB), 0x5a, MB);
	/* the commit made one 2 MiB piece; this crosses it and the reserved rest */
	CHECK(nx2_mm_mmap(p, r + MB, 2 * MB, 0, PRIVATE | ANON | FIXED, -1, 0) == (long)(r + MB));  /* decommit, 2 pieces */
	CHECK(nx2_mm_mmap(p, r, 3 * MB, 3, PRIVATE | ANON | FIXED, -1, 0) == r);         /* commit again */
	for (uint64_t i = 0; i < 3 * MB; i += 4096)
		CHECK(((volatile char *)r)[i] == 0 && ((volatile char *)r)[i + 4095] == 0);
	memset((void *)r, 0x33, 3 * MB);
	CHECK(nx2_mm_mmap(p, r + 3 * MB, 2 * MB, 0, PRIVATE | ANON | FIXED, -1, 0) == -NX2_ENOMEM);  /* beyond it */
	CHECK(!nx2_mm_munmap(p, r, 4 * MB));
	return empty_window();
}

/* The same allocator gives memory back in other portions than it asked for.
 * What no page of a piece needs any more must return to the host, and what is
 * committed again must read as zeros. */
static int jemalloc_release(struct nx2_proc *p)
{
	const uint64_t MB = 1 << 20;
	const int fixed = PRIVATE | ANON | FIXED;
	struct nx2h_stats before, st;
	nx2h_stats(&before);

	/* a huge block with a guard page: decommitted, then used again in parts */
	long r = nx2_mm_mmap(p, 0, 64 * MB, 0, PRIVATE | ANON, -1, 0);
	CHECK(r > 0);
	CHECK(nx2_mm_mmap(p, r, 64 * MB - 4096, 3, fixed, -1, 0) == r);
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used + 64 * MB);
	memset((void *)r, 0x5a, 64 * MB - 4096);
	CHECK(nx2_mm_mmap(p, r, 64 * MB, 0, fixed, -1, 0) == r);
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used && st.image_maps == before.image_maps);
	CHECK(nx2_mm_mmap(p, r + 5 * MB, MB, 3, fixed, -1, 0) == (long)(r + 5 * MB));
	for (uint64_t i = 5 * MB; i < 6 * MB; i++)
		CHECK(!((volatile char *)r)[i]);
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used + MB);
	/* the freed rest was joined again: one commit, one piece */
	int maps = st.image_maps;
	CHECK(nx2_mm_mmap(p, r + 8 * MB, 40 * MB, 3, fixed, -1, 0) == (long)(r + 8 * MB));
	nx2h_stats(&st);
	CHECK(st.image_maps == maps + 1);
	memset((void *)(r + 8 * MB), 0x11, 40 * MB);

	/* munmap in parts: the tail first, then what is left of the piece */
	CHECK(!nx2_mm_munmap(p, r + 20 * MB, 44 * MB));
	CHECK(((volatile char *)r)[20 * MB - 1] == 0x11 && ((volatile char *)r)[8 * MB] == 0x11);
	CHECK(!nx2_mm_munmap(p, r + 8 * MB, 12 * MB));
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used + MB);
	CHECK(!nx2_mm_munmap(p, r, 8 * MB));
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used && st.image_maps == before.image_maps);
	CHECK(!empty_window());

	/* many small chunks: some stay mapped for the next commits, not all */
	long c[80];
	for (int i = 0; i < 80; i++) {
		c[i] = nx2_mm_mmap(p, 0, MB, 0, PRIVATE | ANON, -1, 0);
		CHECK(c[i] > 0 && nx2_mm_mmap(p, c[i], MB - 4096, 3, fixed, -1, 0) == c[i]);
		memset((void *)c[i], 0x40 + i, MB - 4096);
	}
	for (int i = 0; i < 80; i++)
		CHECK(nx2_mm_mmap(p, c[i], MB, 0, fixed, -1, 0) == c[i]);
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used + 32 * MB);
	for (int i = 0; i < 80; i++) {
		CHECK(nx2_mm_mmap(p, c[i], MB - 4096, 3, fixed, -1, 0) == c[i]);
		for (uint64_t k = 0; k < MB - 4096; k += 512)
			CHECK(!((volatile char *)c[i])[k]);
		((char *)c[i])[MB - 4097] = 7;
	}
	for (int i = 0; i < 80; i++)
		CHECK(((char *)c[i])[MB - 4097] == 7);
	nx2_mm_free_all(p);
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used && st.image_maps == before.image_maps);
	CHECK(!empty_window());

	/* glibc's arenas grow by mprotect: contents stay, new pages are zero,
	 * also those that were given back in between */
	r = nx2_mm_mmap(p, 0, 16 * MB, 0, PRIVATE | ANON, -1, 0);
	CHECK(r > 0 && !nx2_mm_mprotect(p, r, 8192, 3));
	char *b = (void *)r;
	memset(b, 0x22, 8192);
	CHECK(!nx2_mm_mprotect(p, r + 4096, 3 * 4096, 3));
	CHECK(b[0] == 0x22 && b[8191] == 0x22 && !b[8192] && !b[4 * 4096 - 1]);
	memset(b, 0x23, 4 * 4096);
	CHECK(nx2_mm_mmap(p, r + 4096, 4096, 0, fixed, -1, 0) == r + 4096);
	CHECK(!nx2_mm_mprotect(p, r, 4 * 4096, 3));
	CHECK(b[4095] == 0x23 && !b[4096] && !b[8191] && b[8192] == 0x23);

	/* fork: the child uses pages the parent does not, and gives others back */
	void *snap = nx2_mm_snapshot(p);
	CHECK(snap);
	p->borrowed_by = 1;
	CHECK(!nx2_mm_mprotect(p, r, MB, 3));
	memset(b, 0x77, MB);
	CHECK(nx2_mm_mmap(p, r, 4096, 0, fixed, -1, 0) == r);
	p->borrowed_by = 0;
	nx2_mm_restore(snap);
	CHECK(b[0] == 0x23 && b[4095] == 0x23 && !b[4096] && b[8192] == 0x23);
	CHECK(!nx2_mm_mprotect(p, r, 2 * MB, 3));
	CHECK(b[0] == 0x23 && !b[4 * 4096] && !b[MB - 1] && !b[MB] && !b[2 * MB - 1]);
	CHECK(!nx2_mm_munmap(p, r, 16 * MB));
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used && st.image_maps == before.image_maps);
	return empty_window();
}

/* A fork child divides its parent's areas and ends: the parent keeps them. */
static int child_divides(struct nx2_proc *p)
{
	const uint64_t MB = 1 << 20;
	const int fixed = PRIVATE | ANON | FIXED;
	struct nx2h_stats before, st;
	nx2h_stats(&before);
	long d = nx2_mm_mmap(p, 0, 2 * MB, 3, PRIVATE | ANON, -1, 0), r = nx2_mm_mmap(p, 0, 12 * MB, 0, PRIVATE | ANON, -1, 0);
	CHECK(d > 0 && r > 0);
	memset((void *)d, 0x31, 2 * MB);
	CHECK(nx2_mm_mmap(p, r, MB, 3, fixed, -1, 0) == r);
	memset((void *)r, 0x32, MB);
	void *snap = nx2_mm_snapshot(p);
	CHECK(snap);
	p->borrowed_by = 1;
	CHECK(!nx2_mm_mprotect(p, d + MB, 4096, 1) && !nx2_mm_mprotect(p, d + MB, 4096, 3));
	CHECK(nx2_mm_mmap(p, r + 4 * MB, MB, 3, fixed, -1, 0) == (long)(r + 4 * MB));
	memset((void *)(r + 4 * MB), 0x33, MB);
	long own = nx2_mm_mmap(p, 0, MB, 3, PRIVATE | ANON, -1, 0);
	CHECK(own > 0);
	p->borrowed_by = 0;
	nx2_mm_restore(snap);
	/* the data block is whole and the reservation has no hole */
	for (uint64_t i = 0; i < 2 * MB; i += 4096)
		CHECK(((char *)d)[i] == 0x31);
	CHECK(!nx2_mm_mprotect(p, d, 2 * MB, 3) && ((char *)r)[MB - 1] == 0x32);
	CHECK(nx2_mm_mmap(p, r + MB, 11 * MB, 3, fixed, -1, 0) == (long)(r + MB));
	for (uint64_t i = MB; i < 12 * MB; i += 4096)
		CHECK(!((char *)r)[i]);
	CHECK(!nx2_mm_munmap(p, r, 12 * MB) && !nx2_mm_munmap(p, d, 2 * MB));
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used && st.image_maps == before.image_maps);
	return empty_window();
}

/* Any order of commits, decommits, unmaps, growing by mprotect, and a fork
 * child taking turns with its parent on one reservation (share.c), against a
 * plain model of what Linux would show either of them. */
static int reservation_model(struct nx2_proc *p, unsigned seed)
{
	enum { PAGES = 1536, RESERVED = 256, GONE = 257 };   /* else the value in the page */
	static short view[2][PAGES];
	const int fixed = PRIVATE | ANON | FIXED;
	struct nx2h_stats before, st;
	nx2h_stats(&before);
	long r = nx2_mm_mmap(p, 0, PAGES * 4096L, 0, PRIVATE | ANON, -1, 0);
	CHECK(r > 0);
	for (int i = 0; i < PAGES; i++)
		view[0][i] = RESERVED;
	void *other = NULL;   /* the stash of the one that is not in place */
	int child = 0;
#define RND(n) ((int)((seed = seed * 1103515245u + 12345u) >> 8) % (n))
#define PAGE_IS(i, x) (((unsigned char *)r)[(i) * 4096L] == (x) && ((unsigned char *)r)[(i) * 4096L + 2047] == (x) && \
		       ((unsigned char *)r)[(i) * 4096L + 4095] == (x))
	for (int step = 0; step < 500; step++) {
		short *m = view[child];
		int span = RND(5) ? RND(40) + 1 : RND(900) + 1, lo = RND(PAGES - span), hi = lo + span, gone = 0;
		if (!RND(3))
			lo &= ~255, hi = (hi + 255) & ~255;
		long a = r + lo * 4096L, len = (hi - lo) * 4096L;
		for (int i = lo; i < hi; i++)
			gone |= m[i] == GONE;
		int op = RND(18);
		if (op < 5 && !gone) {
			CHECK(nx2_mm_mmap(p, a, len, 3, fixed, -1, 0) == a);
			for (int i = lo; i < hi; i++)
				m[i] = 0;
		} else if (op < 9 && !gone) {
			CHECK(nx2_mm_mmap(p, a, len, 0, fixed, -1, 0) == a);
			for (int i = lo; i < hi; i++)
				m[i] = RESERVED;
		} else if (op < 12 && !gone) {
			CHECK(!nx2_mm_mprotect(p, a, len, 3));
			for (int i = lo; i < hi; i++)
				m[i] = m[i] == RESERVED ? 0 : m[i];
		} else if (op == 12 && !other && step > 200) {
			CHECK(!nx2_mm_munmap(p, a, len));
			for (int i = lo; i < hi; i++)
				m[i] = GONE;
		} else if (op == 13 && !other) {               /* fork: the child goes on */
			CHECK(other = nx2_mm_snapshot(p));
			memcpy(view[1], view[0], sizeof(view[0]));
			p->borrowed_by = child = 1;
		} else if (op > 13 && op < 17 && other) {      /* the other one's turn */
			void *stash = nx2_mm_snapshot(p);
			CHECK(stash);
			nx2_mm_swap_restore(p, other);
			other = stash;
			child = !child;
		} else if (op == 17 && other && !RND(3)) {     /* the child ends */
			if (child && RND(2))
				nx2_mm_swap_restore(p, other);
			else if (child)
				nx2_mm_restore(other);
			else
				nx2_mm_swap_free(other);
			other = NULL;
			p->borrowed_by = child = 0;
		}
		m = view[child];
		for (int i = lo; i < hi; i++)
			if (m[i] < RESERVED) {
				CHECK(PAGE_IS(i, m[i]));
				if (RND(2))
					memset((char *)r + i * 4096L, m[i] = RND(255) + 1, 4096);
			}
		for (int i = step % 8; i < PAGES; i += step % 16 ? 97 : 1)
			CHECK(m[i] >= RESERVED || PAGE_IS(i, m[i]));
	}
	if (other)
		nx2_mm_swap_free(other);
	p->borrowed_by = 0;
#undef RND
#undef PAGE_IS
	CHECK(!nx2_mm_munmap(p, r, PAGES * 4096L));
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used && st.image_maps == before.image_maps);
	return empty_window();
}

static int changes(int fd)
{
	CHECK(nx2_load.plan_hits == 31 && nx2_load.plan_misses == 1);
	struct object o = object(PF_R | PF_X);
	o.code[0] = o.code[1] = NX2_INSN_NOP;
	CHECK(lkl_sys_pwrite64(fd, (char *)&o, sizeof(o), 0) == sizeof(o));
	struct nx2_image *img;
	CHECK(!nx2_image_load_fd(fd, "changed", NULL, &img));
	CHECK(!img->nsites && img->map_len == 4096 && nx2_load.plan_misses == 2);
	nx2_image_free(img);
	o.ph[0].p_filesz = 4097;
	CHECK(lkl_sys_pwrite64(fd, (char *)&o, sizeof(o), 0) == sizeof(o));
	CHECK(nx2_image_load_fd(fd, "invalid", NULL, &img) == -NX2_ENOEXEC);
	struct nx2_plan plan = {0};
	struct nx2_file_key key = {0};
	for (int i = 0; i < 5000; i++) {
		key.ino = i;
		nx2_plan_store(&key, 1, &plan);
	}
	CHECK(nx2_load.plan_bytes <= (2 << 20) && nx2_plan_lookup(&key, 1, &plan));
	key.ino = 0;
	CHECK(!nx2_plan_lookup(&key, 1, &plan));
	nx2_image_cache_clear();
	CHECK(!nx2_load.plan_bytes);
	return empty_window();
}

static int sharing(int fd, struct nx2_proc *p)
{
	struct object o = object(PF_R);
	struct nx2_mutex lock = {0};
	struct nx2_proc q = { .lock = &lock };
	CHECK(!nx2_mm_init_proc(&q));
	CHECK(lkl_sys_pwrite64(fd, (char *)&o, sizeof(o), 0) == sizeof(o));
	long a = nx2_mm_mmap(p, 0, 4096, 1, PRIVATE, fd, 0);
	long b = nx2_mm_mmap(&q, 0, 4096, 1, PRIVATE, fd, 0);
	CHECK(a > 0 && b == a && p->images != q.images && p->images->shared);
	CHECK(nx2_load.ro_hits == 1);
	struct nx2h_stats st;
	nx2h_stats(&st);
	CHECK(st.image_maps == 1);
	CHECK(nx2_mm_mprotect(&q, b, 4096, 3) == -NX2_EACCES);
	CHECK(nx2_mm_mmap(&q, b, 4096, 3, PRIVATE | ANON | FIXED, -1, 0) == -NX2_EACCES);
	long c = nx2_mm_mmap(p, 0, 4096, 1, PRIVATE, fd, 0);
	CHECK(c > 0 && c != a);
	CHECK(!nx2_mm_munmap(p, c, 4096));
	long r = nx2_mm_mmap(p, 0, 4096, 0, PRIVATE | ANON, -1, 0);
	CHECK(r > 0 && r != a && nx2_mm_mmap(p, r, 4096, 1, PRIVATE | FIXED, fd, 0) == r);
	CHECK(!p->images->shared);
	nx2_mm_free_all(p);
	CHECK(!memcmp((void *)b, &o, sizeof(o)));
	/* Replacing file data leaves the live reference intact. */
	o.code[0]++;
	CHECK(lkl_sys_pwrite64(fd, (char *)&o, sizeof(o), 0) == sizeof(o));
	a = nx2_mm_mmap(p, 0, 4096, 1, PRIVATE, fd, 0);
	CHECK(a > 0 && a != b && !memcmp((void *)a, &o, sizeof(o)));
	nx2_mm_free_all(&q);
	nx2_mm_free_all(p);
	CHECK(!empty_window());

	/* Executable or writable LOADs and dynamic relocations stay private. */
	for (int i = 0; i < 3; i++) {
		o = object(i == 0 ? PF_R | PF_X : i == 1 ? PF_R | PF_W : PF_R);
		if (i == 2) {
			o.eh.e_phnum = 2;
			o.ph[1] = (Elf64_Phdr){ .p_type = PT_DYNAMIC, .p_filesz = sizeof(Elf64_Dyn),
				.p_memsz = sizeof(Elf64_Dyn), .p_vaddr = offsetof(struct object, code) };
			Elf64_Dyn d = { .d_tag = DT_RELA };
			memcpy(o.code, &d, sizeof(d));
		}
		CHECK(lkl_sys_pwrite64(fd, (char *)&o, sizeof(o), 0) == sizeof(o));
		int prot = i == 0 ? 5 : i == 1 ? 3 : 1;
		a = nx2_mm_mmap(p, 0, 4096, prot, PRIVATE, fd, 0);
		b = nx2_mm_mmap(&q, 0, 4096, prot, PRIVATE, fd, 0);
		CHECK(a > 0 && b > 0 && a != b && !p->images->shared && !q.images->shared);
		if (i == 1) {
			*(int *)(a + 512) = 42;
			CHECK(!*(int *)(b + 512));
		}
		nx2_mm_free_all(p);
		nx2_mm_free_all(&q);
		CHECK(!empty_window());
	}
	nx2h_stats(&st);
	CHECK(!st.image_maps && nx2_load.ro_hits == 1);
	return 0;
}

/* A DMA-BUF must trigger Mesa's DRM mapping fallback. A KWin feedback
 * memfd is ordinary shared memory, even when its name contains "dmabuf". */
static int graphics_buffers(struct nx2_proc *p)
{
	int mem = lkl_sys_memfd_create("kwin-dmabuf-feedback-table", 0);
	CHECK(mem >= 0 && lkl_sys_write(mem, "abc", 3) == 3);
	long addr = nx2_mm_mmap(p, 0, 4096, 1, SHARED, mem, 0);
	CHECK(addr > 0 && !memcmp((void *)addr, "abc", 3));
	CHECK(!nx2_mm_munmap(p, addr, 4096));
	lkl_sys_close(mem);

	long rc = lkl_sys_mkdir("/dev", 0755);
	CHECK(!rc || rc == -LKL_EEXIST);
	CHECK(!lkl_sys_mount("devtmpfs", "/dev", "devtmpfs", 0, NULL));
	int card = lkl_sys_open("/dev/dri/card0", LKL_O_RDWR, 0);
	CHECK(card >= 0);
	struct drm_mode_create_dumb buf = { .width = 64, .height = 64, .bpp = 32 };
	CHECK(!lkl_sys_ioctl(card, DRM_IOCTL_MODE_CREATE_DUMB, (unsigned long)&buf));
	struct drm_prime_handle prime = { .handle = buf.handle, .flags = LKL_O_RDWR };
	CHECK(!lkl_sys_ioctl(card, DRM_IOCTL_PRIME_HANDLE_TO_FD, (unsigned long)&prime));
	CHECK(nx2_mm_mmap(p, 0, buf.size, 3, SHARED, prime.fd, 0) == -NX2_EINVAL);
	lkl_sys_close(prime.fd);
	lkl_sys_close(card);
	return 0;
}

/* A parent and up to two fork children take turns on ordinary data areas, and
 * whoever is in place changes rights and contents of any part (mprotect,
 * MAP_FIXED), makes an area of its own, forks or ends: against a plain model
 * of what Linux would show each of them. */
static int data_model(struct nx2_proc *p, unsigned seed)
{
	enum { PAGES = 700, OWN = 24, ALL = PAGES + OWN, MEMBERS = 3 };
	static struct { short value[ALL]; signed char prot[ALL]; } view[MEMBERS], *m;   /* prot -1: not known to it */
	const int fixed = PRIVATE | ANON | FIXED;
	struct nx2h_stats before, st;
	nx2h_stats(&before);
	void *stash[MEMBERS] = { NULL };
	int saved[MEMBERS], alive[MEMBERS] = { 1 }, t = 0, members = 1, own_made = 0, pipes[2], zero = open("/dev/zero", O_RDONLY);
	long area = nx2_mm_mmap(p, 0, PAGES * 4096L, 3, PRIVATE | ANON, -1, 0), own = 0;
	CHECK(area > 0 && zero >= 0 && !pipe(pipes));
	for (int i = 0; i < ALL; i++) {
		view[0].value[i] = 0;
		view[0].prot[i] = i < PAGES ? 3 : -1;
	}
#define RND(n) ((int)((seed = seed * 1103515245u + 12345u) >> 8) % (n))
#define AT(i) ((unsigned char *)((i) < PAGES ? area + (i) * 4096L : own + ((i) - PAGES) * 4096L))
#define PAGE_IS(i, x) (AT(i)[0] == (x) && AT(i)[2047] == (x) && AT(i)[4095] == (x))
	for (int step = 1; step < 600; step++) {
		m = &view[t];
		int mine = m->prot[PAGES] >= 0 && !RND(5), from = mine ? PAGES : 0, room = mine ? OWN : PAGES;
		int span = RND(4) ? RND(20) + 1 : RND(room) + 1;
		if (span > room)
			span = room;
		int lo = from + RND(room - span + 1), hi = lo + span, op = RND(20);
		static const int rights[] = { 0, 1, 3, 3 };
		int prot = rights[RND(4)];
		if (op < 5) {
			CHECK(!nx2_mm_mprotect(p, (uint64_t)AT(lo), span * 4096L, prot));
			for (int i = lo; i < hi; i++)
				m->prot[i] = (signed char)prot;
		} else if (op < 9) {
			CHECK(nx2_mm_mmap(p, (uint64_t)AT(lo), span * 4096L, prot, fixed, -1, 0) == (long)AT(lo));
			for (int i = lo; i < hi; i++) {
				m->prot[i] = (signed char)prot;
				m->value[i] = 0;
			}
		} else if (op < 11 && members < MEMBERS) {      /* fork: the child goes on */
			int c = alive[1] ? 2 : 1;
			CHECK(stash[t] = nx2_mm_snapshot(p));
			saved[t] = step;
			view[c] = view[t];
			alive[c] = 1;
			members++;
			p->borrowed_by++;
			t = c;
		} else if (op < 16 && members > 1) {            /* another one's turn */
			int o = (t + 1 + RND(2)) % MEMBERS;
			if (!alive[o])
				o = (2 * MEMBERS - o - t) % MEMBERS;
			CHECK(stash[t] = nx2_mm_snapshot(p));
			saved[t] = step;
			nx2_mm_swap_restore(p, stash[o]);
			stash[o] = NULL;
			t = o;
		} else if (op == 16 && members > 1 && !RND(3)) { /* a child ends, in place or not */
			int c = t ? t : alive[1] ? 1 : 2, o = members == 2 ? 0 : RND(2) ? 0 : 3 - c;
			if (c != t) {
				nx2_mm_swap_free(stash[c]);
			} else {
				if (members > 2 || RND(2)) {
					nx2_mm_swap_restore(p, stash[o]);
				} else {
					nx2_mm_restore(stash[o]);   /* the older way: what the child made goes */
					if (own && own_made > saved[o])
						own = 0;
				}
				stash[o] = NULL;
				t = o;
			}
			stash[c] = NULL;
			alive[c] = 0;
			members--;
			p->borrowed_by--;
		} else if (op == 17 && !own) {
			CHECK((own = nx2_mm_mmap(p, 0, OWN * 4096L, 3, PRIVATE | ANON, -1, 0)) > 0);
			own_made = step;
			for (int i = PAGES; i < ALL; i++) {
				m->prot[i] = 3;
				m->value[i] = 0;
			}
		}
		m = &view[t];
		for (int i = lo; i < hi; i++)
			if (m->prot[i] == 3 && RND(2))
				memset(AT(i), m->value[i] = RND(255) + 1, 4096);
		for (int i = 0; i < ALL; i++)
			CHECK(m->prot[i] <= 0 || PAGE_IS(i, m->value[i]));
		for (int k = 0; k < 24; k++) {   /* refused what the rights do not allow */
			int i = k < 12 ? RND(ALL) : lo + RND(span);
			char c;
			if (!m->prot[i])
				CHECK(write(pipes[1], AT(i), 1) == -1);
			else if (m->prot[i] == 1)
				CHECK(write(pipes[1], AT(i), 1) == 1 && read(pipes[0], &c, 1) == 1 && read(zero, AT(i), 1) == -1);
		}
	}
	for (int i = 0; i < MEMBERS; i++)
		if (stash[i])
			nx2_mm_swap_free(stash[i]);
	p->borrowed_by = 0;
#undef RND
#undef AT
#undef PAGE_IS
	close(zero);
	close(pipes[0]);
	close(pipes[1]);
	CHECK(!p->views && !nx2_mm_munmap(p, area, PAGES * 4096L) && (!own || !nx2_mm_munmap(p, own, OWN * 4096L)));
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used);
	return empty_window();
}

static int write_elf(const char *path, const uint32_t insns[4])
{
	struct object o = object(PF_R | PF_X);
	o.eh.e_entry = __builtin_offsetof(struct object, code);
	memcpy(o.code, insns, sizeof(o.code));
	int fd = (int)lkl_sys_open(path, LKL_O_WRONLY | LKL_O_CREAT | LKL_O_TRUNC, 0755);
	if (fd < 0)
		return -1;
	long w = lkl_sys_write(fd, (char *)&o, sizeof(o));
	lkl_sys_close(fd);
	return w == (long)sizeof(o) ? 0 : -1;
}

static int sparse_snapshot(struct nx2_proc *p)
{
	const long len = (8 << 20) + 4096;
	long addr = nx2_mm_mmap(p, 0, len, 3, PRIVATE | ANON, -1, 0);
	CHECK(addr > 0);
	unsigned char *buf = (void *)addr;
	buf[0] = 33;
	buf[len - 1] = 42;
	for (int swap = 0; swap < 2; swap++) {
		void *snap = nx2_mm_snapshot(p);
		CHECK(snap);
		memset(buf, 99, len);
		if (swap)
			nx2_mm_swap_restore(p, snap);
		else
			nx2_mm_restore(snap);
		CHECK(buf[0] == 33 && buf[len - 1] == 42);
		for (long i = 1; i < len - 1; i++)
			CHECK(!buf[i]);
	}
	CHECK(!nx2_mm_munmap(p, addr, len));
	return 0;
}

static int nursery(struct nx2_proc *p)
{
	const long mb = 1 << 20;
	struct nx2h_stats before, st;
	nx2h_stats(&before);
	long addr = nx2_mm_nursery_reserve(p);
	CHECK(addr && !(addr % (2 * mb)));
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used);
	CHECK(!nx2_mm_gc_commit(p, addr + 1, 4096));
	CHECK(!nx2_mm_gc_commit(p, addr + 128 * mb, 4096));
	CHECK(nx2_mm_gc_commit(p, addr, 256 << 10));
	CHECK(nx2_mm_gc_commit(p, addr + 64 * mb, 4096));
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used + 4 * mb);
	char *b = (void *)addr;
	b[0] = 11;
	b[64 * mb] = 22;
	CHECK(nx2_mm_gc_commit(p, addr + (256 << 10), 3 * mb));
	CHECK(nx2_mm_gc_commit(p, addr + 128 * mb - 4096, 4096));
	b[128 * mb - 1] = 33;
	b[2 * mb - 1] = b[2 * mb] = b[2 * mb + 4096] = 44;
	CHECK(nx2_mm_madvise(p, addr + 1, 4096, 4) == -NX2_EINVAL);
	CHECK(!nx2_mm_madvise(p, addr + 2 * mb - 4096, 4097, 4));
	CHECK(!b[2 * mb - 1] && !b[2 * mb] && b[2 * mb + 4096] == 44);
	CHECK(b[0] == 11 && b[64 * mb] == 22 && b[128 * mb - 1] == 33);
	CHECK(!nx2_mm_munmap(p, addr, 128 * mb));
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used && st.image_maps == before.image_maps);
	/* A same-sized, unrelated mmap is always fully writable. */
	addr = nx2_mm_mmap(p, 0, 128 * mb, 3, PRIVATE | ANON, -1, 0);
	CHECK(addr > 0);
	((char *)addr)[128 * mb - 1] = 55;
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used + 128 * mb);
	CHECK(!nx2_mm_munmap(p, addr, 128 * mb));
	return empty_window();
}

static int file_of(const char *path, int seed, uint64_t len)
{
	static char buf[65536];
	int fd = lkl_sys_open(path, LKL_O_RDWR | LKL_O_CREAT | LKL_O_TRUNC, 0644);
	for (uint64_t i = 0; fd >= 0 && i < len; i += sizeof(buf)) {
		uint64_t n = len - i < sizeof(buf) ? len - i : sizeof(buf);
		memset(buf, seed + (int)(i >> 16), n);
		if (lkl_sys_write(fd, buf, n) != (long)n)
			return -1;
	}
	return fd;
}

/* Large read-only files below /usr exist once for all processes. */
static int common_files(struct nx2_proc *p)
{
	const uint64_t MB = 1 << 20, len = 3 * MB + 5000, map = 3 * MB + 8192;
	struct nx2h_stats before, st;
	struct nx2_mutex lock = {0}, lock3 = {0};
	struct nx2_proc q = { .lock = &lock, .pid = 222 }, r = { .lock = &lock3, .pid = 333 };
	CHECK(!nx2_mm_init_proc(&q) && !nx2_mm_init_proc(&r));
	lkl_sys_mkdir("/proc", 0755);
	lkl_sys_mount("proc", "/proc", "proc", 0, NULL);
	lkl_sys_mkdir("/usr", 0755);
	int fd = file_of("/usr/omni.ja", 1, len), other = file_of("/omni.ja", 1, len);
	CHECK(fd >= 0 && other >= 0);
	nx2h_stats(&before);
	long a = nx2_mm_mmap(p, 0, len, 1, PRIVATE, fd, 0);
	long b = nx2_mm_mmap(&q, 0, len, 1, PRIVATE, fd, 0);
	CHECK(a > 0 && b == a);
	CHECK(((char *)a)[0] == 1 && ((char *)a)[3 * MB + 4999] == 49 && !((char *)a)[3 * MB + 5000]);
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used + map);
	/* a second mapping in the same process has an address of its own */
	long c = nx2_mm_mmap(p, 0, len, 1, PRIVATE, fd, 0);
	CHECK(c > 0 && c != a && !memcmp((void *)c, (void *)a, map));
	CHECK(!nx2_mm_munmap(p, c, len));
	/* small, writable, other offsets, other places: private as before */
	long d = nx2_mm_mmap(&q, 0, len, 3, PRIVATE, fd, 0), e = nx2_mm_mmap(&q, 0, MB, 1, PRIVATE, fd, MB);
	long f = nx2_mm_mmap(p, 0, len, 1, PRIVATE, other, 0), g = nx2_mm_mmap(&q, 0, len, 1, PRIVATE, other, 0);
	CHECK(d > 0 && d != a && e > 0 && e != a + (long)MB && *(char *)e == 17 && f > 0 && g > 0 && f != g);
	*(char *)d = 99;
	/* nobody may change what another one reads */
	CHECK(nx2_mm_mprotect(&q, b, 4096, 3) < 0);
	CHECK(nx2_mm_mmap(&q, b, 4096, 3, PRIVATE | ANON | FIXED, -1, 0) < 0);
	CHECK(!nx2_mm_mprotect(&q, b, 4096, 0) && *(char *)a == 1);
	CHECK(!nx2_mm_mprotect(&q, b, 4096, 1));
	CHECK(!nx2_mm_munmap(&q, b + (long)MB, MB) && ((char *)a)[MB] == 17);
	nx2_mm_free_all(p);
	CHECK(*(char *)b == 1 && ((char *)b)[2 * MB] == 33);
	/* alone it is an ordinary private mapping */
	CHECK(!nx2_mm_mprotect(&q, b, 4096, 3));
	*(char *)b = 55;
	a = nx2_mm_mmap(p, 0, len, 1, PRIVATE, fd, 0);
	CHECK(a > 0 && a != b && *(char *)a == 1 && *(char *)b == 55);
	nx2_mm_free_all(&q);
	/* a new file of the same name is another file */
	CHECK(!lkl_sys_unlink("/usr/omni.ja"));
	int fd2 = file_of("/usr/omni.ja", 5, len);
	CHECK(fd2 >= 0);
	b = nx2_mm_mmap(&q, 0, len, 1, PRIVATE, fd2, 0);
	CHECK(b > 0 && b != a && *(char *)a == 1 && *(char *)b == 5);
	nx2_mm_free_all(p);
	nx2_mm_free_all(&q);
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used);

	/* a process that keeps the address of a discarded block there */
	a = nx2_mm_mmap(p, 0, 8 * MB, 3, PRIVATE | ANON, -1, 0);
	CHECK(a > 0 && nx2_mm_mmap(p, a, 8 * MB, 0, PRIVATE | ANON | FIXED, -1, 0) == a);
	b = nx2_mm_mmap(&q, 0, len, 1, PRIVATE, fd2, 0);
	c = nx2_mm_mmap(p, 0, len, 1, PRIVATE, fd2, 0);
	d = nx2_mm_mmap(&r, 0, len, 1, PRIVATE, fd2, 0);
	CHECK(b >= a && b < a + 8 * (long)MB);   /* the case is really met */
	CHECK(c > 0 && (c >= a + 8 * (long)MB || c + (long)map <= a) && d == b);
	CHECK(*(char *)b == 5 && *(char *)c == 5);
	nx2_mm_free_all(p);
	nx2_mm_free_all(&q);
	CHECK(((char *)d)[MB] == 21);
	nx2_mm_free_all(&r);
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used);
	lkl_sys_close(fd);
	lkl_sys_close(fd2);
	lkl_sys_close(other);
	return empty_window();
}

static int decommit(struct nx2_proc *p)
{
	const long len = 2 << 20, flags = PRIVATE | ANON | FIXED;
	struct nx2h_stats before, st;
	struct nx2_mutex lock = {0};
	struct nx2_proc q = { .lock = &lock, .pid = 222 };
	CHECK(!nx2_mm_init_proc(&q));
	nx2h_stats(&before);
	long a = nx2_mm_mmap(p, 0, len, 3, PRIVATE | ANON, -1, 0);
	CHECK(a > 0);
	char *b = (void *)a;
	b[0] = 7;
	b[len - 1] = 9;
	CHECK(!nx2_mm_mprotect(p, a, len, 0));
	CHECK(!nx2_mm_mprotect(p, a, len, 3));
	CHECK(b[0] == 7 && b[len - 1] == 9);
	CHECK(nx2_mm_mmap(p, a + len / 2, len / 2, 0, flags, -1, 0) == a + len / 2);
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used + len && b[0] == 7);
	CHECK(nx2_mm_mmap(p, a, len / 2, 0, flags, -1, 0) == a);
	nx2h_stats(&st);
	CHECK(st.mem_used == before.mem_used);
	long other = nx2_mm_mmap(p, 0, len, 3, PRIVATE | ANON, -1, 0);
	long sh = nx2_mm_mmap(p, 0, len, 3, SHARED | ANON, -1, 0);
	CHECK(other > 0 && other != a && sh > 0 && sh != a);
	/* A different process may use the backing. Failed exact reclaim, a
	 * repeated discard, MADV_DONTNEED and partial munmap must not write it. */
	CHECK(nx2_mm_mmap(&q, 0, len, 3, PRIVATE | ANON, -1, 0) == a);
	b[0] = 88;
	b[len - 1] = 77;
	CHECK(nx2_mm_mmap(p, a, len, 3, flags, -1, 0) == -NX2_ENOMEM);
	CHECK(nx2_mm_mprotect(p, a, 4096, 3) == -NX2_ENOMEM);
	CHECK(nx2_mm_mmap(p, a, len, 0, flags, -1, 0) == a);
	CHECK(!nx2_mm_madvise(p, a, len, 4));
	CHECK(b[0] == 88 && b[len - 1] == 77);
	nx2_mm_free_all(&q);
	CHECK(!nx2_mm_mprotect(p, a, 4096, 3));
	CHECK(!b[0]);
	b[0] = 99;
	CHECK(nx2_mm_mmap(p, a + 4096, len - 4096, 3, flags, -1, 0) == a + 4096);
	CHECK(b[0] == 99 && !b[len - 1]);
	CHECK(nx2_mm_mmap(p, a, len, 0, flags, -1, 0) == a);
	CHECK(nx2_mm_mmap(&q, 0, len, 3, PRIVATE | ANON, -1, 0) == a);
	b[0] = 42;
	CHECK(!nx2_mm_munmap(p, a + 4096, 4096));
	nx2_mm_free_all(p);
	CHECK(b[0] == 42);
	nx2_mm_free_all(&q);
	nx2h_stats(&st);
	CHECK(before.mem_used == st.mem_used);
	return empty_window();
}

static int fault_isolation(void)
{
	/* LKL's host task starts with SIGCHLD ignored; set SIG_DFL so wait4 reaps children. */
	struct { uint64_t h, f, m; } dfl = { 0, 0, 0 };
	long sa[6] = { 17, (long)&dfl, 0, 8, 0, 0 };
	lkl_syscall(134, sa);

	/* mov x0, #0x10; str wzr, [x0]; b . */
	static const uint32_t segv_code[4] = { 0xd2800200u, 0xb900001fu, 0x14000000u, 0 };
	/* udf #0; b . */
	static const uint32_t ill_code[4] = { 0x00000000u, 0x14000000u, 0, 0 };
	/* mov x0, #0; mov x8, #94 (exit_group); svc #0 */
	static const uint32_t ok_code[4] = { 0xd2800000u, 0xd2800bc8u, 0xd4000001u, 0 };
	CHECK(!write_elf("/crash_segv", segv_code));
	CHECK(!write_elf("/crash_ill", ill_code));
	CHECK(!write_elf("/ok_survivor", ok_code));

	char *envp[] = { NULL };
	char *a1[] = { "/crash_segv", NULL };
	long p1 = nx2_spawn("/crash_segv", a1, envp);
	CHECK(p1 > 0);
	int st1 = 0;
	CHECK(nx2_wait_child(p1, &st1, 0) == p1);
	CHECK((st1 & 0x7f) == 11);
	static char report[96 * 1152];
	nx2diag_ring_snapshot(report, sizeof(report));
	CHECK(strstr(report, "exe=crash_segv") && strstr(report, "far=0x10") && strstr(report, "sig=11"));

	/* mprotect(0x10, ..., ...) fails, then UDF. The completed call and
	 * its argument must survive even after cur_nr returned to -1. */
	static const uint32_t vm_ill[] = { 0xd2800200u, 0xd2801c48u, 0xd4000001u, 0 };
	CHECK(!write_elf("/vm_ill", vm_ill));
	char *avm[] = { "/vm_ill", NULL };
	long pv = nx2_spawn("/vm_ill", avm, envp);
	int sv = 0;
	CHECK(pv > 0 && nx2_wait_child(pv, &sv, 0) == pv && (sv & 0x7f) == 4);
	nx2diag_ring_snapshot(report, sizeof(report));
	CHECK(strstr(report, "exe=vm_ill sys=226 sys_pc=0x") && strstr(report, "vm=226 vm_pc=0x"));
	CHECK(strstr(report, "addr=0x10 ") && strstr(report, "vm_rc=-"));

	char *a2[] = { "/crash_ill", NULL };
	long p2 = nx2_spawn("/crash_ill", a2, envp);
	CHECK(p2 > 0);
	int st2 = 0;
	CHECK(nx2_wait_child(p2, &st2, 0) == p2);
	CHECK((st2 & 0x7f) == 4);

	/* The Firefox override has one suppressed store, then abort calls
	 * mozalloc_abort again. Check both the patch guard and the real veneer. */
	static uint32_t ff[0x4865c / 4];
	const uint32_t tail[] = { 0xaa1f03e8, 0xf945e129, 0xf9000133, 0x52800409, 0xf9000109, 0x94000001,
				  0xf81f0ffe, 0xd503201f, 0x50e29120, 0x97ffffe8 };
	uint32_t *end = ff + 0x48634 / 4;
	uint64_t hash = UINT64_C(0x4dfadcd64a1076e8);
	memcpy(end, tail, sizeof(tail));
	CHECK(!nx2_firefox_abort_rewrite((uint8_t *)ff, sizeof(ff), hash));
	ff[0x485f8 / 4] = 0xf81e0ffe;
	CHECK(!nx2_firefox_abort_rewrite((uint8_t *)ff, sizeof(ff) - 1, hash));
	CHECK(!nx2_firefox_abort_rewrite((uint8_t *)ff, sizeof(ff), hash + 1));
	end[9]++;
	CHECK(!nx2_firefox_abort_rewrite((uint8_t *)ff, sizeof(ff), hash));
	end[9]--;
	CHECK(!memcmp(end, tail, sizeof(tail)));
	CHECK(nx2_firefox_abort_rewrite((uint8_t *)ff, sizeof(ff), hash));
	CHECK(nx2_quiet_crashes((uint8_t *)end, sizeof(tail)) == 0);
	CHECK(end[3] == 0xf94003fe && end[4] == NX2_INSN_NOP && end[5] == NX2_INSN_NOP);
	CHECK(!write_elf("/crash_abort", end + 6));
	char *aa[] = { "/crash_abort", NULL };
	long pa = nx2_spawn("/crash_abort", aa, envp);
	int sta = 0;
	CHECK(pa > 0 && nx2_wait_child(pa, &sta, 0) == pa && (sta & 0x7f) == 6);

	/* Host & runtime must still cleanly run subsequent processes after faults. */
	char *a3[] = { "/ok_survivor", NULL };
	long p3 = nx2_spawn("/ok_survivor", a3, envp);
	CHECK(p3 > 0);
	int st3 = 0;
	CHECK(nx2_wait_child(p3, &st3, 0) == p3);
	CHECK(st3 == 0);

	while (nx2_reap_threads() > 0)
		;
	nx2_reap_orphans();
	nx2_image_cache_clear();
	return empty_window();
}

/* A JavaScript engine's code range: reserve, commit, write, run, release. */
static int code_range(struct nx2_proc *p)
{
	enum { UNIT = 65536, NORESERVE = 0x4000 };
	long r = nx2_mm_mmap(p, 0, 128 << 20, 0, PRIVATE | ANON | NORESERVE, -1, 0);
	CHECK(r > 0 && !(r % UNIT));
	CHECK(nx2_mm_mmap(p, r, UNIT, 5, PRIVATE | ANON | FIXED, -1, 0) == -NX2_EACCES);   /* not asked for */
	char *no[] = { "HOME=/", "NX2_JIT=0", NULL }, *yes[] = { "HOME=/", "NX2_JIT=1", NULL };
	nx2_mm_set_program(p, "/usr/lib/firefox/firefox", no);
	CHECK(p->jit_area);   /* whatever it asks for */
	nx2_mm_set_program(p, "/usr/bin/firefox-not", no);
	CHECK(!p->jit_area);
	nx2_mm_set_program(p, "/usr/lib/librewolf/librewolf", no);
	CHECK(p->jit_area);
	nx2_mm_set_program(p, "/usr/lib/librewolf/librewolf-bin", no);
	CHECK(p->jit_area);
	nx2_mm_set_program(p, "/usr/bin/firefox-not", no);
	CHECK(!p->jit_area);
	nx2_mm_set_program(p, "/usr/bin/any", yes);
	CHECK(p->jit_area);
	struct nx2h_stats before, st;
	nx2h_stats(&before);
	long u = r + 5 * UNIT;
	CHECK(nx2_mm_mmap(p, u, 3 * UNIT, 7, PRIVATE | ANON | FIXED, -1, 0) == -NX2_EACCES);
	CHECK(nx2_mm_mmap(p, u, 3 * UNIT, 5, PRIVATE | ANON | FIXED, -1, 0) == u);
	nx2h_stats(&st);
	CHECK(st.image_maps == before.image_maps + 3);
	for (int i = 0; i < 48; i++) {   /* every page of the three units */
		uint32_t *f = (void *)(u + i * 4096);
		CHECK(!f[0] && !f[1023]);
		CHECK(!nx2_mm_mprotect(p, (uint64_t)f, 4096, 3));
		f[0] = 0xd2800000u | (uint32_t)(i + 7) << 5;   /* mov x0, #(i + 7) */
		f[1] = 0xd65f03c0u;                            /* ret */
		CHECK(!nx2_mm_mprotect(p, (uint64_t)f, 4096, 5));
		__builtin___clear_cache((char *)f, (char *)(f + 2));
		CHECK(((long (*)(void))f)() == i + 7);
	}
	for (int i = 0; i < 48; i++)
		CHECK(((long (*)(void))(u + i * 4096))() == i + 7);
	CHECK(nx2_mm_mprotect(p, u, 4096, 7) == -NX2_EACCES);
	CHECK(!nx2_mm_mprotect(p, u, 3 * UNIT, 3));   /* across the units */
	((uint32_t *)u)[0] = 0xd2800000u | 99u << 5;
	CHECK(!nx2_mm_mprotect(p, u, 3 * UNIT, 5));
	__builtin___clear_cache((char *)u, (char *)u + 4);
	CHECK(((long (*)(void))u)() == 99 && ((long (*)(void))(u + 2 * UNIT))() == 39);
	/* the middle one back, its neighbours stay, and again: empty */
	CHECK(nx2_mm_mmap(p, u + UNIT, UNIT, 0, PRIVATE | ANON | FIXED | NORESERVE, -1, 0) == u + UNIT);
	nx2h_stats(&st);
	CHECK(st.image_maps == before.image_maps + 2);
	CHECK(((long (*)(void))u)() == 99 && ((long (*)(void))(u + 2 * UNIT))() == 39);
	CHECK(nx2_mm_mmap(p, u + UNIT, UNIT, 3, PRIVATE | ANON | FIXED, -1, 0) == u + UNIT);
	CHECK(!*(uint32_t *)(u + UNIT));
	*(uint32_t *)(u + UNIT) = 1;
	/* all of it back and once more over the same addresses, as one piece */
	CHECK(nx2_mm_mmap(p, u, 3 * UNIT, 0, PRIVATE | ANON | FIXED | NORESERVE, -1, 0) == u);
	nx2h_stats(&st);
	CHECK(st.image_maps == before.image_maps && st.mem_used == before.mem_used);
	CHECK(nx2_mm_mmap(p, r, 64 * UNIT, 5, PRIVATE | ANON | FIXED, -1, 0) == r);
	CHECK(nx2_mm_mmap(p, r + (128 << 20) - UNIT, UNIT, 5, PRIVATE | ANON | FIXED, -1, 0) > 0);
	/* other memory of the program is no code range, whatever it asked for */
	long d = nx2_mm_mmap(p, 0, 8 << 20, 0, PRIVATE | ANON | NORESERVE, -1, 0);
	CHECK(d > 0 && nx2_mm_mmap(p, d, UNIT, 3, PRIVATE | ANON | FIXED, -1, 0) == d);
	nx2h_stats(&st);
	CHECK(st.image_maps == before.image_maps + 66);
	nx2_mm_free_all(p);
	nx2h_stats(&st);
	CHECK(st.image_maps == before.image_maps && st.mem_used == before.mem_used);
	nx2_mm_set_program(p, "any", NULL);
	return empty_window();
}

/* Writes to address 0 right before abort(), as they are in libxul.so. */
static int quiet_crashes(void)
{
	enum { NOP = 0xd503201f, STORE = 0xf9000109 };   /* str x9, [x8] */
	const uint32_t a[] = { 0xaa1f03e8, 0xf900012a, 0x52805909, STORE, 0xf00375e8, 0xf9415908, 0xd63f0100, NOP };
	const uint32_t b[] = { 0xaa1f03e8, 0x52805909, STORE, NOP, 0x100b2348, 0xd63f0100, NOP, NOP };
	uint32_t w[8];
#define TRY(from, at, value, want) do { memcpy(w, from, sizeof(w)); w[at] = (value); \
		CHECK(nx2_quiet_crashes((uint8_t *)w, sizeof(w)) == (want)); } while (0)
	TRY(a, 7, NOP, 1);
	CHECK(w[3] == NOP && w[2] == a[2] && w[4] == a[4]);
	TRY(b, 7, NOP, 1);
	TRY(a, 3, 0xb9000109, 1);      /* 32 bits */
	TRY(a, 4, 0x94000010, 1);      /* bl */
	TRY(a, 4, 0xd4200020, 1);      /* brk */
	TRY(a, 0, 0xd2800008, 1);      /* mov x8, #0 */
	/* anything less certain stays as it is */
	TRY(a, 0, 0xaa0103e8, 0);      /* x8 = x1 */
	TRY(a, 1, 0xf9400128, 0);      /* ldr x8 */
	TRY(a, 1, 0xa94023e9, 0);      /* ldp x9, x8 */
	TRY(a, 1, 0xd63f0120, 0);      /* a call between: x8 is anything */
	TRY(a, 2, 0x54000041, 0);      /* a branch between */
	TRY(a, 3, 0xf9000509, 0);      /* [x8, #8] */
	TRY(a, 3, 0xf9400109, 0);      /* a read */
	TRY(a, 6, 0xd61f0100, 0);      /* br: goes on elsewhere */
	TRY(a, 5, 0xf9415909, 0);      /* loads another register than is called */
	TRY(a, 4, NOP, 0);
	CHECK(nx2_quiet_crashes((uint8_t *)a, 0) == 0 && nx2_quiet_crashes((uint8_t *)a, 8) == 0);
	return 0;
}

/* A late Firefox content process checks the seals on the parent's startup
 * data. The old 512-entry ring lost them even while the inode was live. */
static int memfd_seals(void)
{
	const int allow = 2;  /* MFD_ALLOW_SEALING */
	const int flags = LKL_F_SEAL_SHRINK | LKL_F_SEAL_GROW | LKL_F_SEAL_FUTURE_WRITE | LKL_F_SEAL_SEAL;
	int fd = lkl_sys_memfd_create("mozilla-ipc", allow);
	CHECK(fd >= 0);
	int copy = lkl_sys_dup(fd);
	CHECK(copy >= 0 && !lkl_sys_fcntl(fd, LKL_F_ADD_SEALS, flags));
	CHECK(!lkl_sys_close(fd));
	for (int i = 0; i < 1024; i++) {
		fd = lkl_sys_memfd_create("mozilla-ipc", allow);
		CHECK(fd >= 0 && !lkl_sys_fcntl(fd, LKL_F_GET_SEALS, 0));
		CHECK(!lkl_sys_fcntl(fd, LKL_F_ADD_SEALS, LKL_F_SEAL_SHRINK));
		CHECK(!lkl_sys_close(fd));
	}
	CHECK(lkl_sys_fcntl(copy, LKL_F_GET_SEALS, 0) == flags);
	CHECK(lkl_sys_fcntl(copy, LKL_F_ADD_SEALS, LKL_F_SEAL_WRITE) == -LKL_EPERM);
	CHECK(!lkl_sys_close(copy));
	fd = lkl_sys_memfd_create("default", 0);
	CHECK(fd >= 0 && lkl_sys_fcntl(fd, LKL_F_GET_SEALS, 0) == LKL_F_SEAL_SEAL);
	CHECK(!lkl_sys_close(fd));
	return 0;
}

/* test_image rights [first seed]: only the model of ordinary data areas */
int main(int argc, char **argv)
{
	CHECK(!nx2h_init());
	const struct nx2h_info *info = nx2h_info();
	nx2_va_init(info->data_lo, info->data_hi, info->image_lo, info->image_hi);
	CHECK(!nx2k_start(64ULL << 20, NULL));
	CHECK(!memfd_seals());
	int fd = lkl_sys_memfd_create("object", 0);
	CHECK(fd >= 0);
	struct nx2_mutex lock = {0};
	struct nx2_proc p = { .lock = &lock, .pid = 111 };
	CHECK(!nx2_mm_init_proc(&p));
	if (argc > 1 && !strcmp(argv[1], "rights")) {
		unsigned first = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 1;
		for (unsigned seed = first; seed < first + 8; seed++)
			if (data_model(&p, seed)) {
				fprintf(stderr, "seed %u\n", seed);
				return 1;
			}
		struct nx2h_stats st;
		nx2h_stats(&st);
		CHECK(!st.failures_eresource && !st.failures_enomem);
		lkl_sys_close(fd);
		nx2k_stop();
		return 0;
	}
	CHECK(!packing(fd, &p));
	CHECK(!changes(fd));
	CHECK(!large_first_load());
	CHECK(!sharing(fd, &p));
	CHECK(!restage(fd));
	CHECK(!code_range(&p));
	CHECK(!jemalloc_chunks(&p));
	CHECK(!jemalloc_release(&p));
	CHECK(!commit_restage(&p));
	CHECK(!cut_reservations(&p));
	CHECK(!child_divides(&p));
	for (unsigned seed = 1; seed <= 10; seed++)
		CHECK(!reservation_model(&p, seed));
	CHECK(!quiet_crashes());
	CHECK(!graphics_buffers(&p));
	CHECK(!sparse_snapshot(&p));
	CHECK(!nursery(&p));
	CHECK(!decommit(&p));
	CHECK(!common_files(&p));
	CHECK(!fault_isolation());
	CHECK(nx2_sigtramp() != 0);
	CHECK(!nx2_guest_drain(5000));
	nx2_sigtramp_close();
	nx2_sigtramp_close();
	CHECK(!empty_window());
	lkl_sys_close(fd);
	nx2_image_cache_clear();
	nx2k_stop();
	return 0;
}
