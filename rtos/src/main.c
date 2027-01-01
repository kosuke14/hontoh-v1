/*
 * Hontoh RTOS - X1600E bare-metal C entry point.
 *
 * Called from _start (rtos/src/startup.S) with interrupts disabled.  No
 * libc, no constructors: everything is set up explicitly, in order.
 */

#include "tron/tron.h"
#include "hontoh/platform.h"

#include <stdint.h>

/* libgcc-replacement helpers, defined in rtos/src/port/tron_port_x1600.c
 * (no libgcc is linked in the bare-metal image). */
uint64_t __udivdi3(uint64_t n, uint64_t d);
uint64_t __umoddi3(uint64_t n, uint64_t d);

/* Console helpers shared with the selftest (rtos/tests/selftest.c). */
void con_puts(const char *s);
void con_putc(char c);
void con_put_dec(uint64_t v);
void con_put_hex32(uint32_t v);

void selftest_run(void);	/* rtos/tests/selftest.c */

#ifndef HONTOH_NO_BOARD_DRIVERS
void board_v1_init(void);	/* rtos/src/board_v1.c */
#endif

void con_putc(char c)
{
	if (c == '\n')
		x1600_uart_putc('\r');
	x1600_uart_putc(c);
}

void con_puts(const char *s)
{
	while (*s)
		con_putc(*s++);
}

void con_put_hex32(uint32_t v)
{
	static const char hex[] = "0123456789abcdef";
	char buf[11];
	int i;

	buf[0] = '0';
	buf[1] = 'x';
	for (i = 0; i < 8; i++)
		buf[2 + i] = hex[(v >> (28 - 4 * i)) & 0xf];
	buf[10] = '\0';
	con_puts(buf);
}

void con_put_dec(uint64_t v)
{
	char buf[24];
	int i = (int)sizeof(buf) - 1;

	buf[i] = '\0';
	if (v == 0) {
		buf[--i] = '0';
	} else {
		while (v) {
			buf[--i] = (char)('0' + (int)__umoddi3(v, 10u));
			v = __udivdi3(v, 10u);
		}
	}
	con_puts(&buf[i]);
}

int main(void)
{
	ER er;
	SYSTIM up_ms;

	x1600_platform_early_init();
	x1600_uart_early_init();

	con_puts("\n\nHontoh RTOS - Ingenic X1600E bare-metal target\n");
	con_puts("kernel: ");
	con_puts(tron_kernel_version());
	con_puts("\nboot: ");

	er = tron_kernel_init();
	if (er != E_OK) {
		con_puts("tron_kernel_init failed, er=");
		con_put_dec((uint64_t)(uint32_t)(-er));
		con_puts("\n");
		for (;;)
			__asm__ volatile ("wait");
	}
	con_puts("kernel up, tick running\n");

#ifndef HONTOH_NO_BOARD_DRIVERS
	board_v1_init();
#endif

	selftest_run();

	/* Stay alive: the main task sleeps in 5 s beats while the idle
	 * context (prio 63) runs `wait`; every wake/preemption goes through
	 * the OST tick ISR and the real context switch path. */
	con_puts("RTOS idle loop (heartbeat every 5 s)\n");
	for (;;) {
		tk_dly_tsk(5000);
		tk_get_tim(&up_ms);
		con_puts("up ");
		con_put_dec((uint64_t)(uint32_t)up_ms);
		con_puts(" ms\n");
	}
	/* not reached */
	return 0;
}
