/*
 * X1600E minimal early platform setup.
 *
 * Bare-metal boot leaves kseg1 usable and CPM readable; only peripheral
 * clock gates need attention before UART/OST use. Idempotent by design
 * so multiple callers (port entry, drivers) can invoke it freely.
 */
#include "hontoh/platform.h"
#include "x1600_regs.h"

static uint8_t early_done;

void x1600_platform_early_init(void)
{
    if (early_done)
        return;

    /* Ungate OST (src ext) and all UARTs; CLKGRn bits are active-low. */
    x1600_cpm_enable_gate(X1600_GATE_OST);
    x1600_cpm_enable_gate(X1600_GATE_UART0);
    x1600_cpm_enable_gate(X1600_GATE_UART1);
    x1600_cpm_enable_gate(X1600_GATE_UART2);
    x1600_cpm_enable_gate(X1600_GATE_UART3);

    early_done = 1u;
}
