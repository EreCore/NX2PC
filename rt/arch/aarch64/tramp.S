/* SPDX-License-Identifier: GPL-2.0-or-later
 * Guest <-> runtime transitions (aarch64).
 *
 * A guest `svc #0` at address S was replaced by `b V`, V being its veneer:
 *   V+0:  stp x16, x30, [sp, #-16]!
 *   V+4:  ldr x16, V+24            (address of nx2_tramp)
 *   V+8:  blr x16                  (x30 = V+12)
 *   V+12: ldp x16, x30, [sp], #16  <- resume point (frame.resume)
 *   V+16: b S+4
 *   V+24: .quad nx2_tramp
 * nx2_tramp saves the complete guest state in the thread's frame, switches to
 * the host thread's stack (and, in the sandbox, its TLS register) and calls
 * nx2_dispatch(). nx2_resume_x16 restores a frame: at an svc site through the
 * veneer (every register exact), elsewhere with `br x16` (x16 lost, which is
 * an intra-procedure scratch register; used for entry points only).
 *
 * Which thread? A key looked up in nx2_key_table: NX2_SIM the host Linux
 * thread id (gettid, answered by the host kernel or qemu-user, needs no
 * TLS); Horizon the address of the thread's TLS region (TPIDRRO_EL0).
 */
#define NX2F_SP 248
#define NX2F_PC 256
#define NX2F_NZCV 264
#define NX2F_FPCR 272
#define NX2F_FPSR 280
#define NX2F_TPIDR 288
#define NX2F_RESUME 296
#define NX2F_HOST_SP 304
#define NX2F_HOST_TP 312
#define NX2F_Q 320
#define NX2T_IN_GUEST 832
#define KEY_TABLE 4096

	.text
	.balign 16
	.global nx2_tramp
	.type nx2_tramp, %function
nx2_tramp:
	/* guest x16 at [sp], guest x30 at [sp+8], guest sp = sp+16, x30 = V+12 */
	sub	sp, sp, #48
	stp	x0, x1, [sp]
	stp	x2, x3, [sp, #16]
	stp	x8, x30, [sp, #32]
#ifdef NX2_SIM
	mov	x8, #178		/* gettid (host Linux / qemu-user) */
	svc	#0
#else
	mrs	x0, tpidrro_el0		/* Horizon: the thread's TLS region, unique per thread */
#endif
	adrp	x1, nx2_key_table
	add	x1, x1, :lo12:nx2_key_table
	and	x2, x0, #(KEY_TABLE - 1)
1:	add	x3, x1, x2, lsl #4
	ldr	x16, [x3]
	cmp	x16, x0
	b.eq	2f
	add	x2, x2, #1
	and	x2, x2, #(KEY_TABLE - 1)
	cbnz	x16, 1b
	/* not found: a guest thread that was never registered cannot be */
	brk	#0x4e58
2:	ldr	x16, [x3, #8]
	/* x16 = thread = frame; leaving guest user code into runtime */
	str	wzr, [x16, #NX2T_IN_GUEST]
	ldp	x0, x1, [sp]
	stp	x0, x1, [x16, #0]
	ldp	x0, x1, [sp, #16]
	stp	x0, x1, [x16, #16]
	ldp	x8, x30, [sp, #32]
	add	sp, sp, #48
	stp	x4, x5, [x16, #32]
	stp	x6, x7, [x16, #48]
	stp	x8, x9, [x16, #64]
	stp	x10, x11, [x16, #80]
	stp	x12, x13, [x16, #96]
	stp	x14, x15, [x16, #112]
	ldr	x0, [sp]		/* guest x16 */
	stp	x0, x17, [x16, #128]
	stp	x18, x19, [x16, #144]
	stp	x20, x21, [x16, #160]
	stp	x22, x23, [x16, #176]
	stp	x24, x25, [x16, #192]
	stp	x26, x27, [x16, #208]
	stp	x28, x29, [x16, #224]
	ldr	x0, [sp, #8]		/* guest x30 */
	str	x0, [x16, #240]
	add	x0, sp, #16
	str	x0, [x16, #NX2F_SP]
	str	x30, [x16, #NX2F_RESUME]
	mrs	x0, nzcv
	str	x0, [x16, #NX2F_NZCV]
	mrs	x0, fpcr
	mrs	x1, fpsr
	stp	x0, x1, [x16, #NX2F_FPCR]
	mrs	x0, tpidr_el0
	str	x0, [x16, #NX2F_TPIDR]
	add	x0, x16, #NX2F_Q
	stp	q0, q1, [x0, #0]
	stp	q2, q3, [x0, #32]
	stp	q4, q5, [x0, #64]
	stp	q6, q7, [x0, #96]
	stp	q8, q9, [x0, #128]
	stp	q10, q11, [x0, #160]
	stp	q12, q13, [x0, #192]
	stp	q14, q15, [x0, #224]
	stp	q16, q17, [x0, #256]
	stp	q18, q19, [x0, #288]
	stp	q20, q21, [x0, #320]
	stp	q22, q23, [x0, #352]
	stp	q24, q25, [x0, #384]
	stp	q26, q27, [x0, #416]
	stp	q28, q29, [x0, #448]
	stp	q30, q31, [x0, #480]
	/* to the host */
	ldr	x0, [x16, #NX2F_HOST_TP]
	msr	tpidr_el0, x0
	ldr	x0, [x16, #NX2F_HOST_SP]
	mov	sp, x0
	mov	x0, x16
	bl	nx2_dispatch
	mov	x16, x0
	b	nx2_resume_x16
	.size nx2_tramp, . - nx2_tramp

	.global nx2_resume_x16
	.type nx2_resume_x16, %function
nx2_resume_x16:
	add	x0, x16, #NX2F_Q
	ldp	q0, q1, [x0, #0]
	ldp	q2, q3, [x0, #32]
	ldp	q4, q5, [x0, #64]
	ldp	q6, q7, [x0, #96]
	ldp	q8, q9, [x0, #128]
	ldp	q10, q11, [x0, #160]
	ldp	q12, q13, [x0, #192]
	ldp	q14, q15, [x0, #224]
	ldp	q16, q17, [x0, #256]
	ldp	q18, q19, [x0, #288]
	ldp	q20, q21, [x0, #320]
	ldp	q22, q23, [x0, #352]
	ldp	q24, q25, [x0, #384]
	ldp	q26, q27, [x0, #416]
	ldp	q28, q29, [x0, #448]
	ldp	q30, q31, [x0, #480]
	ldp	x0, x1, [x16, #NX2F_FPCR]
	msr	fpcr, x0
	msr	fpsr, x1
	ldr	x0, [x16, #NX2F_NZCV]
	msr	nzcv, x0
	ldr	x0, [x16, #NX2F_TPIDR]
	msr	tpidr_el0, x0
	ldr	x30, [x16, #NX2F_RESUME]
	ldr	x0, [x16, #NX2F_SP]
	mov	w1, #1
	str	w1, [x16, #NX2T_IN_GUEST]
	cbz	x30, 5f
	/* at an svc site: the veneer pops x16 and x30 */
	sub	x0, x0, #16
	ldr	x1, [x16, #128]
	str	x1, [x0]
	ldr	x1, [x16, #240]
	str	x1, [x0, #8]
	mov	sp, x0
	ldp	x0, x1, [x16, #0]
	ldp	x2, x3, [x16, #16]
	ldp	x4, x5, [x16, #32]
	ldp	x6, x7, [x16, #48]
	ldp	x8, x9, [x16, #64]
	ldp	x10, x11, [x16, #80]
	ldp	x12, x13, [x16, #96]
	ldp	x14, x15, [x16, #112]
	ldr	x17, [x16, #136]
	ldp	x18, x19, [x16, #144]
	ldp	x20, x21, [x16, #160]
	ldp	x22, x23, [x16, #176]
	ldp	x24, x25, [x16, #192]
	ldp	x26, x27, [x16, #208]
	ldp	x28, x29, [x16, #224]
	ret
5:	/* elsewhere (program entry, signal handler): pc via x16 */
	mov	sp, x0
	ldr	x30, [x16, #240]
	ldp	x0, x1, [x16, #0]
	ldp	x2, x3, [x16, #16]
	ldp	x4, x5, [x16, #32]
	ldp	x6, x7, [x16, #48]
	ldp	x8, x9, [x16, #64]
	ldp	x10, x11, [x16, #80]
	ldp	x12, x13, [x16, #96]
	ldp	x14, x15, [x16, #112]
	ldr	x17, [x16, #136]
	ldp	x18, x19, [x16, #144]
	ldp	x20, x21, [x16, #160]
	ldp	x22, x23, [x16, #176]
	ldp	x24, x25, [x16, #192]
	ldp	x26, x27, [x16, #208]
	ldp	x28, x29, [x16, #224]
	ldr	x16, [x16, #NX2F_PC]
	br	x16
	.size nx2_resume_x16, . - nx2_resume_x16

	/* nx2_enter_asm(thread): leaves the host for the guest. The host stack
	 * below the caller's frame becomes the thread's syscall stack. */
	.global nx2_enter_asm
	.type nx2_enter_asm, %function
nx2_enter_asm:
	mov	x16, x0
	mov	x1, sp
	sub	x1, x1, #1024
	and	x1, x1, #~15
	str	x1, [x16, #NX2F_HOST_SP]
	mrs	x1, tpidr_el0
	str	x1, [x16, #NX2F_HOST_TP]
	b	nx2_resume_x16
	.size nx2_enter_asm, . - nx2_enter_asm

	/* nx2_hostcall: single-address-space guest -> host GPU function bridge.
	 * Entered from a W^X guest thunk with x16 = host function pointer,
	 * x0..x8 & q0..q7 = call arguments, [sp, #0..63] = stack arguments.
	 * Switches tpidr_el0 to host TLS, invokes host fn, restores guest TLS. */
	.balign 16
	.global nx2_hostcall
	.type nx2_hostcall, %function
nx2_hostcall:
	mov	x17, sp
	sub	sp, sp, #320
	stp	x29, x30, [sp, #64]
	stp	x19, x20, [sp, #80]
	stp	x21, x22, [sp, #96]
	mov	x20, x17		/* orig guest sp */
	mov	x21, x16		/* target host function */
	stp	x0, x1, [sp, #112]
	stp	x2, x3, [sp, #128]
	stp	x4, x5, [sp, #144]
	stp	x6, x7, [sp, #160]
	str	x8, [sp, #176]
	stp	q0, q1, [sp, #192]
	stp	q2, q3, [sp, #224]
	stp	q4, q5, [sp, #256]
	stp	q6, q7, [sp, #288]
	/* Forward up to 8 stack arguments (64 bytes) */
	ldp	x0, x1, [x20, #0]
	stp	x0, x1, [sp, #0]
	ldp	x0, x1, [x20, #16]
	stp	x0, x1, [sp, #16]
	ldp	x0, x1, [x20, #32]
	stp	x0, x1, [sp, #32]
	ldp	x0, x1, [x20, #48]
	stp	x0, x1, [sp, #48]
#ifdef NX2_SIM
	mov	x8, #178		/* gettid */
	svc	#0
#else
	mrs	x0, tpidrro_el0
#endif
	adrp	x1, nx2_key_table
	add	x1, x1, :lo12:nx2_key_table
	and	x2, x0, #(KEY_TABLE - 1)
10:	add	x3, x1, x2, lsl #4
	ldr	x16, [x3]
	cmp	x16, x0
	b.eq	11f
	add	x2, x2, #1
	and	x2, x2, #(KEY_TABLE - 1)
	cbnz	x16, 10b
	brk	#0x4e59
11:	ldr	x22, [x3, #8]
	str	wzr, [x22, #NX2T_IN_GUEST]
	str	x21, [x22, #840]	/* last GPU host function */
	str	x30, [x22, #848]	/* caller in guest code */
	mrs	x19, tpidr_el0
	ldr	x0, [x22, #NX2F_HOST_TP]
	msr	tpidr_el0, x0
	ldp	q0, q1, [sp, #192]
	ldp	q2, q3, [sp, #224]
	ldp	q4, q5, [sp, #256]
	ldp	q6, q7, [sp, #288]
	ldp	x0, x1, [sp, #112]
	ldp	x2, x3, [sp, #128]
	ldp	x4, x5, [sp, #144]
	ldp	x6, x7, [sp, #160]
	ldr	x8, [sp, #176]
	blr	x21
	msr	tpidr_el0, x19
	mov	w16, #1
	str	w16, [x22, #NX2T_IN_GUEST]
	ldp	x29, x30, [sp, #64]
	ldp	x19, x20, [sp, #80]
	ldp	x21, x22, [sp, #96]
	add	sp, sp, #320
	ret
	.size nx2_hostcall, . - nx2_hostcall

	.balign 16
	.global nx2_fault_switch_and_recover
	.type nx2_fault_switch_and_recover, %function
nx2_fault_switch_and_recover:
	/* x0 = host_sp, x1 = host_tp, x2 = recovery fn, x3 = thread arg */
	msr	tpidr_el0, x1
	mov	sp, x0
	mov	x0, x3
	mov	x29, xzr
	mov	x30, xzr
	br	x2
	.size nx2_fault_switch_and_recover, . - nx2_fault_switch_and_recover

	.balign 4
	.global nx2_gpu_missing_stub
	.type nx2_gpu_missing_stub, %function
nx2_gpu_missing_stub:
	mov	x0, #-7			/* VK_ERROR_EXTENSION_NOT_PRESENT */
	ret
	.size nx2_gpu_missing_stub, . - nx2_gpu_missing_stub

	.bss
	.balign 16
	.global nx2_key_table
nx2_key_table:
	.space KEY_TABLE * 16
	.section .note.GNU-stack,"",%progbits
