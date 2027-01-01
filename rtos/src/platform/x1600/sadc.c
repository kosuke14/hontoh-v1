/*
 * X1600E SAR ADC (SADC @ 0x10070000): four auxiliary channels, polled.
 *
 * Register model per compas kit/modules/soc_adc/soc_adc.c (replacement
 * of the stock HiBy soc_adc module; the stock dts node is
 * sadc@10070000, compatible "ingenic,x1600-sadc"):
 *
 *   ENA    0x00  bits 3..0 start a channel, bit 15 powers the block off
 *   CTRL   0x08  bits 3..0 mask the channel interrupts (1 = masked)
 *   STATUS 0x0c  bits 3..0 channel done, write 1 to clear
 *   DATA01 0x10  ch0 bits 11..0, ch1 bits 27..16 (12-bit results)
 *   DATA23 0x14  ch2 / ch3, same layout
 *   CLKDIV 0x20  div0 bits 7..0, div1 15..8, div2 31..16 (stock: 119/1/99)
 *   STABLE 0x24  sampling settle time bits 15..0 (stock: 1)
 *
 * The stock module converts under an interrupt; this port polls the
 * STATUS done flag with the OST clock (a conversion is ~sub-ms at the
 * stock divider).  The block is powered on at init and left on; one
 * conversion at a time (a second caller gets a busy error).
 */
#include "hontoh/platform.h"
#include "x1600_regs.h"

#define X1600_SADC_PHYS		0x10070000u

#define SADC_ENA		0x00u
#define SADC_CTRL		0x08u
#define SADC_STATUS		0x0cu
#define SADC_DATA01		0x10u
#define SADC_DATA23		0x14u
#define SADC_CLKDIV		0x20u
#define SADC_STABLE		0x24u

#define SADC_ENA_POWER_OFF	(1u << 15)
#define SADC_CH_MSK		0xfu
#define SADC_CHANNELS		4u

/* gate_sadc: CLKGR0 bit 13 (clk-x1600.c GATE table, parent div_apb). */
#define X1600_GATE_SADC		13u

/* Conversion deadline: the stock module allows 2 jiffies (20 ms). */
#define SADC_CONV_TIMEOUT_US	20000u
/* Power-on settle: soc_adc waits 2 ms inside the enable loop. */
#define SADC_POWER_SETTLE_US	2000u

static uint8_t g_sadc_ready;
static uint8_t g_sadc_busy;
static uint32_t g_sadc_vref_mv = 3300u;	/* stock adc_init_value */

static uint32_t sadc_rd(uint32_t off)
{
	return x1600_rd32(X1600_SADC_PHYS + off);
}

static void sadc_wr(uint32_t off, uint32_t v)
{
	x1600_wr32(X1600_SADC_PHYS + off, v);
}

static void sadc_set_bits(uint32_t off, uint32_t msk, int on)
{
	uint32_t v = sadc_rd(off);

	if (on)
		v |= msk;
	else
		v &= ~msk;
	sadc_wr(off, v);
}

/* Wait for ENA bit 15 to read `state`; the stock module retries because
 * the bit is not always accepted on the first write. */
static int sadc_power(int on)
{
	uint32_t tries = 100u;

	while (tries--) {
		if (on)
			sadc_set_bits(SADC_ENA, SADC_ENA_POWER_OFF, 0);
		else
			sadc_set_bits(SADC_ENA, SADC_ENA_POWER_OFF, 1);
		if (on ^ ((sadc_rd(SADC_ENA) & SADC_ENA_POWER_OFF) != 0u))
			return 0;
	}
	return -1;
}

int x1600_sadc_init(uint32_t vref_mv)
{
	if (g_sadc_ready)
		return 0;

	x1600_cpm_enable_gate(X1600_GATE_SADC);

	if (sadc_power(0) != 0)
		return -1;
	sadc_set_bits(SADC_CTRL, SADC_CH_MSK, 1);	/* mask interrupts */
	sadc_wr(SADC_STATUS, SADC_CH_MSK);		/* clear flags */

	/* Stock clock dividers (soc_adc jz_adc_init) and settle time. */
	sadc_wr(SADC_CLKDIV, 119u | (1u << 8) | (99u << 16));
	sadc_wr(SADC_STABLE, 1u);

	if (sadc_power(1) != 0)
		return -1;

	g_sadc_vref_mv = vref_mv ? vref_mv : 3300u;
	g_sadc_ready = 1u;
	return 0;
}

/* Raw 12-bit sample of `channel`, or a negative error. */
int x1600_sadc_read_raw(int channel)
{
	uint64_t start;
	uint32_t bit;
	int raw;

	if ((uint32_t)channel >= SADC_CHANNELS)
		return -1;
	if (!g_sadc_ready && x1600_sadc_init(g_sadc_vref_mv) != 0)
		return -1;
	if (g_sadc_busy)
		return -1;		/* one conversion at a time */
	g_sadc_busy = 1u;
	bit = 1u << (uint32_t)channel;

	sadc_wr(SADC_STATUS, SADC_CH_MSK);	/* clear stale done flags */

	/* Start the channel (stock adc_hal_enable_channel retries). */
	{
		uint32_t tries = 100u;

		do {
			sadc_set_bits(SADC_ENA, bit, 1);
			if (sadc_rd(SADC_ENA) & bit)
				break;
		} while (--tries);
	}

	start = x1600_ost_now_us();
	while ((sadc_rd(SADC_STATUS) & bit) == 0u) {
		if (x1600_ost_now_us() - start >= SADC_CONV_TIMEOUT_US) {
			sadc_set_bits(SADC_ENA, bit, 0);
			g_sadc_busy = 0u;
			return -1;
		}
	}

	switch (channel) {
	case 0:
		raw = (int)(sadc_rd(SADC_DATA01) & 0xfffu);
		break;
	case 1:
		raw = (int)((sadc_rd(SADC_DATA01) >> 16) & 0xfffu);
		break;
	case 2:
		raw = (int)(sadc_rd(SADC_DATA23) & 0xfffu);
		break;
	default:
		raw = (int)((sadc_rd(SADC_DATA23) >> 16) & 0xfffu);
		break;
	}

	sadc_set_bits(SADC_ENA, bit, 0);	/* stock: channel off again */
	g_sadc_busy = 0u;
	return raw;
}

/* Millivolts on `channel` (12-bit * vref >> 12), or a negative error. */
int x1600_sadc_read_mv(int channel)
{
	int raw = x1600_sadc_read_raw(channel);

	if (raw < 0)
		return raw;
	return (int)(((uint32_t)raw * g_sadc_vref_mv) >> 12);
}
