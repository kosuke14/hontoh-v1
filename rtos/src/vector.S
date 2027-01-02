/*
 * Hontoh RTOS - X1600E (MIPS32r2) exception vector page and trap handler.
 *
 * EBase points at the 4 KiB-aligned .vector section (see link.x1600.ld).
 * With Status.IV = 0 the general exception/interrupt vector is EBase+0x180;
 * the timer (OST) arrives there as Cause.IP4.  Every trap - interrupt,
 * syscall (voluntary context switch) or fault - funnels into
 * trap_handler_full, which:
 *
 *   1. saves a full register frame on the *current task's* stack (each task
 *      owns its stack, so ISR frames and voluntary-switch frames have the
 *      same shape and are interchangeable).  The frame carries the integer
 *      registers, HI/LO, CP0 state and the complete CP1 state (32 x 32-bit
 *      FPRs and FCSR): the player is a hard-float MIPS32r2 image, so a
 *      preempting context switch must preserve the FPU registers too.
 *   2. calls the C dispatcher tron_port_trap(frame) which acks the timer,
 *      runs the tick hook, expires deadlines and picks the next task,
 *   3. restores the winning task's frame and eret's.
 *
 * Only $k0/$k1 are used as scratch.  They are reserved for the kernel by the
 * MIPS ABI and are never allocated by the compiler, so their pre-trap values
 * are not preserved (same convention as Linux).  Slot 26/27 exist in the
 * frame for layout uniformity but are not restored.
 *
 * All saved frame SR values contain EXL=1 (hardware sets it before the
 * handler runs, and manufactured frames for new tasks also set EXL=1 so the
 * eret clears it).  That keeps the mtc0-Status..eret window interrupt-safe:
 * EXL=1 masks everything until the eret itself drops EXL.
 */

	.set noreorder
	.set noat

	.equ FR_R0,     0	/* r[i] at 4*i; r0..r31 */
	.equ FR_HI,   128
	.equ FR_LO,   132
	.equ FR_PC,   136	/* return PC (EPC, +4 for syscall) */
	.equ FR_SR,   140	/* pre-trap Status (EXL=1) */
	.equ FR_CAUSE,144
	.equ FR_BA,   148	/* BadVAddr (diagnostics) */
	.equ FR_FPR0, 160	/* $f0..$f31, 4 bytes each (FR=0, 32-bit FPRs) */
	.equ FR_FCSR, 288	/* FPU control/status register */
	.equ FRAME_SZ,304	/* FPRs end at 288, FCSR + pad to 16-byte size */

/* ------------------------------------------------------------------ */
/* Vector page                                                         */
/* ------------------------------------------------------------------ */
	.section .vector, "ax", %progbits
	.globl _exception_vector
_exception_vector:

	/* +0x000: not fetched while IV=0 (reset/TLB refill only with IV=1
	 * or BEV=1).  Poison slot so stray execution is visible. */
	wait
	j	_exception_vector
	 nop

	.org 0x100			/* cache error vector */
	j	trap_handler_full
	 nop

	.org 0x180			/* general exception vector (IV=0) */
trap_general:
	j	trap_handler_full
	 nop

	.org 0x1c0			/* spare: keep the page deterministic */
	wait
	j	_exception_vector

	.org 0x200			/* dedicated interrupt vector (IV=1) */
trap_interrupt_iv:
	j	trap_handler_full
	 nop

	.org 0x3ff			/* pad the page to exactly 1 KiB */
	.byte	0
	 nop

/* ------------------------------------------------------------------ */
/* Full trap handler (.text, cached kseg0 like the vector page)        */
/* ------------------------------------------------------------------ */
	.section .text, "ax", %progbits
	.globl trap_handler_full
trap_handler_full:
	/* Entry: only $k0/$k1 usable; $sp = interrupted task's stack. */
	addiu	$k1, $sp, -FRAME_SZ	/* $k1 = frame base */

	sw	$1,  4($k1)
	sw	$2,  8($k1)
	sw	$3, 12($k1)
	sw	$4, 16($k1)
	sw	$5, 20($k1)
	sw	$6, 24($k1)
	sw	$7, 28($k1)
	sw	$8, 32($k1)
	sw	$9, 36($k1)
	sw	$10, 40($k1)
	sw	$11, 44($k1)
	sw	$12, 48($k1)
	sw	$13, 52($k1)
	sw	$14, 56($k1)
	sw	$15, 60($k1)
	sw	$16, 64($k1)
	sw	$17, 68($k1)
	sw	$18, 72($k1)
	sw	$19, 76($k1)
	sw	$20, 80($k1)
	sw	$21, 84($k1)
	sw	$22, 88($k1)
	sw	$23, 92($k1)
	sw	$24, 96($k1)
	sw	$25, 100($k1)
	sw	$28, 112($k1)
	sw	$29, 116($k1)
	sw	$30, 120($k1)
	sw	$31, 124($k1)
	sw	$k0, 104($k1)		/* slot 26: clobbered value, not restored */
	sw	$zero, 108($k1)		/* slot 27: $k1 is the frame base */

	mfc0	$k0, $12		/* Status (EXL=1) */
	sw	$k0, FR_SR($k1)
	mfc0	$k0, $13		/* Cause */
	sw	$k0, FR_CAUSE($k1)
	mfc0	$k0, $8			/* BadVAddr */
	sw	$k0, FR_BA($k1)
	mfc0	$k0, $14		/* EPC */
	sw	$k0, FR_PC($k1)
	mflo	$k0
	sw	$k0, FR_LO($k1)
	mfhi	$k0
	sw	$k0, FR_HI($k1)

	/* CP1 state: every FPR (32-bit, FR=0 like the o32 ABI) and FCSR.
	 * Status.CU1 is set for the whole image, so CP1 is reachable here
	 * even with EXL=1. */
	swc1	$f0,  FR_FPR0+0($k1)
	swc1	$f1,  FR_FPR0+4($k1)
	swc1	$f2,  FR_FPR0+8($k1)
	swc1	$f3,  FR_FPR0+12($k1)
	swc1	$f4,  FR_FPR0+16($k1)
	swc1	$f5,  FR_FPR0+20($k1)
	swc1	$f6,  FR_FPR0+24($k1)
	swc1	$f7,  FR_FPR0+28($k1)
	swc1	$f8,  FR_FPR0+32($k1)
	swc1	$f9,  FR_FPR0+36($k1)
	swc1	$f10, FR_FPR0+40($k1)
	swc1	$f11, FR_FPR0+44($k1)
	swc1	$f12, FR_FPR0+48($k1)
	swc1	$f13, FR_FPR0+52($k1)
	swc1	$f14, FR_FPR0+56($k1)
	swc1	$f15, FR_FPR0+60($k1)
	swc1	$f16, FR_FPR0+64($k1)
	swc1	$f17, FR_FPR0+68($k1)
	swc1	$f18, FR_FPR0+72($k1)
	swc1	$f19, FR_FPR0+76($k1)
	swc1	$f20, FR_FPR0+80($k1)
	swc1	$f21, FR_FPR0+84($k1)
	swc1	$f22, FR_FPR0+88($k1)
	swc1	$f23, FR_FPR0+92($k1)
	swc1	$f24, FR_FPR0+96($k1)
	swc1	$f25, FR_FPR0+100($k1)
	swc1	$f26, FR_FPR0+104($k1)
	swc1	$f27, FR_FPR0+108($k1)
	swc1	$f28, FR_FPR0+112($k1)
	swc1	$f29, FR_FPR0+116($k1)
	swc1	$f30, FR_FPR0+120($k1)
	swc1	$f31, FR_FPR0+124($k1)
	cfc1	$k0, $31
	sw	$k0, FR_FCSR($k1)

	move	$sp, $k1		/* C code runs on the frame */
	move	$a0, $k1
	jal	tron_port_trap
	 nop				/* returns frame to restore in $v0 */

	/* Restore the frame the dispatcher chose. */
	move	$k1, $v0
	lw	$1,  4($k1)
	lw	$2,  8($k1)
	lw	$3, 12($k1)
	lw	$4, 16($k1)
	lw	$5, 20($k1)
	lw	$6, 24($k1)
	lw	$7, 28($k1)
	lw	$8, 32($k1)
	lw	$9, 36($k1)
	lw	$10, 40($k1)
	lw	$11, 44($k1)
	lw	$12, 48($k1)
	lw	$13, 52($k1)
	lw	$14, 56($k1)
	lw	$15, 60($k1)
	lw	$16, 64($k1)
	lw	$17, 68($k1)
	lw	$18, 72($k1)
	lw	$19, 76($k1)
	lw	$20, 80($k1)
	lw	$21, 84($k1)
	lw	$22, 88($k1)
	lw	$23, 92($k1)
	lw	$24, 96($k1)
	lw	$25, 100($k1)
	lw	$28, 112($k1)
	lw	$30, 120($k1)
	lw	$31, 124($k1)

	/* CP1 state: restore all FPRs and FCSR before returning to the task. */
	lwc1	$f0,  FR_FPR0+0($k1)
	lwc1	$f1,  FR_FPR0+4($k1)
	lwc1	$f2,  FR_FPR0+8($k1)
	lwc1	$f3,  FR_FPR0+12($k1)
	lwc1	$f4,  FR_FPR0+16($k1)
	lwc1	$f5,  FR_FPR0+20($k1)
	lwc1	$f6,  FR_FPR0+24($k1)
	lwc1	$f7,  FR_FPR0+28($k1)
	lwc1	$f8,  FR_FPR0+32($k1)
	lwc1	$f9,  FR_FPR0+36($k1)
	lwc1	$f10, FR_FPR0+40($k1)
	lwc1	$f11, FR_FPR0+44($k1)
	lwc1	$f12, FR_FPR0+48($k1)
	lwc1	$f13, FR_FPR0+52($k1)
	lwc1	$f14, FR_FPR0+56($k1)
	lwc1	$f15, FR_FPR0+60($k1)
	lwc1	$f16, FR_FPR0+64($k1)
	lwc1	$f17, FR_FPR0+68($k1)
	lwc1	$f18, FR_FPR0+72($k1)
	lwc1	$f19, FR_FPR0+76($k1)
	lwc1	$f20, FR_FPR0+80($k1)
	lwc1	$f21, FR_FPR0+84($k1)
	lwc1	$f22, FR_FPR0+88($k1)
	lwc1	$f23, FR_FPR0+92($k1)
	lwc1	$f24, FR_FPR0+96($k1)
	lwc1	$f25, FR_FPR0+100($k1)
	lwc1	$f26, FR_FPR0+104($k1)
	lwc1	$f27, FR_FPR0+108($k1)
	lwc1	$f28, FR_FPR0+112($k1)
	lwc1	$f29, FR_FPR0+116($k1)
	lwc1	$f30, FR_FPR0+120($k1)
	lwc1	$f31, FR_FPR0+124($k1)
	lw	$k0, FR_FCSR($k1)
	ctc1	$k0, $31
	lw	$k0, FR_HI($k1)
	mthi	$k0
	lw	$k0, FR_LO($k1)
	mtlo	$k0
	lw	$k0, FR_PC($k1)
	mtc0	$k0, $14		/* EPC */
	lw	$k0, FR_SR($k1)
	mtc0	$k0, $12		/* Status (EXL=1: still masked) */
	ehb
	lw	$29, 116($k1)		/* $sp last, straight off the frame */
	eret				/* PC = EPC, Status.EXL = 0 */

/* ------------------------------------------------------------------ */
/* Voluntary switch: executed in task context by the port.             */
/* The syscall trap saves the caller's frame; the dispatcher decides   */
/* who runs next.  On resume, execution continues right after the      */
/* syscall (the dispatcher advanced the saved PC by 4).                */
/* ------------------------------------------------------------------ */
	.globl tron_port_syscall_switch
tron_port_syscall_switch:
	syscall
	jr	$ra
	 nop
