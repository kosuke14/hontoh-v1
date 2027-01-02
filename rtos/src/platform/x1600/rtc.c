/*
 * X1600E RTC (0x10003000) - seconds counter with write-enable pattern.
 *
 * Port of SDK module_drivers/drivers/rtc/rtc-ingenic.c (x1600 variant):
 *   RTCCR 0x00 (WRDY bit 7, RTCE bit 0), RTCSR 0x04 (seconds),
 *   RTCSAR 0x08, RTCGR 0x0c, HSPR 0x34, WENR 0x3c (pattern 0xa55a).
 * A write needs RTCCR.WRDY, then WENR = 0xa55a and WENR.WEN == 1.
 */
#include "hontoh/rtc.h"
#include "hontoh/platform.h"
#include "x1600_regs.h"

#define RTC_BASE        0x10003000u
#define RTC_RTCCR       (RTC_BASE + 0x00u)
#define RTC_RTCSR       (RTC_BASE + 0x04u)
#define RTC_RTCSAR      (RTC_BASE + 0x08u)
#define RTC_HSPR        (RTC_BASE + 0x34u)
#define RTC_WENR        (RTC_BASE + 0x3Cu)
#define RTC_HWRSR       (RTC_BASE + 0x30u)
#define RTC_WKUPPINCR   (RTC_BASE + 0x48u)

#define RTCCR_WRDY      (1u << 7)
#define RTCCR_RTCE      (1u << 0)
#define WENR_WEN        (1u << 31)
#define WENR_WENPAT     0xa55au
#define HSPR_RTCV       0x52544356u
#define WKUPPINCR_V1    0x00a30064u
#define RTC_GATE_BIT    27u         /* CPM CLKGR0 bit 27 */
#define PLAUSIBLE_EPOCH 1577836800u /* 2020-01-01 */

static int rtc_ready;

static void rtc_us(uint32_t us)
{
    uint64_t t0 = x1600_ost_now_us();
    while (x1600_ost_now_us() - t0 < us)
        ;
}

static int rtc_wait_ready(uint32_t limit)
{
    while (limit--) {
        if (x1600_rd32(RTC_RTCCR) & RTCCR_WRDY)
            return 0;
        rtc_us(1);
    }
    return -1;
}

static void rtc_writel(uint32_t off, uint32_t val)
{
    uint32_t limit = 100000u;

    if (rtc_wait_ready(1000u) != 0)
        return;
    x1600_wr32(RTC_WENR, WENR_WENPAT);
    if (rtc_wait_ready(1000u) != 0)
        return;
    while (!(x1600_rd32(RTC_WENR) & WENR_WEN) && --limit)
        ;
    if (!limit)
        return;
    x1600_wr32(off, val);
    (void)rtc_wait_ready(1000u);
}

static uint32_t rtc_read_stable(void)
{
    uint32_t a = x1600_rd32(RTC_RTCSR);
    uint32_t b;

    for (int i = 0; i < 16; i++) {
        b = x1600_rd32(RTC_RTCSR);
        if (a == b)
            return a;
        a = b;
    }
    return a;
}

int hontoh_rtc_init(void)
{
    if (rtc_ready)
        return 0;
    x1600_cpm_enable_gate(RTC_GATE_BIT);
    rtc_us(50);

    if (x1600_rd32(RTC_HSPR) != HSPR_RTCV ||
        rtc_read_stable() < PLAUSIBLE_EPOCH) {
        /* First boot / dead battery: seed the RTC with the fixed build
         * epoch used by FatFs (2027-01-01 UTC) so dates stay monotonic; the
         * user/NTP can set the real time later. */
        rtc_writel(RTC_RTCSAR, 0u);
        rtc_writel(RTC_RTCSR, 1798761600u);
        rtc_writel(RTC_RTCCR, RTCCR_RTCE);
        rtc_writel(RTC_HSPR, HSPR_RTCV);
        rtc_writel(RTC_HWRSR, 0u);
        rtc_writel(RTC_WKUPPINCR, WKUPPINCR_V1);
    }
    rtc_ready = 1;
    return 0;
}

int hontoh_rtc_read(uint32_t *epoch)
{
    uint32_t v;

    if (!epoch)
        return -1;
    if (hontoh_rtc_init() != 0)
        return -1;
    v = rtc_read_stable();
    if (v < PLAUSIBLE_EPOCH)
        return -1;
    *epoch = v;
    return 0;
}

int hontoh_rtc_write(uint32_t epoch)
{
    if (epoch < PLAUSIBLE_EPOCH)
        return -1;
    if (hontoh_rtc_init() != 0)
        return -1;
    rtc_writel(RTC_RTCSR, epoch);
    return 0;
}
