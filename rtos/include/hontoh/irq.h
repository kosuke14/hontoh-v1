#ifndef HONTOH_IRQ_H
#define HONTOH_IRQ_H

#include <stdint.h>

/*
 * X1600E SoC interrupt controller (INTC @ 0x10001000, 2 banks of 32).
 * IRQ numbers are the flat SoC numbers 0..63 used by the stock device tree.
 * The INTC cascades onto CPU interrupt IP2; the OST tick stays on IP4.
 */
typedef void (*hontoh_irq_fn)(void *arg);

void x1600_intc_init(void);
int x1600_irq_register(uint32_t irq, hontoh_irq_fn fn, void *arg);
int x1600_irq_unregister(uint32_t irq);
void x1600_irq_enable(uint32_t irq);
void x1600_irq_disable(uint32_t irq);
void x1600_irq_dispatch(void);

#endif /* HONTOH_IRQ_H */
