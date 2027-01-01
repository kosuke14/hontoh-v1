/*
 * Hontoh RTOS player glue - setjmp/longjmp for MIPS32r2 o32.
 *
 * FreeType's error paths (ftsystem.o) use _setjmp/longjmp, and a real
 * implementation is small: the o32 callee-saved set plus $sp, $ra, $fp
 * and $gp.  The glibc jmp_buf for o32 holds exactly these (see
 * <bits/setjmp.h>: __pc, __sp, __regs[8] = s0..s7, __fp, __gp), so the
 * words are laid out in that order inside the buffer glibc hands us.
 * There is no signal mask to save on this platform, so setjmp and
 * _setjmp are the same function.
 *
 * Both functions are leaf, so $ra/$sp still hold the caller's values
 * when the asm runs; s0-s7/s8/gp are callee-saved by definition.
 */
#include <setjmp.h>
#include <stddef.h>

int _setjmp(jmp_buf env)
{
	register long a0 asm("a0") = (long)env;

	asm volatile (
		"sw	$ra,  0(%0)\n\t"
		"sw	$sp,  4(%0)\n\t"
		"sw	$s0,  8(%0)\n\t"
		"sw	$s1, 12(%0)\n\t"
		"sw	$s2, 16(%0)\n\t"
		"sw	$s3, 20(%0)\n\t"
		"sw	$s4, 24(%0)\n\t"
		"sw	$s5, 28(%0)\n\t"
		"sw	$s6, 32(%0)\n\t"
		"sw	$s7, 36(%0)\n\t"
		"sw	$fp, 40(%0)\n\t"
		"sw	$gp, 44(%0)\n\t"
		: : "r"(a0) : "memory");
	return 0;
}

void longjmp(jmp_buf env, int val)
{
	register long a0 asm("a0") = (long)env;
	register long v0 asm("v0") = val ? val : 1;

	asm volatile (
		"lw	$ra,  0(%0)\n\t"
		"lw	$sp,  4(%0)\n\t"
		"lw	$s0,  8(%0)\n\t"
		"lw	$s1, 12(%0)\n\t"
		"lw	$s2, 16(%0)\n\t"
		"lw	$s3, 20(%0)\n\t"
		"lw	$s4, 24(%0)\n\t"
		"lw	$s5, 28(%0)\n\t"
		"lw	$s6, 32(%0)\n\t"
		"lw	$s7, 36(%0)\n\t"
		"lw	$fp, 40(%0)\n\t"
		"lw	$gp, 44(%0)\n\t"
		"jr	$ra\n\t"
		: : "r"(a0), "r"(v0)
		: "memory");
	__builtin_unreachable();
}

/* glibc spells setjmp as __sigsetjmp(env, savesigs); with no signals to
 * preserve the mask save is a no-op. */
int __sigsetjmp(jmp_buf env, int savemask)
{
	(void)savemask;
	return _setjmp(env);
}

/* glibc's <setjmp.h> spells setjmp as a macro for _setjmp; take the real
 * symbol back so code that takes its address still links. */
#undef setjmp
int setjmp(jmp_buf env)
{
	return _setjmp(env);
}
