/*
 * Hontoh RTOS - Ingenic X1600E bare-metal startup (_start).
 *
 * Entered from U-Boot at 0x80F00000 (kseg0) via legacy uImage bootm.
 * No libc, no constructors, no Linux: bring up a clean CPU state, clear
 * .bss and call main().  Interrupts stay disabled until the port starts
 * the OST tick (tron_port_timer_start -> Status.IM4|IE).
 *
 * The X1600E has no CP0 Count/Compare timer; only EBase, Status and Cause
 * are touched here.  Cache state is left exactly as U-Boot configured it.
 */

	.set noreorder
	.section .text.boot, "ax", %progbits
	.globl _start
_start:
	/* 1. Mask everything: IE=0, EXL=0, ERL=0, BEV=0, kernel mode,
	 *    CU0|CU1 enabled (CP1 must be usable in kernel mode for the
	 *    hard-float player/libm code). */
	lui	$k0, 0x3000
	mtc0	$k0, $12		/* Status = CU0|CU1 */
	ehb

	/* 2. Leave CP0 EBase alone (the X1600E resets it to the fixed
	 *    exception base while U-Boot/SPL never change it).  The port
	 *    copies its vector page to the current EBase before enabling
	 *    interrupts; see tron_port_x1600.c port_install_vectors(). */

	/* 3. Clear Cause.IP1/IP0 and Cause.IV (dedicated interrupt vector):
	 *    the port serves both EBase+0x180 and EBase+0x200, but clearing
	 *    IV selects the standard general vector and matches the stock
	 *    Linux handler layout. */
	mfc0	$k0, $13		/* Cause */
	ins	$k0, $zero, 8, 2	/* IP1:IP0 = 0 */
	ins	$k0, $zero, 23, 1	/* IV = 0 */
	mtc0	$k0, $13
	ehb

	/* 4. Boot stack. */
	la	$sp, _stack_top

	/* 5. ABI niceties: $gp is unused for addressing (-G0) but kept sane;
	 *    $ra gets a hang address so a stray return never escapes. */
	la	$gp, _gp
	la	$ra, _start_hang

	/* 6. Clear .bss (word-wise; script guarantees 4-byte alignment). */
	la	$a0, _bss_start
	la	$a1, _bss_end
1:
	bgeu	$a0, $a1, 2f
	 sw	$zero, 0($a0)
	addiu	$a0, $a0, 4
	j	1b
	 nop
2:

	/* 7. .data needs no copy: the uImage payload is loaded whole at
	 *    0x80F00000, initialized bytes included (run-from-RAM image). */

	/* 8. C entry: platform early init, console, kernel, selftests.
	 *    main() never returns, but keep a trap door anyway. */
	jal	main
	 nop

_start_hang:
	/* Hard hang with interrupts disabled; unreachable in practice. */
	mtc0	$zero, $12		/* Status = 0, IE off */
	ehb
3:
	wait
	j	3b
	 nop

	/* Mark the stack so a debugger can find the boot context. */
	.globl _boot_stack_top
_boot_stack_top = _stack_top
