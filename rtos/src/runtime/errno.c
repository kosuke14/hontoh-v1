/* Minimal errno/abort support for the freestanding runtime. */
#include <stddef.h>
#include "hontoh/platform.h"

int errno;

int *__errno_location(void)
{
	return &errno;
}

void abort(void)
{
	x1600_uart_puts("\nRTOS abort()\n");
	for (;;)
		__asm__ volatile ("wait");
}

void exit(int status)
{
	(void)status;
	for (;;)
		__asm__ volatile ("wait");
}
