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
	/* 1. Mask everything: IE=0, EXL=0, ERL=0, BEV=0 (vectors come from
	 *    EBase in RAM, not 0xBFC00200), kernel mode, no CU bits yet. */
	mtc0	$zero, $12		/* Status = 0 */
	ehb

	/* 2. Exception base = the 4 KiB-aligned .vector page (kseg0, so
	 *    EBase bit 31 is set, as required). */
	la	$k0, _exception_vector
	mtc0	$k0, $15, 1		/* EBase */
	ehb

	/* 3. Clear Cause.IP1/IP0 (software interrupt pins) in case U-Boot
	 *    left them pending; leave everything else alone. */
	mfc0	$k0, $13		/* Cause */
	ins	$k0, $zero, 8, 2	/* IP1:IP0 = 0 */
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
