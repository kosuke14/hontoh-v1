/*
 * X1600E system OST (0x12000000, kseg1 0xB2000000).
 *
 * Programming sequence per SDK clocksource/ingenic_sysost.c:
 *  - timer 2: free-running 64-bit clocksource, ext(24MHz)/16 = 1.5 MHz;
 *    count = T2CNTL low word, reading it latches the high word into
 *    TCNT2HBUF.
 *  - timer 1: periodic clockevent, T1DFR = ticks - 1, match flag in
 *    OST_TFR bit 0 (cleared by writing 0 to the bit, as the SDK writes
 *    ~TFR_OSTM), mask in OST_TMR bit 0.
 */
#include "hontoh/platform.h"
#include "x1600_regs.h"

#define OST_CLK_DIV     16u                     /* TCCR field value 2 */
#define OST_RATE_HZ     (X1600_EXTAL_HZ / OST_CLK_DIV) /* 1.5 MHz */

static uint8_t ost_src_ready;

/* floor(x / 3) via 64x64 multiply-high: no libgcc division call.
 * mulhi(x, 0xAAAAAAAAAAAAAAAB) >> 1 == x / 3 for all 64-bit x. */
static uint64_t ost_div3(uint64_t x)
{
    uint32_t xh = (uint32_t)(x >> 32);
    uint32_t xl = (uint32_t)x;
    uint64_t c1 = (uint64_t)xh * 0xAAAAAAABu;   /* xh * ml */
    uint64_t c2 = (uint64_t)xl * 0xAAAAAAAAu;   /* xl * mh */
    uint64_t lo = (uint64_t)xl * 0xAAAAAAABu;   /* xl * ml */
    uint64_t mid = (c1 & 0xFFFFFFFFu) + (c2 & 0xFFFFFFFFu) + (lo >> 32);
    uint64_t hi = (uint64_t)xh * 0xAAAAAAAAu + (c1 >> 32) + (c2 >> 32) +
                  (mid >> 32);

    return hi >> 1;
}

static void ost_source_init(void)
{
    uint32_t val;

    if (ost_src_ready)
        return;

    /* OST clock gate: parent ext, must be ungated (CLKGR0 bit 20). */
    x1600_cpm_enable_gate(X1600_GATE_OST);

    /* Set timer2 divider (leave timer1 field intact), clear, enable. */
    val = x1600_rd32(X1600_OST_TCCR);
    val &= ~(X1600_TCCR_DIV_MSK << X1600_TCCR_DIV2_SFT);
    val |= X1600_TCCR_DIV16 << X1600_TCCR_DIV2_SFT;
    x1600_wr32(X1600_OST_TCCR, val);
    x1600_wr32(X1600_OST_TCR, X1600_TCR_OSTCLR2);
    x1600_wr32(X1600_OST_TESR, X1600_TESR_OSTEN2);

    ost_src_ready = 1u;
}

uint64_t x1600_ost_now_us(void)
{
    uint64_t cnt;
    uint64_t q;
    uint32_t rem;

    ost_source_init();

    /* Low word read latches the high word into the buffer (SDK). */
    cnt = x1600_rd32(X1600_OST_T2CNTL);
    cnt |= (uint64_t)x1600_rd32(X1600_OST_TCNT2HBUF) << 32;

    /* 1.5 MHz: us = cnt * 2 / 3 (exact, overflow-free). */
    q = ost_div3(cnt);
    rem = (uint32_t)(cnt - q * 3u);
    return (q << 1) + (rem >> 1);
}

void x1600_ost_tick_init(uint32_t tick_hz)
{
    uint32_t val, ticks;

    if (tick_hz == 0u)
        tick_hz = 1u;

    x1600_cpm_enable_gate(X1600_GATE_OST);

    /* Mask match irq, stop counter 1, clear stale flag. */
    x1600_wr32(X1600_OST_TMR, X1600_TMR_OSTM);
    x1600_wr32(X1600_OST_TECR, X1600_TESR_OSTEN1);
    x1600_wr32(X1600_OST_TFR, ~X1600_TFR_OSTM);

    /* Timer1 divider = /16 (timer2 field preserved). */
    val = x1600_rd32(X1600_OST_TCCR);
    val &= ~(X1600_TCCR_DIV_MSK << X1600_TCCR_DIV1_SFT);
    val |= X1600_TCCR_DIV16 << X1600_TCCR_DIV1_SFT;
    x1600_wr32(X1600_OST_TCCR, val);

    ticks = (OST_RATE_HZ + (tick_hz >> 1u)) / tick_hz; /* rounded */
    if (ticks < 2u)
        ticks = 2u;
    x1600_wr32(X1600_OST_T1DFR, ticks - 1u);

    x1600_wr32(X1600_OST_TCR, X1600_TCR_OSTCLR1);
    x1600_wr32(X1600_OST_TESR, X1600_TESR_OSTEN1);
    x1600_wr32(X1600_OST_TMR, ~X1600_TMR_OSTM); /* unmask */
}

int x1600_ost_tick_pending(void)
{
    return (x1600_rd32(X1600_OST_TFR) & X1600_TFR_OSTM) != 0u;
}

void x1600_ost_ack(void)
{
    /* SDK writes ~TFR_OSTM: W0C flag, 0 on bit 0 clears it. */
    x1600_wr32(X1600_OST_TFR, ~X1600_TFR_OSTM);
}
