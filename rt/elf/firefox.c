/* SPDX-License-Identifier: GPL-2.0-or-later
 * SpiderMonkey 161.0.1, GNU build-id cdf9f746b1e0c09206e6be75ff475ab177a8baaa.
 * On Linux MapAlignedPages ignores Commit::No, and MarkPagesInUseHard
 * just checks alignment and returns true. Without demand paging that costs
 * 128 MiB per JS runtime. Restore the reserve/commit contract at those two
 * sites, before the loader scans for syscalls. Never guess from mmap size.
 * The grow calls include both semispaces, including growth beyond 64 MiB.
 * A failed reservation returns NULL, a failed grow returns false.
 */
#include <string.h>
#include "firefox.h"

#define MOV_W8(n) (0x52800008u | (((n) & 0xffffu) << 5))
#define MOVK_W8(n) (0x72a00008u | (((n) >> 16) << 5))
#define SVC 0xd4000001u
#define RET 0xd65f03c0u

int nx2_nursery_rewrite(uint8_t *image, uint64_t span, uint64_t fingerprint)
{
	/* Layout, section headers and ALL executable bytes, computed already
	 * by the plan cache. Check the original words on every load as well. */
	enum { RESERVE = 0x7c7a8ec, COMMIT = 0x7c40374 };
	static const uint32_t reserve[] = { 0x0a200103, 0x52a10000, 0x97ff1190, 0xb4000420, 0x52a10009 };
	static const uint32_t commit[] = { 0xf81f0ffe, 0x97ffffa2, 0x52800020, 0xf84107fe, RET };
	static const uint32_t r[] = { MOV_W8(NX2_SYS_NURSERY_RESERVE), MOVK_W8(NX2_SYS_NURSERY_RESERVE), SVC };
	static const uint32_t c[] = { MOV_W8(NX2_SYS_GC_COMMIT), MOVK_W8(NX2_SYS_GC_COMMIT), SVC, RET };
	if (fingerprint != UINT64_C(0xd91c96b3f05f88e9) || span < RESERVE + sizeof(reserve) ||
	    memcmp(image + RESERVE, reserve, sizeof(reserve)) || memcmp(image + COMMIT, commit, sizeof(commit)))
		return 0;
	memcpy(image + RESERVE, r, sizeof(r));
	memcpy(image + COMMIT, c, sizeof(c));
	return 1;
}

/* Firefox 161.0.1, build-id 50303f1b5edfb75a8d282812b18f244725ce22d6.
 * This executable overrides libc abort(). Its mozalloc_abort writes a
 * diagnostic, stores to address zero, then calls abort(), which in turn
 * calls mozalloc_abort. After nx2_quiet_crashes removes the store this
 * can recurse until the guest overflows its stack (consistent with S67/69).
 * Keep the original diagnostic and stop at abort() with SIGABRT. */
int nx2_firefox_abort_rewrite(uint8_t *image, uint64_t span, uint64_t fingerprint)
{
	enum { MOZALLOC = 0x485f8, END_MOZALLOC = 0x48634, ABORT = 0x4864c };
	static const uint32_t save_lr = 0xf81e0ffe; /* str x30,[sp,#-32]! */
	static const uint32_t tail[] = {
		0xaa1f03e8, 0xf945e129, 0xf9000133, 0x52800409, 0xf9000109, 0x94000001,
		0xf81f0ffe, 0xd503201f, 0x50e29120, 0x97ffffe8
	};
	static const uint32_t stop[] = { MOV_W8(NX2_SYS_MOZ_ABORT), MOVK_W8(NX2_SYS_MOZ_ABORT), SVC };
	if (fingerprint != UINT64_C(0x4dfadcd64a1076e8) || span < END_MOZALLOC + sizeof(tail) ||
	    memcmp(image + MOZALLOC, &save_lr, sizeof(save_lr)) ||
	    memcmp(image + END_MOZALLOC, tail, sizeof(tail)))
		return 0;
	/* The bl at 0x48648 overwrote the actual caller with the same address
	 * on every abort. Recover the caller in guest code and fall through
	 * into the non-returning abort veneer. No host read of the guest stack. */
	static const uint32_t caller[] = { 0xf94003fe, 0xd503201f, 0xd503201f }; /* ldr x30,[sp]; nop; nop */
	memcpy(image + ABORT - sizeof(caller), caller, sizeof(caller));
	memcpy(image + ABORT, stop, sizeof(stop));
	return 1;
}

static int words_equal(const uint8_t *image, uint64_t span, uint64_t at, const uint32_t *w, size_t n)
{
	return at + n * 4 <= span && !memcmp(image + at, w, n * 4);
}

static uint32_t bl_to(uint64_t from, uint64_t to)
{
	return 0x94000000u | ((uint32_t)((int64_t)(to - from) / 4) & 0x03ffffffu);
}

/* LibreWolf 162.0.1-1 (official linux-arm64 package, libxul.so SHA-256 b70b14c961d8a760...):
 * the same contiguous 128 MiB nursery as Firefox 161, compiled
 * differently. MarkPagesInUseHard is inlined, so its four nursery call
 * sites (Space::grow for both semispaces, at init and on resize) only call
 * CheckDecommit, an assertion-only alignment check. CheckDecommit becomes
 * "ret", and the four words after its entry hold the commit veneer the
 * nursery sites now call. All original words are checked before any write. */
int nx2_librewolf_nursery_rewrite(uint8_t *image, uint64_t span)
{
	enum { RESERVE = 0x52646c8, CHECK = 0x5263914, VENEER = CHECK + 4 };
	static const uint32_t reserve[] = { 0xd0032368, 0x52800029, 0x52a10000, 0x397bd108, 0x52a00201,
					    0x0a280122, 0x97fffd63, 0xb4000900, 0x52a10009, 0xf9406e74 };
	static const uint32_t check[] = { 0xf81f0ffe, 0xb4000180, 0xb4000281, 0xd00323c8, 0xf940cd08,
					  0x9ac80809, 0x9b088129, 0xb5000309 };
	static const struct { uint64_t at; uint32_t ctx[6]; unsigned n; } sites[] = {
		{ 0x5264718, { 0xb40005b4, 0xaa1403e1, 0x97fffc7d }, 3 },
		{ 0x52647dc, { 0xb4ffffd4, 0xf9404260, 0xaa1403e1, 0x97fffc4b }, 4 },
		{ 0x48ce424, { 0xeb1603a1, 0x54000080, 0xf9401268, 0x8b160100, 0x94265538 }, 5 },
		{ 0x48cf840, { 0xf9406e68, 0xeb0803a1, 0x54000800, 0xf9404269, 0x8b080120, 0x94265030 }, 6 },
	};
	if (!words_equal(image, span, RESERVE, reserve, 10) || !words_equal(image, span, CHECK, check, 8))
		return 0;
	for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
		uint64_t bl = sites[i].at + 4 * (sites[i].n - 1);
		if (!words_equal(image, span, sites[i].at, sites[i].ctx, sites[i].n) ||
		    sites[i].ctx[sites[i].n - 1] != bl_to(bl, CHECK))
			return 0;
	}
	/* reserve: mov w1 / bic w2 / bl MapAlignedPages -> nursery reservation */
	static const uint32_t r[] = { MOV_W8(NX2_SYS_NURSERY_RESERVE), MOVK_W8(NX2_SYS_NURSERY_RESERVE), SVC };
	memcpy(image + RESERVE + 16, r, sizeof(r));
	static const uint32_t v[] = { RET, MOV_W8(NX2_SYS_GC_COMMIT), MOVK_W8(NX2_SYS_GC_COMMIT), SVC, RET };
	memcpy(image + CHECK, v, sizeof(v));
	for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
		uint64_t bl = sites[i].at + 4 * (sites[i].n - 1);
		uint32_t to = bl_to(bl, VENEER);
		memcpy(image + bl, &to, 4);
	}
	return 1;
}

/* LibreWolf 162.0.1-1 executable: abort() and mozalloc_abort() call each
 * other as in Firefox 161, but they are not adjacent. Keep the diagnostic
 * store, recover the caller of mozalloc_abort and stop with SIGABRT; direct
 * abort() callers stop at abort's entry. */
int nx2_librewolf_abort_rewrite(uint8_t *image, uint64_t span)
{
	enum { MOZALLOC = 0xc4630, TAIL = MOZALLOC + 0x30, ABORT = 0x32f90 };
	static const uint32_t moz[] = { 0xf81e0ffe, 0xa9014ff4, 0xd0000214, 0xaa0003f3, 0xf9439694, 0xf9400281,
					0x9400c1c2, 0xf9400281, 0x52800140, 0x9400c20f, 0xb00002a9, 0x9102a129,
					0xaa1f03e8, 0xf9000133, 0x52800409, 0xf9000109, 0x97fdba48 };
	static const uint32_t ab[] = { 0xf81f0ffe, 0xb0fffee0, 0x913fb400, 0x940245a5 };
	if (!words_equal(image, span, MOZALLOC, moz, 17) || !words_equal(image, span, ABORT, ab, 4) ||
	    moz[16] != bl_to(TAIL + 16, ABORT) || ab[3] != bl_to(ABORT + 12, MOZALLOC))
		return 0;
	static const uint32_t tail[] = { 0xf9000133 /* str x19,[x9] */, 0xf94003fe /* ldr x30,[sp] */,
					 MOV_W8(NX2_SYS_MOZ_ABORT), MOVK_W8(NX2_SYS_MOZ_ABORT), SVC };
	static const uint32_t stop[] = { MOV_W8(NX2_SYS_MOZ_ABORT), MOVK_W8(NX2_SYS_MOZ_ABORT), SVC };
	memcpy(image + TAIL, tail, sizeof(tail));
	memcpy(image + ABORT, stop, sizeof(stop));
	return 1;
}
