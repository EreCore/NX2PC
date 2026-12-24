/* SPDX-License-Identifier: GPL-2.0-or-later
 * ELF image loader: reads an aarch64 ELF object through the kernel (LKL),
 * lays out its PT_LOAD segments in a staging buffer, rewrites every
 * instruction that would trap to Horizon (rewrite.c) into a branch to a
 * veneer, and maps the whole object - code, data and veneers - as one image
 * (ldr:ro MapJitImage, via nx2h_image_map).
 *
 * Layout of a mapping:  [pre-island][PT_LOAD span][post-island]
 * Islands hold veneers. A site uses the post-island when it is within the
 * 128 MiB reach of a B instruction, else the pre-island (images larger than
 * 128 MiB, such as libxul or libLLVM).
 */
#include <elf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <lkl.h>

#include "../rt.h"
#include "plan.h"
#include "firefox.h"
#include "../sync/sync.h"
#include "nx2diag.h"
#include "../mm/va.h"
#ifdef NX2_SIM
#include "../tests/metrics.h"
#define START_TIMER(t) uint64_t t = nx2h_monotonic_ns()
#define STOP_TIMER(t, field) atomic_fetch_add_explicit(&nx2_load.field, nx2h_monotonic_ns() - (t), memory_order_relaxed)
#else
#define START_TIMER(t) ((void)0)
#define STOP_TIMER(t, field) ((void)0)
#endif

#define PAGE 4096ULL
#define UP(x, a) (((x) + (a) - 1) & ~((uint64_t)(a) - 1))
#define DOWN(x, a) ((x) & ~((uint64_t)(a) - 1))
#define VENEER 32
#define SCRATCH_MIN (4ULL << 20)   /* a library from this size on is copied in the guest's memory */
#define REACH (120ULL << 20)   /* stay well inside the 128 MiB of B */

static long rd(int fd, void *buf, uint64_t n, uint64_t off)
{
	START_TIMER(start);
	long r = nx2_lkl_pread_chunked(fd, buf, n, off);
	if (r < 0)
		return r;
	uint64_t done = (uint64_t)r;
	if (done < n)
		return -NX2_EIO;
	STOP_TIMER(start, read_ns);
#ifdef NX2_SIM
	nx2_load.bytes += done;
#endif
	return (long)done;
}

struct sites { struct nx2_site *v; int n, cap; };
static int add_site(void *ctx, const struct nx2_site *s)
{
	struct sites *ss = ctx;
	if (ss->n == ss->cap) {
		int cap = ss->cap ? ss->cap * 2 : 256;
		void *nv = realloc(ss->v, (size_t)cap * sizeof(*ss->v));
		if (!nv)
			return -1;
		ss->v = nv;
		ss->cap = cap;
	}
	ss->v[ss->n++] = *s;
	return 0;
}

static int prot_of(uint32_t pf)
{
	return (pf & PF_R ? NX2H_PROT_R : 0) | (pf & PF_W ? NX2H_PROT_W : 0) | (pf & PF_X ? NX2H_PROT_X : 0);
}

/* trap veneers enter the runtime like a syscall with this number in x8;
 * nx2_dispatch turns it into SIGTRAP/SIGILL for the guest process */
#define NX2_SYS_TRAP 0x4e5801

static void write_veneer(uint8_t *v, uint64_t v_addr_off, uint64_t site_off, const struct nx2_site *s)
{
	uint32_t *w = (uint32_t *)v;
	int ok;
	switch (s->kind) {
	case NX2_SITE_SVC:
		w[0] = NX2_INSN_STP_X16_X30_PRE;
		w[1] = nx2_enc_ldr_lit(16, v_addr_off + 4, v_addr_off + 24, &ok);
		w[2] = NX2_INSN_BLR_X16;
		w[3] = NX2_INSN_LDP_X16_X30_POST;
		w[4] = nx2_enc_b(v_addr_off + 16, site_off + 4, &ok);
		w[5] = NX2_INSN_NOP;
		*(uint64_t *)(v + 24) = (uint64_t)nx2_tramp;
		break;
	case NX2_SITE_MRS_EMU:
		/* ldr xRt, V+8 ; b S+4 ; .quad value   (xzr destination: just b) */
		if (s->rt == 31) {
			w[0] = nx2_enc_b(v_addr_off, site_off + 4, &ok);
		} else {
			w[0] = nx2_enc_ldr_lit(s->rt, v_addr_off, v_addr_off + 8, &ok);
			w[1] = nx2_enc_b(v_addr_off + 4, site_off + 4, &ok);
			*(uint64_t *)(v + 8) = s->value;
		}
		break;
	case NX2_SITE_TRAP:
	default:
		/* like a syscall NX2_SYS_TRAP: x8 is saved by... the runtime needs
		 * the original x8 back, so the trap number goes in the veneer's
		 * literal slot and the dispatcher recognises the veneer by it. */
		w[0] = NX2_INSN_STP_X16_X30_PRE;
		w[1] = nx2_enc_ldr_lit(16, v_addr_off + 4, v_addr_off + 24, &ok);
		w[2] = NX2_INSN_BLR_X16;
		w[3] = NX2_INSN_LDP_X16_X30_POST;
		w[4] = nx2_enc_b(v_addr_off + 16, site_off, &ok);   /* back to the trapping insn */
		w[5] = s->insn;   /* the original, for diagnostics (never executed) */
		*(uint64_t *)(v + 24) = (uint64_t)nx2_tramp;
		break;
	}
}

/* Use exactly the same code intervals for the change detector and the
 * rewriter. Executable LOADs can contain many MiB of non-code (ICU). */
static int visit_code(uint8_t *tmp, uint64_t lo, uint64_t span, const Elf64_Ehdr *eh,
		      const Elf64_Phdr *ph, const Elf64_Shdr *sh, uint64_t *hash,
		      struct sites *sites, struct nx2_rewrite_stats *stats, int *quiet)
{
	int sections = 0;
	if (quiet)
		*quiet = 0;
	for (int i = 0; sh && i < eh->e_shnum; i++) {
		uint64_t off = sh[i].sh_addr - lo, n = sh[i].sh_size;
		if (sh[i].sh_type != SHT_PROGBITS || !(sh[i].sh_flags & SHF_EXECINSTR) ||
		    !(sh[i].sh_flags & SHF_ALLOC) || off > span || n > span - off)
			continue;
		if (hash)
			*hash = nx2_fingerprint(*hash, tmp + off, n);
		else if (quiet)
			*quiet += nx2_quiet_crashes(tmp + off, n);
		else if (nx2_scan(tmp + off, n & ~3ULL, off, add_site, sites, stats) < 0)
			return -1;
		sections++;
	}
	if (!sections) {
		for (int i = 0; i < eh->e_phnum; i++) {
			if (ph[i].p_type != PT_LOAD || !(ph[i].p_flags & PF_X))
				continue;
			uint64_t off = ph[i].p_vaddr - lo, n = ph[i].p_filesz;
			if (hash)
				*hash = nx2_fingerprint(*hash, tmp + off, n);
			else if (quiet)
				*quiet += nx2_quiet_crashes(tmp + off, n);
			else if (nx2_scan(tmp + off, n & ~3ULL, off, add_site, sites, stats) < 0)
				return -1;
		}
	}
	return sections;
}

static int plan_matches(const struct nx2_plan *plan, const uint8_t *tmp, uint64_t span)
{
	for (int i = 0; i < plan->count; i++) {
		const struct nx2_site *s = plan->sites + i;
		if (s->offset > span - 4 || memcmp(tmp + s->offset, &s->insn, 4))
			return 0;
	}
	return 1;
}

/* A fixed reservation belongs to its caller. Only a freely placed image
 * made entirely of read-only data can use the same address in two guests.
 * In particular, libicudata in the current rootfs has RX, RW and RELA. */
static int pure_data(const Elf64_Ehdr *eh, const Elf64_Phdr *ph, const Elf64_Shdr *sh,
		     const uint8_t *bytes, uint64_t lo, uint64_t span)
{
	if (eh->e_entry || (eh->e_shoff && !sh))
		return 0;
	for (int i = 0; sh && i < eh->e_shnum; i++)
		if (sh[i].sh_type == SHT_RELA || sh[i].sh_type == SHT_REL ||
		    sh[i].sh_type == 19 /* SHT_RELR */ || (sh[i].sh_flags & (SHF_EXECINSTR | SHF_WRITE)))
			return 0;
	for (int i = 0; i < eh->e_phnum; i++) {
		const Elf64_Phdr *p = ph + i;
		switch (p->p_type) {
		case PT_LOAD:
			if (p->p_flags != PF_R)
				return 0;
			break;
		case PT_NULL: case PT_NOTE: case PT_PHDR: case PT_GNU_STACK:
			break;
		case PT_DYNAMIC: {
			/* Allow only inert metadata. Unknown tags, text relocations,
			 * initializers, dependencies and all relocation tables veto sharing. */
			uint64_t off = p->p_vaddr - lo, n = p->p_filesz;
			if (off > span || n > span - off || !n || n % sizeof(Elf64_Dyn))
				return 0;
			Elf64_Dyn d;
			for (uint64_t j = 0; j < n; j += sizeof(d)) {
				memcpy(&d, bytes + off + j, sizeof(d));
				if (d.d_tag == DT_NULL)
					break;
				switch (d.d_tag) {
				case DT_HASH: case 0x6ffffef5 /* DT_GNU_HASH */:
				case DT_STRTAB: case DT_STRSZ: case DT_SYMTAB: case DT_SYMENT: case DT_SONAME:
					break;
				default:
					return 0;
				}
			}
			if (d.d_tag != DT_NULL)
				return 0;
			break;
		}
		default:
			return 0;
		}
	}
	return 1;
}

struct nx2_ro_image {
	struct nx2_file_key key;
	uint64_t base, len;
	void *stage;
	unsigned refs;
	struct nx2_ro_image *next;
};

static struct nx2_ro_image *ro_images;
static struct nx2_mutex ro_lock;

/* Each process keeps its own nx2_image and list link. The last reference
 * returns the single underlying host mapping and its VA. */
static int map_pages(struct nx2_image *img, const struct nx2_image_request *req,
		     const struct nx2_file_key *share, uint64_t align, uint64_t span)
{
	uint64_t total = img->map_len, dst;
	int rc = -NX2_ENOMEM;
	if (share) {
		nx2_mutex_lock(&ro_lock);
		for (struct nx2_ro_image *r = ro_images; r; r = r->next) {
			if (r->len != total || memcmp(&r->key, share, sizeof(*share)))
				continue;
			/* A second mmap in this guest still needs a distinct address. */
			struct nx2_image *i = req->existing;
			while (i && i->shared != r)
				i = i->next;
			if (i || memcmp((const void *)r->base, img->stage, total))
				continue;
			r->refs++;
			img->shared = r;
			img->map_base = r->base;
			void *unused = img->stage;
			img->stage = r->stage;
			img->owns_va = 1;
			nx2_mutex_unlock(&ro_lock);
			nx2h_stage_free(unused, total);
#ifdef NX2_SIM
			nx2_load.ro_hits++;
#endif
			return 0;
		}
	}
	if (req && req->fixed) {
		/* Include the hidden veneer islands in the bounds check. */
		if (req->fixed < img->pre || req->fixed - img->pre < req->va_lo ||
		    req->fixed > req->end || span > req->end - req->fixed ||
		    req->fixed > req->va_hi || total - img->pre > req->va_hi - req->fixed)
			goto out;
		dst = req->fixed - img->pre;
	} else {
		dst = nx2_va_alloc(NX2_VA_IMAGE, total, align, img->pre);
		if (!dst)
			goto out;
		img->owns_va = 1;
	}
	NX2_OP(CODE, 4100, "MapJitImage %s at %#llx, %llu KiB, %d sites", img->path, (unsigned long long)dst,
	       (unsigned long long)(total >> 10), img->nsites);
	START_TIMER(map);
	rc = nx2h_image_map(dst, img->stage, total, img->ranges, img->nranges);
	if (rc == NX2H_EAGAIN) {
		/* Keep the first allocation live so the allocator cannot return
		 * the rejected extent. Keep the VA and all segment rights. */
		void *copy = nx2h_stage_alloc(total);
		if (copy) {
			memcpy(copy, img->stage, total);
			rc = nx2h_image_map(dst, copy, total, img->ranges, img->nranges);
			nx2h_stage_free(rc ? copy : img->stage, total);
			if (!rc) {
				img->stage = copy;
				NX2_LOGI(CODE, 4106, "%s: mapped from fresh staging pages", img->path);
			}
		}
		if (rc == NX2H_EAGAIN)
			rc = NX2H_ENOMEM;
	}
	STOP_TIMER(map, map_ns);
	if (rc) {
		NX2_LOGE(CODE, 4101, "%s: image not mapped: %s", img->path, nx2h_strerror(rc));
		rc = rc == NX2H_ERESOURCE || rc == NX2H_EMAPS || rc == NX2H_ENOMEM ? -NX2_ENOMEM : -NX2_EINVAL;
		if (img->owns_va)
			nx2_va_free(NX2_VA_IMAGE, dst, total);
		goto out;
	}
	img->map_base = dst;
	if (share) {
		struct nx2_ro_image *r = malloc(sizeof(*r));
		if (r) {
			*r = (struct nx2_ro_image){*share, dst, total, img->stage, 1, ro_images};
			img->shared = ro_images = r;
		}
	}
out:
	if (share)
		nx2_mutex_unlock(&ro_lock);
	return rc;
}

static int ro_last(struct nx2_ro_image *r)
{
	nx2_mutex_lock(&ro_lock);
	if (--r->refs) {
		nx2_mutex_unlock(&ro_lock);
		return 0;
	}
	struct nx2_ro_image **pp = &ro_images;
	while (*pp != r)
		pp = &(*pp)->next;
	*pp = r->next;
	nx2_mutex_unlock(&ro_lock);
	free(r);
	return 1;
}

int nx2_image_load_fd(int fd, const char *path, const struct nx2_image_request *req,
		      struct nx2_image **out)
{
	Elf64_Ehdr eh;
	Elf64_Phdr *ph = NULL;
	Elf64_Shdr *sh = NULL;
	struct sites ss = { 0 };
	struct nx2_plan plan = {0};
	struct nx2_file_key key, after;
	int cacheable = nx2_file_key(fd, &key);
	struct nx2_image *img = calloc(1, sizeof(*img));
	int rc = -NX2_ENOEXEC;
	if (!img)
		return -NX2_ENOMEM;
	snprintf(img->path, sizeof(img->path), "%s", path);

	if (rd(fd, &eh, sizeof(eh), 0) != sizeof(eh) || memcmp(eh.e_ident, ELFMAG, SELFMAG) ||
	    eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_machine != EM_AARCH64 ||
	    (eh.e_type != ET_DYN && eh.e_type != ET_EXEC) || eh.e_phentsize != sizeof(Elf64_Phdr) ||
	    eh.e_phnum == 0 || eh.e_phnum > 64)
		goto fail;
	img->type = eh.e_type;
	ph = malloc(eh.e_phnum * sizeof(*ph));
	if (!ph || rd(fd, ph, eh.e_phnum * sizeof(*ph), eh.e_phoff) < 0)
		goto fail;

	uint64_t lo = ~0ULL, hi = 0, align = PAGE;
	for (int i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type == PT_LOAD) {
			if (ph[i].p_filesz > ph[i].p_memsz ||
			    ph[i].p_memsz > UINT64_MAX - ph[i].p_vaddr ||
			    ph[i].p_filesz > UINT64_MAX - ph[i].p_offset ||
			    (ph[i].p_align & (ph[i].p_align - 1)))
				goto fail;
			if (ph[i].p_vaddr < lo) lo = ph[i].p_vaddr;
			if (ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
			if (ph[i].p_align > align) align = ph[i].p_align;
			if ((ph[i].p_flags & PF_W) && (ph[i].p_flags & PF_X)) {
				NX2_LOGE(ELF, 6010, "%s: writable and executable segment, Horizon cannot map it", path);
				rc = -NX2_ENOEXEC;
				goto fail;
			}
		} else if (ph[i].p_type == PT_INTERP && ph[i].p_filesz < sizeof(img->interp)) {
			if (rd(fd, img->interp, ph[i].p_filesz, ph[i].p_offset) < 0)
				goto fail;
			img->interp[ph[i].p_filesz] = 0;
		}
	}
	if (hi <= lo || hi > UINT64_MAX - (PAGE - 1))
		goto fail;
	if (eh.e_type == ET_EXEC) {
		NX2_LOGE(ELF, 6011, "%s: not position independent (ET_EXEC at %#llx): not supported", path,
			 (unsigned long long)lo);
		goto fail;
	}
	if (align > (2ULL << 20))
		align = 2ULL << 20;
	uint64_t lo_p = DOWN(lo, PAGE), span = UP(hi, PAGE) - lo_p;

	if (span > nx2h_info()->image_hi - nx2h_info()->image_lo)
		goto fail;
	/* A cached layout predicts the final staging size. Read directly into
	 * private staging on this path. Check fresh contents before using ANY
	 * cached patch. A stale prediction only costs a temporary buffer. */
	uint64_t layout = nx2_fingerprint(0, &eh, sizeof(eh));
	layout = nx2_fingerprint(layout, ph, eh.e_phnum * sizeof(*ph));
	int candidate = cacheable && nx2_plan_lookup(&key, layout, &plan);
	uint64_t predicted = candidate ? plan.pre + span + plan.post : 0;
	uint8_t *direct = candidate ? nx2h_stage_alloc(predicted) : NULL;
	/* The first load copies the library once more. Large ones take the room
	 * for that from the guest's memory, too: the heap beside it is also the
	 * graphics driver's, and after some games it has no 183 MiB in one piece
	 * left. LibreWolf (libxul.so) did not start any more then. */
	uint8_t *scratch = !direct && span >= SCRATCH_MIN ? nx2h_stage_alloc(span) : NULL;
	uint8_t *tmp = direct ? direct + plan.pre : scratch ? scratch : calloc(1, span);
	if (!tmp)
		tmp = scratch = nx2h_stage_alloc(span);
	const int dirty = direct || scratch;   /* not all zero */
	if (!tmp) {
		free(plan.sites);
		rc = -NX2_ENOMEM;
		goto fail;
	}
	uint64_t filled = 0;
	for (int i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type != PT_LOAD || !ph[i].p_filesz)
			continue;
		uint64_t offset = ph[i].p_vaddr - lo_p;
		if (dirty && offset > filled)
			memset(tmp + filled, 0, offset - filled);
		if (offset + ph[i].p_filesz > filled)
			filled = offset + ph[i].p_filesz;
		if (rd(fd, tmp + offset, ph[i].p_filesz, ph[i].p_offset) < 0) {
			free(plan.sites);
			rc = -NX2_EIO;
			goto fail_tmp;
		}
	}
	if (dirty)
		memset(tmp + filled, 0, span - filled);
	if (eh.e_shoff && eh.e_shentsize == sizeof(Elf64_Shdr) && eh.e_shnum && eh.e_shnum < 4096) {
		sh = malloc(eh.e_shnum * sizeof(*sh));
		if (sh && rd(fd, sh, eh.e_shnum * sizeof(*sh), eh.e_shoff) < 0) {
			free(sh);
			sh = NULL;
		}
		if (!sh)
			cacheable = 0;
	}
	/* A racing writer must not populate the cache with a mixed version. */
	cacheable = cacheable && nx2_file_key(fd, &after) && !memcmp(&key, &after, sizeof(key));
	START_TIMER(scan);
	uint64_t hash = layout;
	if (cacheable) {
		img->file_dev = key.dev;
		img->file_ino = key.ino;
		if (sh)
			hash = nx2_fingerprint(hash, sh, eh.e_shnum * sizeof(*sh));
		visit_code(tmp, lo_p, span, &eh, ph, sh, &hash, NULL, NULL, NULL);
	}
	if (cacheable && !lo_p && !strcmp(path, "/usr/lib/firefox/libxul.so") &&
	    nx2_nursery_rewrite(tmp, span, hash)) {
		/* A cached plan made via another path for the same inode might
		 * otherwise omit the two new syscall veneers. */
		hash = nx2_fingerprint(hash, "nursery", 7);
		NX2_LOGI(ELF, 6021, "libxul: nursery reserve and commit enabled");
	}
	if (cacheable && !lo_p && !strcmp(path, "/usr/lib/firefox/firefox") &&
	    nx2_firefox_abort_rewrite(tmp, span, hash)) {
		hash = nx2_fingerprint(hash, "mozabort", 8);
		NX2_LOGI(ELF, 6022, "Firefox: recursive abort isolated");
	}
	if (cacheable && !lo_p && !strcmp(path, "/usr/lib/librewolf/libxul.so") &&
	    nx2_librewolf_nursery_rewrite(tmp, span)) {
		hash = nx2_fingerprint(hash, "nursery", 7);
		NX2_LOGI(ELF, 6021, "libxul: nursery reserve and commit enabled (LibreWolf)");
	}
	if (cacheable && !lo_p && (!strcmp(path, "/usr/lib/librewolf/librewolf") ||
				   !strcmp(path, "/usr/lib/librewolf/librewolf-bin")) &&
	    nx2_librewolf_abort_rewrite(tmp, span)) {
		hash = nx2_fingerprint(hash, "mozabort", 8);
		NX2_LOGI(ELF, 6022, "LibreWolf: recursive abort isolated");
	}
	int hit = candidate && cacheable && plan.fingerprint == hash && plan_matches(&plan, tmp, span);
	if (hit) {
		ss.v = plan.sites;
		ss.n = plan.count;
	} else {
		free(plan.sites);
		plan = (struct nx2_plan){ .fingerprint = hash };
		int n = visit_code(tmp, lo_p, span, &eh, ph, sh, NULL, &ss, &plan.stats, NULL);
		if (n < 0) {
			rc = -NX2_ENOMEM;
			goto fail_tmp;
		}
		if (!n)
			NX2_LOGW(ELF, 6012, "%s: no code sections, scanning executable segments", path);
		int npre = 0, npost = 0;
		for (int i = 0; i < ss.n; i++) {
			if (ss.v[i].kind == NX2_SITE_INPLACE)
				continue;
			if (span - ss.v[i].offset < REACH)
				npost++;
			else if (ss.v[i].offset < REACH)
				npre++;
			else {
				NX2_LOGE(ELF, 6013, "%s: site out of reach of both veneer islands", path);
				goto fail_tmp;
			}
		}
		plan.pre = UP((uint64_t)npre * VENEER, align);
		plan.post = UP((uint64_t)npost * VENEER, PAGE);
		plan.count = ss.n;
		plan.sites = ss.v;
	}
	STOP_TIMER(scan, scan_ns);
#ifdef NX2_SIM
	if (hit) nx2_load.plan_hits++;
	else nx2_load.plan_misses++;
#endif
	if (!hit || plan.quiet) {
		visit_code(tmp, lo_p, span, &eh, ph, sh, NULL, NULL, NULL, &plan.quiet);
		if (!hit && plan.quiet)
			NX2_LOGI(ELF, 6020, "%s: %d places write to address 0 before abort(): only the program will end there",
				 path, plan.quiet);
	}
	struct nx2_rewrite_stats st = plan.stats;
	START_TIMER(stage);
	uint64_t pre = plan.pre, post = plan.post, total = pre + span + post;
	if (direct && predicted == total && tmp == direct + pre) {
		img->stage = direct;
	} else {
		img->stage = nx2h_stage_alloc(total);
		uint8_t *moved = !img->stage && scratch ? malloc(span) : NULL;
		if (moved) {   /* the guest has room for one of them only */
			memcpy(moved, scratch, span);
			nx2h_stage_free(scratch, span);
			scratch = NULL;
			tmp = moved;
			img->stage = nx2h_stage_alloc(total);
		}
		if (!img->stage) {
			rc = -NX2_ENOMEM;
			NX2_LOGE(MEM, 3010, "%s: no memory for a %llu KiB image", path, (unsigned long long)(total >> 10));
			goto fail_tmp;
		}
		memcpy((uint8_t *)img->stage + pre, tmp, span);
		if (direct)
			nx2h_stage_free(direct, predicted);
		else if (scratch)
			nx2h_stage_free(scratch, span);
		else
			free(tmp);
	}
	uint8_t *S = img->stage;
	memset(S, 0, pre);
	memset(S + pre + span, 0, post);

	int ipre = 0, ipost = 0;
	for (int i = 0; i < ss.n; i++) {
		uint64_t site = pre + ss.v[i].offset, v;
		if (ss.v[i].kind == NX2_SITE_INPLACE) {
			if (hit) {
				struct nx2_site site_info;
				uint32_t word = ss.v[i].insn;
				if (nx2_classify(&word, &site_info) != NX2_SITE_INPLACE)
					goto fail_stage;
				memcpy(S + site, &word, 4);
			}
			continue;
		}
		if (span - ss.v[i].offset < REACH)
			v = pre + span + (uint64_t)ipost++ * VENEER;
		else
			v = (uint64_t)ipre++ * VENEER;
		write_veneer(S + v, v, site, &ss.v[i]);
		int ok;
		uint32_t b = nx2_enc_b(site, v, &ok);
		if (!ok)
			goto fail_stage;
		memcpy(S + site, &b, 4);
	}
	img->nsites = ipre + ipost;
	STOP_TIMER(stage, stage_ns);

	int nr = 0;
	if (hit) {
		nr = plan.nranges;
		memcpy(img->ranges, plan.ranges, nr * sizeof(*img->ranges));
	} else {
		/* ranges: islands RX, segments by their flags, the rest R */
		if (pre)
			img->ranges[nr++] = (struct nx2h_range){ 0, pre, NX2H_PROT_R | NX2H_PROT_X };
		for (int i = 0; i < eh.e_phnum; i++) {
			if (ph[i].p_type != PT_LOAD)
				continue;
			uint64_t a = DOWN(ph[i].p_vaddr, PAGE) - lo_p, e = UP(ph[i].p_vaddr + ph[i].p_memsz, PAGE) - lo_p;
			if (nr && img->ranges[nr - 1].offset + img->ranges[nr - 1].size > pre + a) {
				/* shares a page with the previous segment */
				struct nx2h_range *pr = &img->ranges[nr - 1];
				if (pr->prot != prot_of(ph[i].p_flags)) {
					NX2_LOGE(ELF, 6014, "%s: segments with different rights share a page", path);
					goto fail_stage;
				}
				pr->size = pre + e - pr->offset;
				continue;
			}
			if (nr >= NX2_MAX_RANGES - !!post)
				goto fail_stage;
			img->ranges[nr++] = (struct nx2h_range){ pre + a, e - a, prot_of(ph[i].p_flags) };
		}
		if (post)
			img->ranges[nr++] = (struct nx2h_range){ pre + span, post, NX2H_PROT_R | NX2H_PROT_X };
		plan.nranges = nr;
		memcpy(plan.ranges, img->ranges, nr * sizeof(*img->ranges));
		if (cacheable)
			nx2_plan_store(&key, layout, &plan);
	}
	img->nranges = nr;

	img->pre = pre;
	img->map_len = total;
	const struct nx2_file_key *share = NULL;
	if (req && !req->fixed && cacheable && !ss.n && pure_data(&eh, ph, sh, S, lo_p, span))
		share = &key;
	rc = map_pages(img, req, share, align, span);
	if (rc)
		goto fail_stage;
#ifdef NX2_SIM
	nx2_load.images++;
#endif
	img->bias = img->map_base + pre - lo_p;
	img->lo = img->bias + lo;
	img->hi = img->bias + hi;
	img->entry = img->bias + eh.e_entry;
	img->phnum = eh.e_phnum;
	img->phdr = 0;
	for (int i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type == PT_PHDR)
			img->phdr = img->bias + ph[i].p_vaddr;
		if (ph[i].p_type == PT_GNU_RELRO) {
			img->relro_lo = img->bias + DOWN(ph[i].p_vaddr, PAGE);
			img->relro_hi = img->bias + DOWN(ph[i].p_vaddr + ph[i].p_memsz, PAGE);
		}
	}
	if (!img->phdr) {   /* phdrs inside the first segment */
		for (int i = 0; i < eh.e_phnum; i++)
			if (ph[i].p_type == PT_LOAD && ph[i].p_offset <= eh.e_phoff &&
			    eh.e_phoff < ph[i].p_offset + ph[i].p_filesz)
				img->phdr = img->bias + ph[i].p_vaddr + (eh.e_phoff - ph[i].p_offset);
	}
	img->refs = 1;
	NX2_LOGI(ELF, 6001, "loaded %s base=%#llx span=%lluK sites: svc=%u trap=%u mrs=%u inplace=%u",
		 path, (unsigned long long)img->lo, (unsigned long long)((img->hi - img->lo) >> 10), st.svc,
		 st.brk + st.hvc_smc + st.msr_trap + st.sysreg_unknown, st.mrs_emu, st.inplace);
	free(ph);
	free(sh);
	free(ss.v);
	*out = img;
	return 0;

fail_stage:
	nx2h_stage_free(img->stage, total);
	goto fail;
fail_tmp:
	if (direct)
		nx2h_stage_free(direct, predicted);
	else if (scratch)
		nx2h_stage_free(scratch, span);
	else
		free(tmp);
fail:
	if (rc == -NX2_ENOEXEC)
		NX2_LOGW(ELF, 6002, "%s: not a loadable aarch64 ELF object", path);
	free(ph);
	free(sh);
	free(ss.v);
	free(img);
	return rc;
}

void nx2_image_free(struct nx2_image *img)
{
	if (!img || --img->refs > 0)
		return;
	if (img->shared && !ro_last(img->shared)) {
		free(img);
		return;
	}
	if (nx2h_image_unmap(img->map_base, img->stage, img->map_len)) {
		NX2_LOGE(CODE, 4105, "retaining still-mapped image %s", img->path);
		free(img);
		return;
	}
	nx2h_stage_free(img->stage, img->map_len);
	if (img->owns_va)
		nx2_va_free(NX2_VA_IMAGE, img->map_base, img->map_len);
	free(img);
}

/* RELRO: ld.so makes [relro_lo, relro_hi) read-only after relocating. RO
 * sets rights only when mapping, so the image is mapped again with the new
 * rights. This is done once, while the object's constructors have not run
 * yet (ld.so protects RELRO before calling them), so no thread executes the
 * object's code during the short window. Any other change of rights inside
 * an image is refused. */
int nx2_image_protect(struct nx2_image *img, uint64_t addr, uint64_t len, int prot)
{
	if (img->shared)
		return prot == NX2H_PROT_R ? 0 : -NX2_EACCES;
	uint64_t off_lo = addr - img->map_base, off_hi = off_lo + len;
	if (img->relro_lo && addr == img->relro_lo && addr + len == img->relro_hi && prot == NX2H_PROT_R) {
		if (img->relro_done)
			return 0;
		/* Fast RELRO (0.6.1): unmapping and re-mapping every .so just to
		 * drop W from RELRO pages copies ~1.7 GiB during Plasma start
		 * (~2.8 s QEMU, ~5 s Switch 2). Guest is not a security boundary
		 * (ARCHITEKTUR.md) and RELRO pages remain non-executable RW. Set
		 * NX2_STRICT_RELRO=1 to force full RO remapping. */
		const char *strict = getenv("NX2_STRICT_RELRO");
		if (!strict || strict[0] != '1') {
			img->relro_done = 1;
			return 0;
		}
		struct nx2h_range nr[NX2_MAX_RANGES + 2];
		int n = 0;
		for (int i = 0; i < img->nranges && n < NX2_MAX_RANGES + 1; i++) {
			struct nx2h_range r = img->ranges[i];
			uint64_t rs = r.offset, re = r.offset + r.size;
			if (re <= off_lo || rs >= off_hi) {
				nr[n++] = r;
				continue;
			}
			if (rs < off_lo)
				nr[n++] = (struct nx2h_range){ rs, off_lo - rs, r.prot };
			nr[n++] = (struct nx2h_range){ rs > off_lo ? rs : off_lo,
						       (re < off_hi ? re : off_hi) - (rs > off_lo ? rs : off_lo),
						       NX2H_PROT_R };
			if (re > off_hi)
				nr[n++] = (struct nx2h_range){ off_hi, re - off_hi, r.prot };
		}
		if (n > NX2_MAX_RANGES)
			return -NX2_ENOMEM;
		NX2_OP(CODE, 4102, "remap %s for RELRO", img->path);
		START_TIMER(remap);
		int rc = nx2h_image_unmap(img->map_base, img->stage, img->map_len);
		if (!rc)
			rc = nx2h_image_map(img->map_base, img->stage, img->map_len, nr, n);
		STOP_TIMER(remap, relro_ns);
		if (rc) {
			NX2_LOGF(CODE, 4103, "%s: RELRO remap failed: %s", img->path, nx2h_strerror(rc));
			return -NX2_ENOMEM;
		}
		memcpy(img->ranges, nr, (size_t)n * sizeof(nr[0]));
		img->nranges = n;
		img->relro_done = 1;
		return 0;
	}
	/* Same rights as mapped: nothing to do. PROT_NONE on gaps between
	 * segments: those pages stay readable (RO maps uncovered pages R);
	 * reported, no effect on a correct program. */
	for (int i = 0; i < img->nranges; i++) {
		struct nx2h_range r = img->ranges[i];
		if (off_lo >= r.offset && off_hi <= r.offset + r.size && r.prot == prot)
			return 0;
	}
	if (prot == NX2H_PROT_NONE) {
		NX2_LOGD(CODE, 4104, "%s: PROT_NONE inside image kept readable (+%#llx, %llu)", img->path,
			 (unsigned long long)off_lo, (unsigned long long)len);
		return 0;
	}
	NX2_LOGW(CODE, 4105, "%s: rights change inside image refused (+%#llx len %llu prot %d)", img->path,
		 (unsigned long long)off_lo, (unsigned long long)len, prot);
	return -NX2_EACCES;
}

/* execve's check: 1 = aarch64 ELF object, 2 = script (#!), else -ENOEXEC */
int nx2_image_check_fd(int fd, const char *path)
{
	unsigned char h[20];
	long n = lkl_sys_pread64(fd, (char *)h, sizeof(h), 0);
	if (n >= 2 && h[0] == '#' && h[1] == '!')
		return 2;
	if (n == (long)sizeof(h) && !memcmp(h, ELFMAG, SELFMAG) && h[4] == ELFCLASS64 && h[18] == EM_AARCH64) {
		if (h[16] != ET_EXEC)
			return 1;
		/* The shell can still say so. After the point of no return the
		 * program would just be gone. */
		NX2_LOGW(ELF, 6011, "%s: only runs at a fixed address, which the console does not have (GCC's own programs are like that)", path);
	}
	return -NX2_ENOEXEC;
}
