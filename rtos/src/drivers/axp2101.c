/*
 * axp2101 -- X-Powers AXP2101 PMIC of the TempoTec V1, I2C bus 0,
 * 7-bit address 0x34, interrupt pin PB23 (held as input; this driver is
 * poll-based and does not use the PMIC interrupt).
 *
 * Bare-metal port of the stock axp2101.ko / compas kit/modules/axp2101 with
 * the settings the stock /root/module_driver/axp2101.sh passes:
 *
 *   charge_voltage_limit=4400  REG64h selector 5 (4.40 V; table 1=4.00,
 *                              2=4.10, 3=4.20, 4=4.35, 5=4.40 V)
 *   charge_term_current=100    REG63h 100 mA, termination enabled
 *   constant charge current    480 mA (stock dt) -> REG62h selector 10
 *   input current limit        500 mA (compas default) -> REG16h selector 1
 *   dcdc1 3300 mV on   (system IO)
 *   dcdc2 1100 mV on   (SoC logic)
 *   dcdc3 1800 mV on
 *   dcdc4 1200 mV on   (dcdc4_auto_x1600e_en_hn=1: on the X1600E/EN/HN
 *                       variants DCDC4 gets the EN/HN voltage, 1.2 V on the
 *                       X1600E this firmware targets)
 *   rtcldo 1800 mV (fixed, always on)
 *   aldo3 3300 mV on
 *   aldo2 3300 mV, voltage set here, enabled by the touch driver
 *   aldo1/aldo4/bldo1/bldo2/dldo1 3300 mV, dldo2 1250 mV (voltages only;
 *   bldo1/bldo2 feed the LCD and are enabled by the display driver)
 *
 * Register map and the charger/gauge sequences follow compas
 * kit/modules/axp2101/axp2101.c (a working replacement for the vendor
 * module); the AXP2101 datasheet is
 * hiby_os_crack/docs/third_party/components/X-power-AXP2101_SWcharge_V1.0.pdf.
 *
 * Battery level: CW2015 gauge (cw2015.c) when it answers, otherwise the
 * AXP2101 fuel gauge (the compas battery model is loaded on first use when
 * the gauge is not already running one), otherwise a voltage-proportional
 * estimate.  Battery temperature is not implemented (the TS-pin NTC mapping
 * is not trustworthy without the board's thermistor values).
 *
 * No Linux/POSIX dependency: only the freestanding headers, hontoh headers and
 * the OST microsecond clock for the busy-waits.
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "hontoh/platform.h"
#include "hontoh/i2c.h"
#include "hontoh/power.h"

#include "cw2015.h"

#define AXP_BUS			X1600_I2C_BUS0
#define AXP_BUS_HZ		400000u
#define AXP_I2C_ADDR		0x34

/* ---- registers (compas axp2101.c) ------------------------------------- */

#define AXP_STATUS1		0x00	/* bit 5 VBUS good, bit 3 battery present */
#define AXP_STATUS2		0x01	/* bits 6..5 current direction, 2..0 charge state */
#define AXP_CHIP_ID		0x03
#define AXP_COMM_CFG		0x10	/* bit 3 PWROK low restarts, bit 2 16 s
					 * power key off, bit 0 power off */
#define AXP_BATFET_CTRL		0x12
#define AXP_IIN_LIM		0x16	/* input current limit, bits 2..0 */
#define AXP_GAUGE_RESET		0x17	/* bit 2 resets the fuel gauge */
#define AXP_MODULE_EN		0x18	/* bit 1 charges the battery */
#define AXP_LOW_WARN		0x1a	/* bits 7..4 warning level 1, 3..0 level 2 */
#define AXP_VOFF		0x24	/* power off voltage, 2.6 V + N * 0.1 V */
#define AXP_PWROK_SEQ		0x25	/* bits 1..0 PWROK delay */
#define AXP_ADC_EN		0x30	/* 2 bytes */
#define AXP_VBAT_H		0x34	/* battery voltage, 14 bits, mV */
#define AXP_TS_H		0x36	/* TS pin voltage, 14 bits */
#define AXP_TS_CTRL		0x50
#define AXP_TS_VLTF_CHG		0x54
#define AXP_TS_VHTF_CHG		0x55
#define AXP_IPRECHG		0x61	/* precharge current, 25 mA steps */
#define AXP_ICC			0x62	/* constant charge current, bits 4..0 */
#define AXP_ITERM		0x63	/* bit 4 termination on, bits 3..0 current */
#define AXP_CV			0x64	/* end of charge voltage, bits 2..0 */
#define AXP_BAT_DET		0x68
#define AXP_CHGLED		0x69	/* bit 0 on, bits 2..1 function */
#define AXP_BTN_CHG_CV		0x6a	/* coin cell charge voltage, bits 2..0 */
#define AXP_DCDC_EN		0x80
#define AXP_DCDC1_V		0x82
#define AXP_DCDC2_V		0x83
#define AXP_DCDC3_V		0x84
#define AXP_DCDC4_V		0x85
#define AXP_DCDC5_V		0x86
#define AXP_LDO_EN0		0x90
#define AXP_LDO_EN1		0x91
#define AXP_ALDO1_V		0x92
#define AXP_ALDO2_V		0x93
#define AXP_ALDO3_V		0x94
#define AXP_ALDO4_V		0x95
#define AXP_BLDO1_V		0x96
#define AXP_BLDO2_V		0x97
#define AXP_CPUSLDO_V		0x98
#define AXP_DLDO1_V		0x99
#define AXP_DLDO2_V		0x9a
#define AXP_BROM		0xa1	/* gauge battery model, byte at a time */
#define AXP_GAUGE_CFG		0xa2	/* bit 0 model write open, bit 4 runs from SRAM */
#define AXP_SOC			0xa4	/* battery level, % */

#define STATUS1_VBUS_GOOD	0x20
#define STATUS1_BAT_PRESENT	0x08
#define MODULE_EN_CHARGE	0x02
#define GAUGE_CFG_BROM		0x01
#define GAUGE_CFG_SRAM		0x10

#define AXP2101_CHIP_A		0x47	/* REG03h with bits 5..4 cleared */
#define AXP2101_CHIP_B		0x4a

/* Charge settings (see header comment). */
#define AXP_CHARGE_CURRENT_MA	480	/* stock dt constant charge current */
#define AXP_CHARGE_TERM_MA	100	/* stock charge_term_current */
#define AXP_INPUT_LIMIT_MA	500	/* compas default */
#define AXP_PRECHARGE_MA	100u	/* REG61h selector 4 (stock/compas) */
#define AXP_CV_LIMIT_MV		4400	/* stock charge_voltage_limit */

/* GPIO function codes (5-bit UAE codes of x1600_regs.h, duplicated so this
 * driver only depends on the hontoh headers). */
#define GPIO_FUNC_IN		0x0106u
#define PIN_PMU_INT		(1u * 32u + 23u)	/* PB23 */

static int pw_inited;		/* hontoh_power_init ran (ok or not) */
static int pw_ok;		/* the PMIC answers */
static int chip_b;		/* REG03h 0x4a: battery presence from REG00h */
static int gauge_ok;		/* the AXP gauge runs a battery model */
static int gauge_tried;		/* a model load was attempted once */
static int bat_seen;		/* consecutive healthy VBAT samples */

/* ---- low level --------------------------------------------------------- */

static void axp_delay_ms(uint32_t ms)
{
	uint64_t end = x1600_ost_now_us() + (uint64_t)ms * 1000u;

	while (x1600_ost_now_us() < end)
		;
}

static int axp_rd(uint8_t reg, uint8_t *val)
{
	int ret;
	unsigned int tries;

	for (tries = 0; tries < 3u; tries++) {
		ret = x1600_i2c_read_reg(AXP_BUS, AXP_I2C_ADDR, reg, val);
		if (ret == 0)
			return 0;
	}
	return ret;
}

static int axp_wr(uint8_t reg, uint8_t val)
{
	int ret;
	unsigned int tries;

	for (tries = 0; tries < 3u; tries++) {
		ret = x1600_i2c_write_reg(AXP_BUS, AXP_I2C_ADDR, reg, val);
		if (ret == 0)
			return 0;
	}
	return ret;
}

static int axp_upd(uint8_t reg, uint8_t mask, uint8_t val)
{
	uint8_t v;

	if (axp_rd(reg, &v) != 0)
		return -1;
	v = (uint8_t)((v & (uint8_t)~mask) | (uint8_t)(val & mask));
	return axp_wr(reg, v);
}

/* 2-byte little ADC pair, HI_MASK applied to the first byte, value in mV. */
static int axp_rd_adc(uint8_t reg, uint8_t hi_mask, uint32_t *mv)
{
	uint8_t buf[2];

	if (x1600_i2c_read_regs(AXP_BUS, AXP_I2C_ADDR, reg, buf, 2) != 0)
		return -1;
	*mv = (uint32_t)(((buf[0] & hi_mask) << 8) | buf[1]);
	return 0;
}

/* ---- regulators -------------------------------------------------------- */

struct axp_range {
	uint8_t min_sel, max_sel;
	uint16_t base_mv;
	uint16_t step_mv;	/* 0: single fixed voltage at base_mv */
};

struct axp_rail {
	const char *name;
	uint8_t vsel_reg, vsel_mask;
	uint8_t en_reg, en_mask;
	const struct axp_range *ranges;
	uint8_t nranges;
	uint16_t fixed_mv;	/* 0 = adjustable rail, else fixed voltage */
};

/* Selector tables from the compas regulator description (AXP2101 datasheet
 * REG82h..REG9Ah).  Selectors outside these ranges are reserved. */
static const struct axp_range rng_dcdc1[] = {
	{ 0x00, 0x13, 1500, 100 },
};
static const struct axp_range rng_dcdc2[] = {
	{ 0x00, 0x46, 500, 10 }, { 0x47, 0x57, 1220, 20 },
};
static const struct axp_range rng_dcdc3[] = {
	{ 0x00, 0x46, 500, 10 }, { 0x47, 0x57, 1220, 20 },
	{ 0x58, 0x6a, 1600, 100 },
};
static const struct axp_range rng_dcdc4[] = {
	{ 0x00, 0x46, 500, 10 }, { 0x47, 0x66, 1220, 20 },
};
static const struct axp_range rng_dcdc5[] = {
	{ 0x00, 0x17, 1400, 100 }, { 0x19, 0x19, 1200, 0 },
};
static const struct axp_range rng_ldo100[] = {
	{ 0x00, 0x1e, 500, 100 },	/* aldo1..4, bldo1..2 */
};
static const struct axp_range rng_ldo50[] = {
	{ 0x00, 0x12, 500, 50 },	/* cpusldo, dldo2 */
};
static const struct axp_range rng_dldo1[] = {
	{ 0x00, 0x1c, 500, 100 },
};

static const struct axp_rail axp_rails[] = {
	{ "dcdc1",   AXP_DCDC1_V,   0x1f, AXP_DCDC_EN, 0x01, rng_dcdc1, 1, 0 },
	{ "dcdc2",   AXP_DCDC2_V,   0x7f, AXP_DCDC_EN, 0x02, rng_dcdc2, 2, 0 },
	{ "dcdc3",   AXP_DCDC3_V,   0x7f, AXP_DCDC_EN, 0x04, rng_dcdc3, 3, 0 },
	{ "dcdc4",   AXP_DCDC4_V,   0x7f, AXP_DCDC_EN, 0x08, rng_dcdc4, 2, 0 },
	{ "dcdc5",   AXP_DCDC5_V,   0x1f, AXP_DCDC_EN, 0x10, rng_dcdc5, 2, 0 },
	{ "rtcldo",  0,    0,    0,    0,    NULL, 0, 1800 },
	{ "rtcldo1", 0,    0,    0,    0,    NULL, 0, 1800 },
	{ "aldo1",   AXP_ALDO1_V,   0x1f, AXP_LDO_EN0, 0x01, rng_ldo100, 1, 0 },
	{ "aldo2",   AXP_ALDO2_V,   0x1f, AXP_LDO_EN0, 0x02, rng_ldo100, 1, 0 },
	{ "aldo3",   AXP_ALDO3_V,   0x1f, AXP_LDO_EN0, 0x04, rng_ldo100, 1, 0 },
	{ "aldo4",   AXP_ALDO4_V,   0x1f, AXP_LDO_EN0, 0x08, rng_ldo100, 1, 0 },
	{ "bldo1",   AXP_BLDO1_V,   0x1f, AXP_LDO_EN0, 0x10, rng_ldo100, 1, 0 },
	{ "bldo2",   AXP_BLDO2_V,   0x1f, AXP_LDO_EN0, 0x20, rng_ldo100, 1, 0 },
	{ "cpusldo", AXP_CPUSLDO_V, 0x1f, AXP_LDO_EN0, 0x40, rng_ldo50,  1, 0 },
	{ "dldo1",   AXP_DLDO1_V,   0x1f, AXP_LDO_EN0, 0x80, rng_dldo1,  1, 0 },
	{ "dldo2",   AXP_DLDO2_V,   0x1f, AXP_LDO_EN1, 0x01, rng_ldo50,  1, 0 },
};

static const struct axp_rail *axp_rail_find(const char *name)
{
	unsigned int i;

	if (name == NULL)
		return NULL;
	for (i = 0; i < sizeof(axp_rails) / sizeof(axp_rails[0]); i++)
		if (strcmp(axp_rails[i].name, name) == 0)
			return &axp_rails[i];
	return NULL;
}

/* The selector that gives exactly MV, or -1 (compas: a voltage no selector
 * gives exactly is rejected, never rounded). */
static int axp_rail_sel(const struct axp_rail *r, uint32_t mv, uint8_t *sel)
{
	uint8_t i;

	for (i = 0; i < r->nranges; i++) {
		const struct axp_range *rg = &r->ranges[i];

		if (rg->step_mv == 0) {
			if (mv == rg->base_mv) {
				*sel = rg->min_sel;
				return 0;
			}
			continue;
		}
		if (mv >= rg->base_mv &&
		    (mv - rg->base_mv) % rg->step_mv == 0) {
			uint32_t s = rg->min_sel + (mv - rg->base_mv) / rg->step_mv;

			if (s <= rg->max_sel) {
				*sel = (uint8_t)s;
				return 0;
			}
		}
	}
	return -1;
}

int hontoh_power_regulator_set_voltage(const char *name, uint32_t mv)
{
	const struct axp_rail *r = axp_rail_find(name);
	uint8_t sel;

	if (!pw_inited && hontoh_power_init() != 0)
		return -1;
	if (r == NULL)
		return -1;
	if (r->fixed_mv != 0)
		return mv == r->fixed_mv ? 0 : -1;
	if (axp_rail_sel(r, mv, &sel) != 0)
		return -1;
	return axp_upd(r->vsel_reg, r->vsel_mask, sel);
}

int hontoh_power_regulator_enable(const char *name, int enable)
{
	const struct axp_rail *r = axp_rail_find(name);

	if (!pw_inited && hontoh_power_init() != 0)
		return -1;
	if (r == NULL)
		return -1;
	if (r->fixed_mv != 0)
		return 0;	/* fixed rails are always on */
	if (r->en_reg == 0)
		return -1;
	return axp_upd(r->en_reg, r->en_mask, enable ? r->en_mask : 0);
}

/* ---- charger ----------------------------------------------------------- */

/* REG62h: 25 mA steps up to 200 mA, then 100 mA steps; 17..31 reserved. */
static uint8_t axp_icc_sel(uint32_t ma)
{
	uint32_t sel;

	if (ma > 1000u)
		ma = 1000u;
	if (ma <= 200u)
		sel = ma / 25u;
	else
		sel = (ma - 200u) / 100u + 8u;
	return (uint8_t)sel;
}

/* REG16h input current limit: 100/500/900/1000/1500/2000 mA, selectors 6..7
 * reserved. */
static uint8_t axp_iin_sel(uint32_t ma)
{
	static const uint32_t tbl[6] = { 100, 500, 900, 1000, 1500, 2000 };
	uint32_t sel;

	for (sel = 0; sel < 6u; sel++)
		if (ma < tbl[sel])
			break;
	if (sel > 0u)
		sel--;
	if (sel > 5u)
		sel = 5u;
	return (uint8_t)sel;
}

/* REG64h end of charge voltage selector (stock axp2101.ko
 * charger_probe and compas axp_cv_sel; AXP2101 datasheet/CHARGE_MANAGEMENT:
 * 1=4.00, 2=4.10, 3=4.20, 4=4.35, 5=4.40 V).  The stock 4400 mV parameter
 * therefore selects 5 (4.40 V).  Values above 4500 mV are rejected by
 * hontoh_power_charger_set_limit(); stay at 4.40 V here. */
static uint8_t axp_cv_sel(uint32_t mv)
{
	if (mv < 4100u)
		return 1;	/* 4.00 V */
	if (mv < 4200u)
		return 2;	/* 4.10 V */
	if (mv < 4350u)
		return 3;	/* 4.20 V */
	if (mv < 4400u)
		return 4;	/* 4.35 V */
	return 5;		/* 4.40 V */
}

int hontoh_power_charger_set_limit(uint32_t voltage_mv, uint32_t current_ma)
{
	if (!pw_inited && hontoh_power_init() != 0)
		return -1;
	if (!pw_ok)
		return -1;

	if (voltage_mv != 0u) {
		if (voltage_mv > 4500u)
			return -1;	/* above the charger's range */
		if (axp_upd(AXP_CV, 0x07, axp_cv_sel(voltage_mv)) != 0)
			return -1;
	}
	if (current_ma != 0u) {
		if (axp_upd(AXP_ICC, 0x1f, axp_icc_sel(current_ma)) != 0)
			return -1;
	}
	return 0;
}

/* ---- fuel gauge -------------------------------------------------------- */

/* The gauge battery model of compas kit/modules/axp2101 (128 bytes, one per
 * AXP_BROM write). */
static const uint8_t axp_gauge_model[128] = {
	0x01, 0xf5, 0x00, 0x00, 0xfb, 0x00, 0x00, 0xfb, 0x00, 0x1e, 0x32, 0x01, 0x14, 0x04, 0xd8, 0x04,
	0x74, 0xfd, 0x58, 0x0b, 0xb3, 0x10, 0x3f, 0xfb, 0xc8, 0x00, 0xbe, 0x03, 0x4e, 0x06, 0x3f, 0x06,
	0x02, 0x0a, 0xd3, 0x0f, 0x74, 0x0f, 0x31, 0x09, 0xe5, 0x0e, 0xb9, 0x0e, 0xc0, 0x04, 0xbe, 0x04,
	0xbb, 0x09, 0xb4, 0x0e, 0xa0, 0x0e, 0x92, 0x09, 0x79, 0x0e, 0x4c, 0x0e, 0x27, 0x03, 0xfc, 0x03,
	0xd5, 0x08, 0xbc, 0x0d, 0x9c, 0x0d, 0x55, 0x06, 0xb8, 0x2e, 0x24, 0x2e, 0x2e, 0x24, 0x2e, 0x24,
	0xc5, 0x98, 0x7e, 0x66, 0x4e, 0x44, 0x38, 0x1a, 0x12, 0x0a, 0xf6, 0x00, 0x00, 0xf6, 0x00, 0xf6,
	0x00, 0xfb, 0x00, 0x00, 0xfb, 0x00, 0x00, 0xfb, 0x00, 0x00, 0xf6, 0x00, 0x00, 0xf6, 0x00, 0xf6,
	0x00, 0xfb, 0x00, 0x00, 0xfb, 0x00, 0x00, 0xfb, 0x00, 0x00, 0xf6, 0x00, 0x00, 0xf6, 0x00, 0xf6,
};

static int axp_gauge_reset(void)
{
	uint8_t v;

	if (axp_rd(AXP_GAUGE_RESET, &v) != 0)
		return -1;
	if (axp_wr(AXP_GAUGE_RESET, (uint8_t)(v | 0x04)) != 0)
		return -1;
	return axp_wr(AXP_GAUGE_RESET, (uint8_t)(v & (uint8_t)~0x04));
}

/* Load the battery model into the gauge (compas axp210x_model_update, with
 * a 1 s busy-wait where the kernel module sleeps).  Charging is off while
 * the model is written and is re-enabled afterwards. */
static int axp_gauge_model_load(void)
{
	uint8_t v;
	unsigned int i;

	if (axp_rd(AXP_MODULE_EN, &v) != 0)
		return -1;
	if (axp_wr(AXP_MODULE_EN, (uint8_t)(v & (uint8_t)~MODULE_EN_CHARGE)) != 0)
		return -1;
	axp_delay_ms(1000);

	if (axp_gauge_reset() != 0)
		goto err;
	if (axp_rd(AXP_GAUGE_CFG, &v) != 0)
		goto err;
	if (axp_wr(AXP_GAUGE_CFG, (uint8_t)(v & (uint8_t)~GAUGE_CFG_BROM)) != 0)
		goto err;
	if (axp_wr(AXP_GAUGE_CFG, (uint8_t)(v | GAUGE_CFG_BROM)) != 0)
		goto err;
	for (i = 0; i < sizeof(axp_gauge_model); i++)
		if (axp_wr(AXP_BROM, axp_gauge_model[i]) != 0)
			goto err;
	if (axp_rd(AXP_GAUGE_CFG, &v) != 0)
		goto err;
	if (axp_wr(AXP_GAUGE_CFG, (uint8_t)(v & (uint8_t)~GAUGE_CFG_BROM)) != 0)
		goto err;
	if (axp_wr(AXP_GAUGE_CFG, (uint8_t)(v | GAUGE_CFG_BROM)) != 0)
		goto err;
	if (axp_rd(AXP_GAUGE_CFG, &v) != 0)
		goto err;
	if (axp_wr(AXP_GAUGE_CFG,
		   (uint8_t)((v & (uint8_t)~GAUGE_CFG_BROM) | GAUGE_CFG_SRAM)) != 0)
		goto err;
	if (axp_gauge_reset() != 0)
		goto err;

	if (axp_rd(AXP_MODULE_EN, &v) == 0)
		axp_wr(AXP_MODULE_EN, (uint8_t)(v | MODULE_EN_CHARGE));
	return 0;

err:
	if (axp_rd(AXP_GAUGE_CFG, &v) == 0)
		axp_wr(AXP_GAUGE_CFG, (uint8_t)(v & (uint8_t)~GAUGE_CFG_BROM));
	axp_gauge_reset();
	if (axp_rd(AXP_MODULE_EN, &v) == 0)
		axp_wr(AXP_MODULE_EN, (uint8_t)(v | MODULE_EN_CHARGE));
	return -1;
}

/* Battery level from the AXP gauge, or a voltage-proportional estimate.
 * The model is loaded on first use when the gauge is not already running
 * one (stock firmware leaves it running; a fresh PMIC boot does not). */
static int axp_battery_percent(uint32_t mv, int charging)
{
	uint8_t cfg, soc;

	if (!gauge_ok && !gauge_tried) {
		gauge_tried = 1;
		gauge_ok = axp_gauge_model_load() == 0;
		if (!gauge_ok)
			x1600_uart_puts("axp2101: gauge model load failed\n");
	}
	if (gauge_ok &&
	    axp_rd(AXP_GAUGE_CFG, &cfg) == 0 && (cfg & GAUGE_CFG_SRAM) &&
	    axp_rd(AXP_SOC, &soc) == 0)
		return soc > 100 ? 100 : soc;

	/* Voltage-proportional fallback (no current measurement available:
	 * the estimate drifts high while charging). */
	{
		uint32_t lo = 3300u, hi = charging ? 4350u : 4150u;

		if (mv <= lo)
			return 0;
		if (mv >= hi)
			return 100;
		return (int)((mv - lo) * 100u / (hi - lo));
	}
}

/* ---- init and battery status ------------------------------------------- */

/* Regulator voltages/enables from the stock axp2101.sh (work_voltage in uV,
 * boot_on).  Rails not listed here (dcdc5, cpusldo, rtcldo1) keep their PMIC
 * defaults. */
static const struct {
	const char *name;
	uint32_t mv;
	int on;
} axp_boot_rails[] = {
	{ "dcdc1", 3300, 1 },
	{ "dcdc2", 1100, 1 },
	{ "dcdc3", 1800, 1 },
	{ "dcdc4", 1200, 1 },	/* dcdc4_auto_x1600e_en_hn=1, X1600E */
	{ "rtcldo", 1800, 1 },
	{ "aldo2", 3300, 0 },	/* touch supply, enabled by the touch driver */
	{ "aldo3", 3300, 1 },
	{ "aldo1", 3300, 0 },
	{ "aldo4", 3300, 0 },
	{ "bldo1", 3300, 0 },	/* LCD supplies, enabled by the display driver */
	{ "bldo2", 3300, 0 },
	{ "dldo1", 3300, 0 },
	{ "dldo2", 1250, 0 },
};

int hontoh_power_init(void)
{
	uint8_t id, cfg;
	unsigned int i;
	unsigned int cfg_fail = 0;
	unsigned int t;

	if (pw_inited)
		return pw_ok ? 0 : -1;
	pw_inited = 1;

	if (x1600_i2c_init(AXP_BUS, AXP_BUS_HZ) != 0) {
		pw_inited = 0;
		return -1;
	}

	/* PMIC interrupt pin: held as input, unused (poll-based driver). */
	x1600_gpio_set_func(PIN_PMU_INT, GPIO_FUNC_IN, 0);

	/* Chip ID read with retries: a cold PMIC/I2C bus may need a moment. */
	id = 0;
	for (t = 0; t < 3u; t++) {
		if (axp_rd(AXP_CHIP_ID, &id) == 0)
			break;
		{
			uint64_t end = x1600_ost_now_us() + 2000u;

			while (x1600_ost_now_us() < end)
				;
		}
	}
	if (t == 3u) {
		pw_inited = 0;	/* allow a later retry */
		x1600_uart_puts("axp2101: PMIC not responding\n");
		return -1;
	}
	id &= 0xcf;
	if (id != AXP2101_CHIP_A && id != AXP2101_CHIP_B) {
		pw_inited = 0;
		x1600_uart_puts("axp2101: unexpected chip id\n");
		return -1;
	}
	chip_b = (id == AXP2101_CHIP_B);
	pw_ok = 1;	/* the PMIC answers; rail writes may proceed */

	/* Chip setup, compas axp2101_dts_parse + charger probe + init_chip.
	 * Like the stock/compas drivers, optional charger/TS/ADC settings are
	 * best effort: a failure here must never stop the boot rails (and the
	 * LCD supplies bldo1/bldo2) from being configured. */
	cfg_fail += axp_upd(AXP_COMM_CFG, 0x0c, 0x0c) != 0;
	cfg_fail += axp_wr(AXP_VOFF, 0x00) != 0;
	cfg_fail += axp_upd(AXP_PWROK_SEQ, 0x03, 0x00) != 0;
	cfg_fail += axp_upd(AXP_TS_CTRL, 0x0a, 0x00) != 0;
	cfg_fail += axp_upd(AXP_CV, 0x07, axp_cv_sel(AXP_CV_LIMIT_MV)) != 0;
	cfg_fail += axp_upd(AXP_BTN_CHG_CV, 0x07, 3) != 0;
	cfg_fail += axp_upd(AXP_CHGLED, 0x07, 0x00) != 0;
	cfg_fail += axp_wr(AXP_LOW_WARN, 0xa0) != 0;
	cfg_fail += axp_upd(AXP_IPRECHG, 0x0f,
			    (uint8_t)(AXP_PRECHARGE_MA / 25u)) != 0;
	cfg_fail += axp_upd(AXP_ITERM, 0x1f,
			    (uint8_t)(0x10 | AXP_CHARGE_TERM_MA / 25)) != 0;
	cfg_fail += axp_upd(AXP_IIN_LIM, 0x07,
			    axp_iin_sel(AXP_INPUT_LIMIT_MA)) != 0;
	cfg_fail += axp_upd(AXP_ICC, 0x1f,
			    axp_icc_sel(AXP_CHARGE_CURRENT_MA)) != 0;
	cfg_fail += axp_wr(AXP_BAT_DET, 0x04) != 0;
	cfg_fail += axp_wr(AXP_TS_H, 0x00) != 0;
	cfg_fail += axp_wr(AXP_BATFET_CTRL, 0x00) != 0;
	cfg_fail += axp_wr(AXP_TS_VLTF_CHG, 0x2c) != 0;
	cfg_fail += axp_wr(AXP_TS_VHTF_CHG, 0x66) != 0;
	/* ADC enable is two consecutive registers: 0x30=0x02, 0x31=0x08. */
	cfg_fail += axp_wr(AXP_ADC_EN, 0x02) != 0;
	cfg_fail += axp_wr(AXP_ADC_EN + 1, 0x08) != 0;

	/* Boot-time regulator configuration from the stock axp2101.sh.
	 * Attempt every rail even if one write fails. */
	for (i = 0; i < sizeof(axp_boot_rails) / sizeof(axp_boot_rails[0]); i++) {
		if (hontoh_power_regulator_set_voltage(axp_boot_rails[i].name,
						       axp_boot_rails[i].mv) != 0)
			cfg_fail++;
		if (axp_boot_rails[i].on &&
		    hontoh_power_regulator_enable(axp_boot_rails[i].name, 1) != 0)
			cfg_fail++;
	}

	/* Charging on (compas axp_charge_enable_write). */
	cfg_fail += axp_upd(AXP_MODULE_EN, MODULE_EN_CHARGE,
			    MODULE_EN_CHARGE) != 0;

	/* Is the gauge already running its model (stock firmware left it
	 * running)?  If not, it is loaded lazily when the CW2015 gauge is
	 * missing. */
	if (axp_rd(AXP_GAUGE_CFG, &cfg) == 0)
		gauge_ok = (cfg & GAUGE_CFG_SRAM) != 0;

	if (cfg_fail)
		x1600_uart_puts("axp2101: some optional settings failed\n");
	return 0;
}

/* Cut the SoC supply: AXP_COMM_CFG bit 0 (compas axp20x_power_off). */
int hontoh_power_off(void)
{
	uint8_t val;

	if (!pw_inited && hontoh_power_init() != 0)
		return -1;
	if (!pw_ok)
		return -1;
	if (axp_rd(AXP_COMM_CFG, &val) != 0)
		return -1;
	if (axp_wr(AXP_COMM_CFG, (uint8_t)(val | 0x01u)) != 0)
		return -1;
	return 0;
}

int hontoh_power_battery_read(struct hontoh_battery *out)
{
	uint8_t st1 = 0, st2 = 0;
	uint32_t mv = 0, cw_mv = 0;
	int cw_pct = -1;
	unsigned int st;

	if (out == NULL)
		return -1;
	if (!pw_inited && hontoh_power_init() != 0)
		return -1;
	if (!pw_ok)
		return -1;

	memset(out, 0, sizeof(*out));

	if (axp_rd(AXP_STATUS1, &st1) != 0 ||
	    axp_rd(AXP_STATUS2, &st2) != 0 ||
	    axp_rd_adc(AXP_VBAT_H, 0x3f, &mv) != 0)
		return -1;

	out->usb_online = (st1 & STATUS1_VBUS_GOOD) ? 1 : 0;
	out->voltage_mv = mv;

	/* Battery presence: chip 0x4a reports it in REG00h bit 3; chip 0x47
	 * is detected through two healthy VBAT readings in a row (compas
	 * axp210x_battery_check). */
	if (chip_b) {
		out->present = (st1 & STATUS1_BAT_PRESENT) ? 1 : 0;
	} else {
		if (mv >= 2000u) {
			if (bat_seen < 2)
				bat_seen++;
		} else {
			bat_seen = 0;
		}
		out->present = bat_seen >= 2;
	}

	/* REG01h charge state: 0 trickle, 1 precharge, 2 constant current,
	 * 3 constant voltage, 4 done, 5 not charging (then bits 6..5 give
	 * the current direction, 1 = into the battery). */
	st = st2 & 0x07;
	out->charging = (st >= 1 && st <= 3) ||
			(st == 5 && ((st2 >> 5) & 0x03) == 1);

	/* Level: the CW2015 gauge is the source of record; the voltage it
	 * reports is used for the battery voltage as well. */
	if (cw2015_read_percent(&cw_pct, &cw_mv) == 0 && cw_mv != 0u) {
		out->percent = cw_pct;
		out->voltage_mv = cw_mv;
	} else {
		out->percent = axp_battery_percent(out->voltage_mv, out->charging);
	}

	/* No battery current ADC is read: report the programmed charge
	 * current while charging, 0 otherwise. */
	out->current_ma = out->charging ? (int)AXP_CHARGE_CURRENT_MA : 0;
	out->temp_c = 0;	/* TS NTC mapping not implemented */
	return 0;
}
