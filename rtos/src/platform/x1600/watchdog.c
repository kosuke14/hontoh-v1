/*
 * X1600E TCU hardware watchdog / system reset.
 *
 * Driver model from SDK module_drivers/drivers/watchdog/ingenic_wdt_v1.c and
 * mfd/ingenic-tcu_v1.c: the watchdog is TCU channel 16, registers at
 * 0x10002000 + 0x00 (WDT_TDR/TCER/TCNT/TCSR), clocked from the RTC domain
 * (24 MHz / 512 = 46875 Hz) with prescaler /1,/4,... and enabled via TCU_TSCR
 * bit 16.  A short expiry forces a hardware SoC reset; no interrupt is used.
 */
#include "hontoh/watchdog.h"
#include "hontoh/platform.h"
#include "x1600_regs.h"

#define TCU_BASE        0x10002000u
#define WDT_TDR         (TCU_BASE + 0x00u)
#define WDT_TCER        (TCU_BASE + 0x04u)
#define WDT_TCNT        (TCU_BASE + 0x08u)
#define WDT_TCSR        (TCU_BASE + 0x0Cu)
#define TCU_TSSR        (TCU_BASE + 0x2Cu)
#define TCU_TSCR        (TCU_BASE + 0x3Cu)

#define WDT_SRC_RTC     2u      /* CSR_RTC_EN */
#define WDT_DIV_SHIFT   3u
#define WDT_CLK_HZ      46875u  /* 24 MHz / 512 */

static void wdt_hw_config(uint32_t tcsr, uint32_t count)
{
    x1600_wr32(WDT_TCER, 0u);
    x1600_wr32(WDT_TCSR, tcsr);
    x1600_wr32(WDT_TDR, count);
    x1600_wr32(WDT_TCNT, 0u);
    x1600_wr32(WDT_TCER, 1u);
}

void x1600_watchdog_start(uint32_t seconds)
{
    uint32_t ticks, div = 0u, tcsr;

    if (seconds == 0u)
        seconds = 1u;
    ticks = (uint32_t)(((uint64_t)WDT_CLK_HZ * seconds) > 0xFFFFFFFFu
                       ? 0xFFFFFFFFu : (uint64_t)WDT_CLK_HZ * seconds);
    while (ticks > 0xFFFFu && div < 5u) {
        ticks >>= 2;
        div++;
    }
    if (ticks > 0xFFFFu)
        ticks = 0xFFFFu;

    x1600_cpm_enable_gate(X1600_GATE_TCU);
    x1600_wr32(TCU_TSCR, 1u << 16);         /* start channel 16 clock */
    tcsr = (div << WDT_DIV_SHIFT) | WDT_SRC_RTC;
    wdt_hw_config(tcsr, ticks);
}

void x1600_watchdog_ping(void)
{
    x1600_wr32(WDT_TCNT, 0u);
}

void x1600_watchdog_stop(void)
{
    x1600_wr32(WDT_TCER, 0u);
}

void x1600_system_reset(void)
{
    /* Ensure the watchdog clock is running, then arm the shortest expiry
     * (the SDK's reset handler uses prescaler /64 and count 4). */
    x1600_cpm_enable_gate(X1600_GATE_TCU);
    x1600_wr32(TCU_TSSR, 0u);
    x1600_wr32(TCU_TSCR, 1u << 16);
    wdt_hw_config(((3u << WDT_DIV_SHIFT) | WDT_SRC_RTC), 4u);
    for (;;)
        __asm__ volatile ("wait");
}
