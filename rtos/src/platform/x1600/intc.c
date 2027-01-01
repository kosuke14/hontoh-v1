/*
 * X1600E interrupt controller (INTC @ 0x10001000, two 32-irq banks).
 *
 * Per SDK irqchip/irq-ingenic.c (PART_OFF 0x20; ISR 0x00, IMR 0x04,
 * IMSR 0x08, IMCR 0x0c, IPR 0x10):
 *   - "IMR" reads 1 for *masked* sources: unmask = write bit to IMCR
 *     (regs.enable), mask = write bit to IMSR (regs.disable).
 *   - Bank 0 irqs are the flat SoC numbers 0..31, bank 1 is 32..63.
 *   - The controller cascades onto CPU interrupt IP2 (stock dts
 *     core-intc: interrupts = <2> on the mti cpu intc).  IPR is level
 *     sensitive (handle_level_irq): there is nothing to ack here, the
 *     device handler must clear its own source.
 *
 * Trap safety: x1600_irq_dispatch() runs from the port trap handler with
 * Status.EXL = 1, so interrupts are masked for the whole dispatch.  It
 * services the pending set highest-flat-irq first (like the SDK's __fls
 * cascade loop) within a small per-pass budget, re-reads IPR once to
 * catch late arrivals, and masks sources without a handler so a
 * screaming device cannot livelock the CPU.
 */
#include "hontoh/irq.h"
#include "hontoh/platform.h"
#include "x1600_regs.h"

/* CP0 Status.IP2 (Cause.IP2): the INTC cascade line. */
#define SR_IM2			0x00000400u

#define INTC_NR_BANKS		2u
#define INTC_NR_IRQ		(INTC_NR_BANKS * 32u)

/* Max handler invocations per pass; anything longer is misbehaving and
 * is left to the next CPU interrupt (IP2 is level: it re-traps). */
#define INTC_PASS_BUDGET	16

#define INTC_BANK_PHYS(bank)	(X1600_INTC_BASE + (bank) * X1600_INTC_BANK_OFF)

struct intc_slot {
	hontoh_irq_fn fn;
	void *arg;
};

static struct intc_slot g_intc_slots[INTC_NR_IRQ];
static int g_intc_ready;

/* Unmask the cascade at the CPU: Status.IM2 = bit 10 = 0x400 (Linux does
 * set_c0_status(IE_IRQ0) for the same line). */
static void intc_cpu_ip2_unmask(void)
{
	uint32_t sr;

	__asm__ volatile ("mfc0 %0, $12" : "=r"(sr));
	sr |= SR_IM2;
	__asm__ volatile ("mtc0 %0, $12" :: "r"(sr));
	__asm__ volatile ("ehb");
}

void x1600_intc_init(void)
{
	uint32_t bank;

	if (g_intc_ready)
		return;

	/* INTC clock gate (CLKGR1 bit 26), then mask every source. */
	x1600_cpm_enable_gate(X1600_GATE_INTC);
	for (bank = 0; bank < INTC_NR_BANKS; bank++)
		x1600_wr32(INTC_BANK_PHYS(bank) + X1600_INTC_IMSR, 0xffffffffu);

	g_intc_ready = 1;
	intc_cpu_ip2_unmask();
}

int x1600_irq_register(uint32_t irq, hontoh_irq_fn fn, void *arg)
{
	struct intc_slot *slot;

	if (irq >= INTC_NR_IRQ || !fn)
		return -1;

	if (!g_intc_ready)
		x1600_intc_init();

	slot = &g_intc_slots[irq];
	slot->fn = fn;
	slot->arg = arg;
	/* Registered sources stay masked until x1600_irq_enable(). */
	x1600_wr32(INTC_BANK_PHYS(irq >> 5u) + X1600_INTC_IMSR, 1u << (irq & 31u));
	return 0;
}

int x1600_irq_unregister(uint32_t irq)
{
	struct intc_slot *slot;

	if (irq >= INTC_NR_IRQ)
		return -1;

	/* Mask first so a pending source cannot call a dead handler. */
	x1600_wr32(INTC_BANK_PHYS(irq >> 5u) + X1600_INTC_IMSR, 1u << (irq & 31u));
	slot = &g_intc_slots[irq];
	slot->fn = 0;
	slot->arg = 0;
	return 0;
}

void x1600_irq_enable(uint32_t irq)
{
	if (irq >= INTC_NR_IRQ || !g_intc_slots[irq].fn)
		return;
	x1600_wr32(INTC_BANK_PHYS(irq >> 5u) + X1600_INTC_IMCR, 1u << (irq & 31u));
}

void x1600_irq_disable(uint32_t irq)
{
	if (irq >= INTC_NR_IRQ)
		return;
	x1600_wr32(INTC_BANK_PHYS(irq >> 5u) + X1600_INTC_IMSR, 1u << (irq & 31u));
}

void x1600_irq_dispatch(void)
{
	uint32_t pass;

	if (!g_intc_ready)
		return;

	/* Pass 0 services the snapshot that raised the trap; pass 1 picks
	 * up sources that arrived (or are still asserted) while those
	 * handlers ran.  Anything left after that is left to the next CPU
	 * interrupt: the line is level and will re-trap immediately. */
	for (pass = 0; pass < 2u; pass++) {
		int32_t budget = INTC_PASS_BUDGET;
		int bank;

		for (bank = (int)INTC_NR_BANKS - 1; bank >= 0; bank--) {
			uint32_t m = x1600_rd32(INTC_BANK_PHYS((uint32_t)bank) +
						X1600_INTC_IPR);

			while (m && budget-- > 0) {
				struct intc_slot *slot;
				uint32_t bit = 31u - (uint32_t)__builtin_clz(m);
				uint32_t irq = (uint32_t)bank * 32u + bit;

				m &= ~(1u << bit);

				slot = &g_intc_slots[irq];
				if (slot->fn) {
					/* Level irq: the handler clears its
					 * own device source.  Keep it short
					 * (EXL=1 while we are here). */
					slot->fn(slot->arg);
				} else {
					/* Nobody home: mask it so the line
					 * stops interrupting the CPU. */
					x1600_wr32(INTC_BANK_PHYS((uint32_t)bank) +
						   X1600_INTC_IMSR, 1u << bit);
				}
			}
		}
	}
}
