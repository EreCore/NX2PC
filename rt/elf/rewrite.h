/* SPDX-License-Identifier: GPL-2.0-or-later
 * Instruction rewriting of guest code before it is mapped.
 *
 * On Horizon every instruction that traps to the kernel ends the whole game
 * process (there is no fault handler for homebrew). So, before an image is
 * mapped, every 4-byte word of its executable segments is classified, and
 * each one that would trap is replaced by a branch to a veneer of its own:
 *
 *   SVC #imm          the Linux system call: veneer enters the dispatcher
 *   BRK / HVC / SMC   __builtin_trap(), debuggers: veneer delivers SIGTRAP
 *                     or SIGILL to the guest process only
 *   MRS of EL1/debug  ID registers (MIDR_EL1, ID_AA64*), which Linux emulates
 *   registers         for EL0 and Horizon does not: veneer loads the value
 *                     NX2PC reports (consistent with AT_HWCAP)
 *   MRS CTR_EL0,      emulated as well (EL0 access depends on SCTLR bits
 *   CNTFRQ_EL0        that are not known for the game's process)
 *   MSR to EL1        SIGILL, as on Linux
 *   MRS CNTVCT_EL0    rewritten in place to CNTPCT_EL0, which libnx itself
 *                     reads at EL0 (no veneer needed)
 *
 * Classification is a linear sweep over 4-byte aligned words. A data word
 * inside an executable segment that happens to have one of these encodings
 * would be changed as well; this is reported per image (count of sites per
 * kind) so that a mismatch with what the program does can be found.
 */
#ifndef NX2_REWRITE_H
#define NX2_REWRITE_H

#include <stddef.h>
#include <stdint.h>

enum nx2_site_kind {
	NX2_SITE_SVC = 1,
	NX2_SITE_TRAP,      /* BRK, HVC, SMC, MSR to EL1, unknown system register */
	NX2_SITE_MRS_EMU,   /* MRS of a register whose value NX2PC supplies */
	NX2_SITE_INPLACE,   /* rewritten in place, no veneer */
};

struct nx2_site {
	uint64_t offset;     /* of the instruction, from the image start */
	uint32_t insn;       /* original encoding */
	uint8_t kind;
	uint8_t rt;          /* MRS destination register */
	uint16_t sysreg;     /* MRS/MSR o0:op1:CRn:CRm:op2 (15 bits) */
	uint64_t value;      /* MRS_EMU: the value to load */
};

struct nx2_rewrite_stats {
	uint32_t svc, brk, hvc_smc, mrs_emu, msr_trap, inplace, sysreg_unknown;
};

/* System register numbers as o0:op1:CRn:CRm:op2 (bits 19..5 of MRS >> 5). */
#define NX2_SYSREG(op0, op1, crn, crm, op2) \
	((uint16_t)((((op0) & 1) << 14) | ((op1) << 11) | ((crn) << 7) | ((crm) << 3) | (op2)))

/* Returns the value NX2PC reports for an emulated MRS, or sets *trap when
 * reading it is not allowed (Linux would deliver SIGILL as well). */
uint64_t nx2_sysreg_value(uint16_t sysreg, int *known, int *trap);

/* Classifies one instruction. Returns 0 (leave alone) or a kind; fills site
 * (offset is left to the caller). May change *insn for NX2_SITE_INPLACE. */
int nx2_classify(uint32_t *insn, struct nx2_site *site);

/* Scans [code, code+len) (4-byte aligned, offset base_off in the image).
 * Calls add() for every site; the insn in memory is left unchanged except
 * for in-place rewrites. Returns the number of sites, or -1 if add failed. */
int nx2_scan(uint8_t *code, uint64_t len, uint64_t base_off,
	     int (*add)(void *ctx, const struct nx2_site *s), void *ctx,
	     struct nx2_rewrite_stats *st);

/* Takes the writes to address 0 out that come right before a program's call
 * of abort(). Returns how many. */
int nx2_quiet_crashes(uint8_t *code, uint64_t len);

/* --- encodings used by the veneer builder --- */
static inline uint32_t nx2_enc_b(uint64_t from, uint64_t to, int *ok)
{
	int64_t d = (int64_t)(to - from);
	*ok = !(d & 3) && d >= -(1LL << 27) && d < (1LL << 27);
	return 0x14000000u | ((uint32_t)(d >> 2) & 0x03ffffffu);
}
static inline uint64_t nx2_dec_b_target(uint64_t at, uint32_t insn)
{
	int64_t imm = (int64_t)(int32_t)((insn & 0x03ffffffu) << 6) >> 6;   /* sign-extend 26 bits */
	return at + (uint64_t)(imm * 4);
}
/* LDR Xt, label (literal), label within +-1 MiB, 4-byte aligned */
static inline uint32_t nx2_enc_ldr_lit(int rt, uint64_t from, uint64_t to, int *ok)
{
	int64_t d = (int64_t)(to - from);
	*ok = !(d & 3) && d >= -(1LL << 20) && d < (1LL << 20);
	return 0x58000000u | (((uint32_t)(d >> 2) & 0x7ffffu) << 5) | (uint32_t)rt;
}
#define NX2_INSN_STP_X16_X30_PRE 0xa9bf7bf0u   /* stp x16, x30, [sp, #-16]! */
#define NX2_INSN_LDP_X16_X30_POST 0xa8c17bf0u  /* ldp x16, x30, [sp], #16 */
#define NX2_INSN_BLR_X16 0xd63f0200u
#define NX2_INSN_NOP 0xd503201fu

#endif
