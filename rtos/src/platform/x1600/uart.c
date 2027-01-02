/*
 * X1600E early console UART.
 *
 * U-Boot leaves its console configured and marks it by writing 0xa9 to
 * the scratch register (kernel early_printk.c probes all four UARTs for
 * that value). When found, use that port as-is; otherwise fall back to
 * UART2 on the V1 console pins (PB0 TX / PB1 RX, function 1, per stock
 * dts uart2-pb) at 3,000,000 8N1 from the CPM APB clock.
 *
 * UART input clock = gate_uartN parent = div_apb (clk-x1600.c), baud =
 * apb_hz / (16 * divisor) with UME sample mode at UMR = 16.
 */
#include "hontoh/platform.h"
#include "x1600_regs.h"

#define UART_CONSOLE_BAUD   3000000u	/* V1 U-Boot/kernel console=ttyS2,3000000n8 */
#define UART_FB_PORT        2u      /* V1 fallback: UART2 */

static volatile uint32_t *uart_base; /* kseg1, word-indexed regs */
static uint8_t uart_ready;

static uint32_t uart_rd(uint32_t off)
{
    return uart_base[off >> 2u];
}

static void uart_wr(uint32_t off, uint32_t v)
{
    uart_base[off >> 2u] = v;
}

static void uart2_fallback_init(void)
{
    uint32_t base = X1600_UART_BASE_N(UART_FB_PORT);
    uint32_t apb = x1600_cpm_apb_hz();
    uint32_t div;

    if (apb == 0u)
        apb = X1600_EXTAL_HZ; /* clock tree not up: best effort */

    x1600_cpm_enable_gate(X1600_GATE_UART0 + UART_FB_PORT);

    /* V1 console pins: PB0/PB1 -> UART2, no pull (stock dts). */
    x1600_gpio_set_func(X1600_GPIO_PB(0), X1600_GPIO_FUNC_1,
                        X1600_GPIO_PULL_NONE);
    x1600_gpio_set_func(X1600_GPIO_PB(1), X1600_GPIO_FUNC_1,
                        X1600_GPIO_PULL_NONE);

    uart_base = x1600_reg32(base);

    div = (apb + (UART_CONSOLE_BAUD >> 1u)) / (16u * UART_CONSOLE_BAUD);
    if (div == 0u)
        div = 1u;

    uart_wr(X1600_UART_IER, 0u); /* polling only */
    uart_wr(X1600_UART_LCR, X1600_LCR_DLAB);
    uart_wr(X1600_UART_RX, div & 0xFFu);         /* DLL */
    uart_wr(X1600_UART_IER, (div >> 8u) & 0xFFu); /* DLM */
    uart_wr(X1600_UART_LCR, X1600_LCR_8N1);
    uart_wr(X1600_UART_UMR, 16u); /* UME: 16 samples/bit */
    uart_wr(X1600_UART_UACR, 0u);
    uart_wr(X1600_UART_FCR, X1600_FCR_FIFO | X1600_FCR_CLR_RCVR |
                            X1600_FCR_CLR_XMIT | X1600_FCR_UME);
    uart_wr(X1600_UART_SCR, X1600_UBOOT_SCR); /* mark configured */
}

void x1600_uart_early_init(void)
{
    const uint32_t phys[X1600_NR_UART] = {
        X1600_UART0_BASE, X1600_UART1_BASE,
        X1600_UART2_BASE, X1600_UART3_BASE,
    };
    uint32_t i;

    if (uart_ready)
        return;

    /* Ungate all UARTs so the scratch probe can read safely. */
    x1600_cpm_enable_gate(X1600_GATE_UART0);
    x1600_cpm_enable_gate(X1600_GATE_UART1);
    x1600_cpm_enable_gate(X1600_GATE_UART2);
    x1600_cpm_enable_gate(X1600_GATE_UART3);

    /* The V1 console is UART2; prefer its U-Boot scratch marker first so
     * a stale marker on another UART cannot steal the console. */
    if (x1600_rd32(X1600_UART2_BASE + X1600_UART_SCR) == X1600_UBOOT_SCR) {
        uart_base = x1600_reg32(X1600_UART2_BASE);
        uart_ready = 1u;
        return;
    }
    for (i = 0u; i < X1600_NR_UART; i++) {
        if (i == 2u)
            continue;
        if (x1600_rd32(phys[i] + X1600_UART_SCR) == X1600_UBOOT_SCR) {
            uart_base = x1600_reg32(phys[i]);
            uart_ready = 1u;
            return;
        }
    }

    uart2_fallback_init();
    uart_ready = 1u;
}

void x1600_uart_putc(char c)
{
    uint32_t spin = 200000u;

    if (!uart_ready)
        x1600_uart_early_init();

    /* Wait for transmitter (shift reg + holding) empty, but never hang
     * here: console output is diagnostic only and must not stop the boot
     * (stage-1's LED/panel splash) if the UART clock is missing or wrong. */
    while ((uart_rd(X1600_UART_LSR) & (X1600_LSR_THRE | X1600_LSR_TEMT)) !=
           (X1600_LSR_THRE | X1600_LSR_TEMT)) {
        if (--spin == 0u)
            break;
    }
    uart_wr(X1600_UART_RX, (uint8_t)c);
}

void x1600_uart_puts(const char *s)
{
    while (*s != '\0') {
        if (*s == '\n')
            x1600_uart_putc('\r');
        x1600_uart_putc(*s);
        s++;
    }
}

int x1600_uart_getc(void)
{
    if (!uart_ready)
        x1600_uart_early_init();

    if ((uart_rd(X1600_UART_LSR) & X1600_LSR_DR) == 0u)
        return -1;
    return (int)(uart_rd(X1600_UART_RX) & 0xFFu);
}
