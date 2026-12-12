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
	/* x16 = thread = frame */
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

	.bss
	.balign 16
	.global nx2_key_table
nx2_key_table:
	.space KEY_TABLE * 16
	.section .note.GNU-stack,"",%progbits
