#ifndef HONTOH_RTOS_PLATFORM_H
#define HONTOH_RTOS_PLATFORM_H

#include <stdint.h>
#include <stddef.h>

/*
 * Hontoh RTOS X1600E platform contract.
 *
 * This interface is implemented by rtos/src/platform/x1600/ without any
 * Linux or POSIX dependency. All addresses and register programming come
 * from the X1600 SoC documentation / SDK clock and timer sources.
 */

/* ---- Boot / clocks ---------------------------------------------------- */

/* Minimal early setup needed before UART/OST use. Idempotent. */
void x1600_platform_early_init(void);

/* ---- UART console ----------------------------------------------------- */

/*
 * Bring up the early console. U-Boot leaves the console UART configured
 * (scratch register 0xa9); use it when present, otherwise initialise UART2
 * on the V1 console pins at 115200 8N1 using the CPM APB clock.
 */
void x1600_uart_early_init(void);
void x1600_uart_putc(char c);
void x1600_uart_puts(const char *s);
/* Non-blocking receive: returns byte 0..255 or -1 when no data is ready. */
int x1600_uart_getc(void);

/* ---- OS timer (OST @ 0x12000000) -------------------------------------- */

/* Free-running 64-bit microsecond clock from OST timer 2 (24 MHz / 16). */
uint64_t x1600_ost_now_us(void);

/*
 * Start periodic OST timer 1 at tick_hz (typically 1000 Hz) and unmask its
 * OST match flag. The CPU's IP4 bit is the port's job; this enables only the
 * timer itself and clears stale flags.
 */
void x1600_ost_tick_init(uint32_t tick_hz);

/* 1 when OST timer 1 match flag is pending. */
int x1600_ost_tick_pending(void);
/* Clear the timer 1 match flag (write-one-to-clear style, per sysost.c). */
void x1600_ost_ack(void);

/* ---- GPIO / CPM helpers (used by later driver phases) ------------------ */

/* Enable the CPM clock gate for a peripheral bit: gate register 0 bits 0..31
 * or register 1 bits 32..63. */
void x1600_cpm_enable_gate(uint32_t gate_bit);
void x1600_cpm_disable_gate(uint32_t gate_bit);
/* Return the APB clock rate in Hz (AHB2 / divider) as currently programmed. */
uint32_t x1600_cpm_apb_hz(void);
uint32_t x1600_cpm_ext_hz(void);

/* Configure one GPIO pin function with optional pull (see soc/gpio.h). */
int x1600_gpio_set_func(uint32_t pin, uint32_t function, int pull);
void x1600_gpio_set_dir(uint32_t pin, int output);
void x1600_gpio_set_value(uint32_t pin, int value);
int x1600_gpio_get_value(uint32_t pin);

#endif /* HONTOH_RTOS_PLATFORM_H */
