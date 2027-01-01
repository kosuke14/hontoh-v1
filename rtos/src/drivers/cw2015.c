/*
 * cw2015 -- CellWise CW2015 fuel gauge of the TempoTec V1, I2C bus 0,
 * 7-bit address 0x62.
 *
 * Bare-metal port of the gauge part of the stock cw2015.ko / compas
 * kit/modules/cw2015/cw2015.c: wake the gauge, load the battery profile when
 * the gauge does not hold it, then read level (REG04h) and voltage
 * (REG02h).  The stock V1 profile from /root/module_driver/cw2015.sh is
 * embedded below (the compas default profile belongs to other HiBy boards).
 *
 * Simplifications against the kernel module:
 *   - no worker thread: the caller polls (the AXP2101 battery_read does, at
 *     roughly 1 Hz);
 *   - the "charging stopped short of 100 %" bookkeeping of REG4Fh is kept,
 *     the 7-minute charge-level tracking is not (it only refines REG4Fh);
 *   - a stuck 0 % reading at a healthy voltage is quick-started after 10
 *     consecutive reads, rate-limited to one attempt per 10 minutes.
 *
 * No Linux/POSIX dependency: only the freestanding headers, hontoh headers and
 * the OST microsecond clock for the short busy-waits.
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "hontoh/platform.h"
#include "hontoh/i2c.h"

#include "cw2015.h"

#define CW_BUS			X1600_I2C_BUS0
#define CW_BUS_HZ		400000u
#define CW_I2C_ADDR		0x62

#define CW_REG_VCELL		0x02	/* 2 bytes, 312/1024 mV per step */
#define CW_REG_SOC		0x04	/* percent, then 1/256 percent */
#define CW_REG_CONFIG		0x08
#define CW_REG_MODE		0x0a
#define CW_REG_BATINFO		0x10	/* 64 bytes of profile */
#define CW_REG_HIGH_SOC		0x4f	/* last profile byte, reused by the
					 * driver: bit 7 = charge stopped
					 * short of 100 %, bits 6..0 level */

#define CW_CONFIG_UPDATE_FLG	0x02	/* the gauge holds a profile */
#define CW_CONFIG_ATHD_MASK	0xf8	/* alert threshold, cleared */
#define CW_MODE_SLEEP		0xc0
#define CW_MODE_RESTART		0x0f
#define CW_MODE_QUICK_START	0x30

#define CW_SIZE_BATINFO		64
#define CW_HIGH_SOC_SHORT	0x80
#define CW_HIGH_SOC_MASK	0x7f

/* A 0 % reading from a cell that is not empty: quick-start the gauge. */
#define CW_ZERO_SOC_MIN_MV	3700u
#define CW_ZERO_SOC_READS	10
#define CW_ZERO_SOC_RETRY_US	(10u * 60u * 1000000u)

/* Stock V1 battery profile (cw2015.sh fuel_gauge parameter). */
static const uint8_t cw_profile[CW_SIZE_BATINFO] = {
	0x18, 0x0a, 0x65, 0x65, 0x69, 0x6a, 0x6a, 0x68,
	0x66, 0x61, 0x5f, 0x59, 0x53, 0x4f, 0x4a, 0x46,
	0x42, 0x3b, 0x33, 0x29, 0x24, 0x33, 0x45, 0x4b,
	0x27, 0x21, 0x0c, 0xcd, 0x20, 0x40, 0x43, 0x4a,
	0x4f, 0x4d, 0x4e, 0x4e, 0x3c, 0x1a, 0x65, 0x30,
	0x09, 0x43, 0x11, 0x38, 0x70, 0x9a, 0xb5, 0x1e,
	0x44, 0x77, 0x97, 0x9b, 0x80, 0xcd, 0xff, 0xcb,
	0x2f, 0x00, 0x64, 0xa5, 0xb5, 0x08, 0x40, 0x99,
};

static int cw_inited;		/* cw2015_init ran (ok or not) */
static int cw_ok;		/* the gauge answers */
static int cw_pct = -1;		/* last good level, -1 = none yet */
static uint32_t cw_mv;		/* last good voltage */
static uint32_t zero_soc_reads;	/* consecutive 0 % at a healthy voltage */
static uint64_t zero_soc_at_us;	/* OST time of the last quick start */

static void cw_delay_ms(uint32_t ms)
{
	uint64_t end = x1600_ost_now_us() + (uint64_t)ms * 1000u;

	while (x1600_ost_now_us() < end)
		;
}

static int cw_rd(uint8_t reg, uint8_t *val)
{
	return x1600_i2c_read_reg(CW_BUS, CW_I2C_ADDR, reg, val);
}

static int cw_wr(uint8_t reg, uint8_t val)
{
	return x1600_i2c_write_reg(CW_BUS, CW_I2C_ADDR, reg, val);
}

static int cw_rd16(uint8_t reg, uint16_t *val)
{
	uint8_t buf[2];

	if (x1600_i2c_read_regs(CW_BUS, CW_I2C_ADDR, reg, buf, 2) != 0)
		return -1;
	*val = (uint16_t)(((uint16_t)buf[0] << 8) | buf[1]);
	return 0;
}

/* Writes the profile, then restarts the gauge on it. */
static int cw_load_profile(void)
{
	uint8_t mode, cfg;
	int i;

	if (cw_rd(CW_REG_MODE, &mode) != 0)
		return -1;
	if ((mode & CW_MODE_SLEEP) == CW_MODE_SLEEP)
		return -1;

	for (i = 0; i < CW_SIZE_BATINFO; i++)
		if (cw_wr((uint8_t)(CW_REG_BATINFO + i), cw_profile[i]) != 0)
			return -1;

	/* Flag that the gauge holds a profile, alert threshold 0. */
	cfg = (uint8_t)((mode & 0x07) | CW_CONFIG_UPDATE_FLG);
	if (cw_wr(CW_REG_CONFIG, cfg) != 0)
		return -1;
	if (cw_rd(CW_REG_CONFIG, &cfg) != 0)
		return -1;
	if (!(cfg & CW_CONFIG_UPDATE_FLG) || (cfg & CW_CONFIG_ATHD_MASK))
		return -1;

	/* Pulse the restart bit and give the gauge a moment. */
	mode &= (uint8_t)~CW_MODE_RESTART;
	if (cw_wr(CW_REG_MODE, (uint8_t)(mode | CW_MODE_RESTART)) != 0)
		return -1;
	cw_delay_ms(10);
	if (cw_wr(CW_REG_MODE, mode) != 0)
		return -1;
	cw_delay_ms(100);
	return 0;
}

static int cw_profile_matches(void)
{
	uint8_t val;
	int i;

	for (i = 0; i < CW_SIZE_BATINFO - 1; i++) {
		if (cw_rd((uint8_t)(CW_REG_BATINFO + i), &val) != 0)
			return 0;
		if (val != cw_profile[i])
			return 0;
	}
	return 1;
}

/* Wake the gauge, load the profile if it differs, wait for a first level. */
static int cw_init(void)
{
	uint8_t cfg, val;
	int i;

	if (cw_wr(CW_REG_MODE, 0x00) != 0)
		return -1;

	if (cw_rd(CW_REG_CONFIG, &cfg) != 0)
		return -1;
	if (cfg & CW_CONFIG_ATHD_MASK) {
		if (cw_wr(CW_REG_CONFIG, (uint8_t)(cfg & 0x07)) != 0)
			return -1;
		if (cw_rd(CW_REG_CONFIG, &cfg) != 0)
			return -1;
	}

	if (!(cfg & CW_CONFIG_UPDATE_FLG)) {
		if (cw_load_profile() != 0)
			return -1;
	} else if (!cw_profile_matches()) {
		if (cw_load_profile() != 0)
			return -1;
	}

	/* A fresh profile needs a moment before the level is valid. */
	cw_delay_ms(10);
	for (i = 0; i < 8; i++) {
		if (cw_rd(CW_REG_SOC, &val) != 0)
			return -1;
		if (val <= 100)
			break;
		cw_delay_ms(120);
	}
	if (i == 8)
		return -1;

	/* A fresh profile leaves its own last byte in REG4Fh: start from
	 * 96 % and no "stopped short" flag (compas cw2015.c). */
	if (cw_rd(CW_REG_HIGH_SOC, &val) != 0)
		return -1;
	if (val == cw_profile[CW_SIZE_BATINFO - 1])
		cw_wr(CW_REG_HIGH_SOC, 96);

	cw_pct = -1;
	cw_mv = 0;
	return 0;
}

/* Power-on reset: sleep, wake, set up again. */
static int cw_por(void)
{
	if (cw_wr(CW_REG_MODE, CW_MODE_SLEEP) != 0)
		return -1;
	cw_delay_ms(10);
	if (cw_wr(CW_REG_MODE, 0x00) != 0)
		return -1;
	return cw_init();
}

/* The level estimated again from the voltage now; the profile stays. */
static void cw_quick_start(void)
{
	if (cw_wr(CW_REG_MODE, CW_MODE_QUICK_START) != 0)
		return;
	cw_delay_ms(100);
	cw_wr(CW_REG_MODE, 0x00);
	cw_delay_ms(100);
}

int cw2015_init(void)
{
	int try_;

	if (cw_inited)
		return cw_ok ? 0 : -1;
	cw_inited = 1;

	if (x1600_i2c_init(CW_BUS, CW_BUS_HZ) != 0)
		return -1;

	for (try_ = 0; try_ < 3; try_++) {
		if (cw_init() == 0) {
			cw_ok = 1;
			return 0;
		}
		cw_delay_ms(200);
	}

	x1600_uart_puts("cw2015: fuel gauge not responding\n");
	return -1;
}

int cw2015_present(void)
{
	if (!cw_inited)
		cw2015_init();
	return cw_ok;
}

int cw2015_read_percent(int *pct, uint32_t *mv)
{
	uint16_t raw;
	uint8_t mode, hs;
	uint32_t full, ui;
	int soc;

	if (pct == NULL || mv == NULL)
		return -1;

	if (!cw_inited && cw2015_init() != 0)
		return -1;
	if (!cw_ok)
		return -1;

	/* Asleep after a brown-out: power-on reset. */
	if (cw_rd(CW_REG_MODE, &mode) != 0) {
		cw_ok = 0;
		return -1;
	}
	if ((mode & CW_MODE_SLEEP) == CW_MODE_SLEEP && cw_por() != 0)
		return -1;

	if (cw_rd16(CW_REG_SOC, &raw) != 0)
		return -1;
	soc = raw >> 8;

	/* A level over 100 %: the gauge is confused; report the last good
	 * reading until it recovers. */
	if (soc > 100) {
		if (cw_pct < 0)
			return -1;
		*pct = cw_pct;
		*mv = cw_mv;
		return 0;
	}

	if (cw_rd16(CW_REG_VCELL, &raw) != 0)
		return -1;
	cw_mv = (uint32_t)raw * 312u / 1024u;

	/* 0 % from a cell that is plainly not empty: quick-start so the
	 * gauge estimates the level from the voltage again. */
	if (soc == 0 && cw_mv >= CW_ZERO_SOC_MIN_MV) {
		if (++zero_soc_reads >= CW_ZERO_SOC_READS &&
		    x1600_ost_now_us() - zero_soc_at_us >= CW_ZERO_SOC_RETRY_US) {
			zero_soc_reads = 0;
			zero_soc_at_us = x1600_ost_now_us();
			cw_quick_start();
			return -1;	/* next read has the new estimate */
		}
	} else {
		zero_soc_reads = 0;
	}

	/* While a charge that stopped short of 100 % is flagged in REG4Fh,
	 * that level reads as 100 % (compas cw2015.c). */
	if (cw_rd(CW_REG_HIGH_SOC, &hs) != 0)
		return -1;
	full = (hs & CW_HIGH_SOC_SHORT) ? (hs & CW_HIGH_SOC_MASK) : 100u;
	if (full == 0)
		full = 100u;

	ui = ((uint32_t)soc * 256u + (uint32_t)(raw & 0xff)) * 100u /
	     (full * 256u);
	if (ui > 100u)
		ui = 100u;

	cw_pct = (int)ui;
	*pct = cw_pct;
	*mv = cw_mv;
	return 0;
}
