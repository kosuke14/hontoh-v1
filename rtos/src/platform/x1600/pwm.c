/*
 * X1600E PWM controller (8 channels @ 0x134c0000, kseg1 0xb34c0000).
 *
 * Register model per compas kit/modules/soc_pwm/soc_pwm.c (a drop-in
 * replacement of the stock HiBy soc_pwm module, itself the reference
 * for the X1600 block) and the stock dts node pwm@0x134c0000:
 *
 *   ENS 0x00 write 1: channel on      ENC 0x04 write 1: channel off
 *   UPT 0x10 write 1: load WCFG       BUSY 0x14 1 while load pending
 *   MODE 0x20 0 waveform, 1 DMA       INL 0x24 output level at period start
 *   IDL 0x28 output level while idle  CCFG(n) 0x40+4n clock divider (2^v)
 *   WCFG(n) 0x80+4n low count 15:0, high count 31:16
 *
 * Waveform mode only (MODE = 0), which is what the backlight and LED
 * code uses.  Channel data word: [31:16] = counts at the INL level,
 * [15:0] = counts at the other level.  Levels 0 and `levels` hold the
 * pin at a constant level through the GPIO function and switch the
 * channel off, exactly like pwm2_set_level() does for the stock
 * pwm_backlight module.
 *
 * Counter clock: mux_pwm (CPM_PWMCDR bits 31:30, table sclka/mpll/epll)
 * -> div_pwm (CPM_PWMCDR bits 3:0, divide = value + 1) -> gate_pwm
 * (CLKGR1 bit 5).
 */
#include "hontoh/platform.h"
#include "x1600_regs.h"

/* ---- registers ---------------------------------------------------------- */

#define X1600_PWM_PHYS		0x134c0000u

#define PWM_ENS			0x00u
#define PWM_ENC			0x04u
#define PWM_UPT			0x10u
#define PWM_BUSY		0x14u
#define PWM_MODE		0x20u
#define PWM_INL			0x24u
#define PWM_IDL			0x28u
#define PWM_CCFG(n)		(0x40u + 4u * (n))
#define PWM_WCFG(n)		(0x80u + 4u * (n))

#define PWM_CHANNELS		8u
#define PWM_MAX_COUNT		0xffffu
#define PWM_DIV_TRIES		8u

/* gate_pwm: CLKGR1 bit 5 -> flat gate bit 32 + 5. */
#define X1600_GATE_PWM		37u

/* CPM_PWMCDR: mux_pwm sel bits 31:30 (0 sclka, 1 mpll, 2 epll),
 * div_pwm bits 3:0 (divide = value + 1).  soc/cpm.h: offset 0x6c. */
#define X1600_CPM_PWMCDR	(X1600_CPM_BASE + 0x6cu)
/* CPM_CPEPCR: EPLL control (soc/cpm.h offset 0x18). */
#define X1600_CPM_CPEPCR	(X1600_CPM_BASE + 0x18u)

/* Waveform load budget: ~1.5 periods, as soc_pwm's PWM_UPDATE_WAIT_US
 * (1500000 / freq), floored so short periods still get a window. */
#define PWM_LOAD_WAIT_MIN_US	100u

/* ---- channel table (soc_pwm pwm_gpio_array) ------------------------------
 * A channel is requested by pin; the id is the controller channel.
 */
struct pwm_pin {
	uint32_t pin;
	uint32_t func;
	int id;
};

static const struct pwm_pin g_pwm_pins[] = {
	{ X1600_GPIO_PB(9u),  X1600_GPIO_FUNC_1, 6 },
	{ X1600_GPIO_PB(10u), X1600_GPIO_FUNC_1, 7 },
	{ X1600_GPIO_PB(19u), X1600_GPIO_FUNC_2, 5 },
	{ X1600_GPIO_PB(20u), X1600_GPIO_FUNC_2, 6 },
	{ X1600_GPIO_PB(21u), X1600_GPIO_FUNC_2, 7 },
	{ X1600_GPIO_PC(0u),  X1600_GPIO_FUNC_0, 0 },
	{ X1600_GPIO_PC(1u),  X1600_GPIO_FUNC_0, 1 },
	{ X1600_GPIO_PC(2u),  X1600_GPIO_FUNC_0, 2 },
	{ X1600_GPIO_PC(24u), X1600_GPIO_FUNC_1, 3 },
	{ X1600_GPIO_PC(25u), X1600_GPIO_FUNC_1, 4 },
	{ X1600_GPIO_PC(26u), X1600_GPIO_FUNC_1, 5 },
};

#define PWM_NR_PINS		(sizeof(g_pwm_pins) / sizeof(g_pwm_pins[0]))

struct pwm_channel {
	int configed;
	int enabled;
	int gpio_forced;	/* pin held as constant-level GPIO output */
	uint32_t pin;
	uint32_t func;
	uint32_t period;	/* counts per waveform period */
	uint32_t levels;
	uint32_t high;		/* counts at the start level */
	uint32_t low;		/* counts at the other level */
	uint32_t load_wait_us;
	int idle_level;
};

static struct pwm_channel g_pwm[PWM_CHANNELS];

/* ---- register / clock helpers --------------------------------------------- */

static uint32_t pwm_rd(uint32_t off)
{
	return x1600_rd32(X1600_PWM_PHYS + off);
}

static void pwm_wr(uint32_t off, uint32_t v)
{
	x1600_wr32(X1600_PWM_PHYS + off, v);
}

static void pwm_set_bit(uint32_t off, uint32_t id, int on)
{
	uint32_t v = pwm_rd(off);

	v &= ~(1u << id);
	if (on)
		v |= 1u << id;
	pwm_wr(off, v);
}

/* X1600 PLL (clk-pll-v2.c, non-X2580 path): rate = ext / od1 / od0 / n
 * * m, raw CPM register fields (same shape as cpm.c). */
static uint32_t pwm_pll_hz(uint32_t pcr)
{
	uint32_t m, n, od1, od0;

	m   = (pcr >> X1600_PLL_M_SFT) & X1600_PLL_M_MSK;
	n   = (pcr >> X1600_PLL_N_SFT) & X1600_PLL_N_MSK;
	od1 = (pcr >> X1600_PLL_OD1_SFT) & X1600_PLL_OD1_MSK;
	od0 = (pcr >> X1600_PLL_OD0_SFT) & X1600_PLL_OD0_MSK;

	if (n == 0u || od1 == 0u || od0 == 0u)
		return 0u;

	return (X1600_EXTAL_HZ / (od1 * od0) / n) * m;
}

/* mux_pwm -> div_pwm chain, read back from CPM (clk-x1600.c entries
 * CLK_MUX_PWM / CLK_DIV_PWM). */
static uint32_t pwm_source_hz(void)
{
	uint32_t cdr = x1600_rd32(X1600_CPM_PWMCDR);
	uint32_t rate;

	switch ((cdr >> 30u) & 0x3u) {
	case 0u:			/* sclka: ext or apll (CPCCR 31:30) */
		switch ((x1600_rd32(X1600_CPCCR) >> X1600_CPCCR_SCLKA_SEL_SFT) & 0x3u) {
		case 1u:
			rate = X1600_EXTAL_HZ;
			break;
		case 2u:
			rate = pwm_pll_hz(x1600_rd32(X1600_CPAPCR));
			break;
		default:
			return 0u;	/* sclka stopped */
		}
		break;
	case 1u:
		rate = pwm_pll_hz(x1600_rd32(X1600_CPMPCR));
		break;
	case 2u:
		rate = pwm_pll_hz(x1600_rd32(X1600_CPM_CPEPCR));
		break;
	default:
		return 0u;
	}

	return rate / ((cdr & 0xfu) + 1u);
}

/* ---- public channel API ---------------------------------------------------- */

/* The controller channel that drives `pin`, or -1 (pwm2_request). */
int x1600_pwm_channel_of(uint32_t pin)
{
	uint32_t i;

	for (i = 0; i < PWM_NR_PINS; i++)
		if (g_pwm_pins[i].pin == pin)
			return g_pwm_pins[i].id;
	return -1;
}

/*
 * Configure a channel for waveform output: `freq` Hz, levels 0..levels
 * (exclusive of PWM_MAX_COUNT), idle_level = steady level while stopped.
 * The period is rounded to a whole number of levels (exact_levels).
 * Returns 0, or -1 on bad arguments / unsupported clock.
 */
int x1600_pwm_init(int channel, uint32_t freq, uint32_t levels, int idle_level)
{
	struct pwm_channel *p;
	uint32_t src, rate, period, tries, k;

	if ((uint32_t)channel >= PWM_CHANNELS || freq == 0u || levels == 0u ||
	    levels >= PWM_MAX_COUNT)
		return -1;

	/* Find the pin that carries this channel (first match). */
	{
		uint32_t i;
		int found = 0;

		for (i = 0; i < PWM_NR_PINS; i++) {
			if (g_pwm_pins[i].id == channel) {
				g_pwm[channel].pin = g_pwm_pins[i].pin;
				g_pwm[channel].func = g_pwm_pins[i].func;
				found = 1;
				break;
			}
		}
		if (!found)
			return -1;
	}

	p = &g_pwm[channel];
	if (p->enabled)
		return -1;

	x1600_cpm_enable_gate(X1600_GATE_PWM);

	/* Halve the counter clock until the period fits 16 bits, at most
	 * seven times (soc_pwm pwm2_config); k is the CCFG divider. */
	src = pwm_source_hz();
	if (src < freq)
		return -1;
	rate = src;
	k = 0;
	for (tries = PWM_DIV_TRIES;;) {
		period = rate / freq;
		if (period <= PWM_MAX_COUNT || --tries == 0u)
			break;
		rate >>= 1u;
		k++;
	}
	if (period > PWM_MAX_COUNT)
		period = PWM_MAX_COUNT;
	if (period < levels)
		period = levels;
	else
		period -= period % levels;	/* whole levels per period */
	if (period == 0u)
		period = levels;

	p->period = period;
	p->levels = levels;
	p->idle_level = idle_level ? 1 : 0;
	/* Load budget ~1.5 waveform periods (freq is the requested rate;
	 * rate/period may have been clamped up to `levels`). */
	p->load_wait_us = 1500000u / freq;
	if (p->load_wait_us < PWM_LOAD_WAIT_MIN_US)
		p->load_wait_us = PWM_LOAD_WAIT_MIN_US;

	pwm_wr(PWM_CCFG(channel), k);
	pwm_set_bit(PWM_IDL, (uint32_t)channel, p->idle_level);
	pwm_set_bit(PWM_INL, (uint32_t)channel, !p->idle_level);
	pwm_set_bit(PWM_MODE, (uint32_t)channel, 0);	/* waveform mode */

	p->configed = 1;
	return 0;
}

/*
 * Set the duty as a level in 0..levels (as configured).  Level 0 and
 * level == levels hold the pin constant (GPIO function, channel off).
 */
int x1600_pwm_set_level(int channel, uint32_t level)
{
	struct pwm_channel *p;
	uint32_t data;
	int constant;

	if ((uint32_t)channel >= PWM_CHANNELS)
		return -1;
	p = &g_pwm[channel];
	if (!p->configed)
		return -1;
	if (level > p->levels)
		level = p->levels;

	if (level) {
		level = level * p->period / p->levels;
		if (level == 0u)
			level = 1u;
	}

	if (p->idle_level) {
		p->high = p->period - level;
		p->low = level;
	} else {
		p->low = p->period - level;
		p->high = level;
	}

	if (p->low == 0u) {
		/* Constant high: start level 1, never toggles. */
		p->gpio_forced = 1;
		x1600_gpio_set_func(p->pin, X1600_GPIO_OUTPUT1, X1600_GPIO_PULL_NONE);
		data = ((p->period - 1u) << 16) | 1u;
		constant = 1;
	} else if (p->high == 0u) {
		/* Constant low. */
		p->gpio_forced = 1;
		x1600_gpio_set_func(p->pin, X1600_GPIO_OUTPUT0, X1600_GPIO_PULL_NONE);
		data = (1u << 16) | ((p->period - 1u) & 0xffffu);
		constant = 1;
	} else {
		if (p->gpio_forced) {
			p->gpio_forced = 0;
			x1600_gpio_set_func(p->pin, p->func, X1600_GPIO_PULL_NONE);
		}
		data = (p->low & 0xffffu) | (p->high << 16);
		constant = 0;
	}

	pwm_wr(PWM_WCFG(channel), data);
	pwm_set_bit(PWM_UPT, (uint32_t)channel, 1);

	if (!p->enabled) {
		x1600_gpio_set_func(p->pin, p->func, X1600_GPIO_PULL_NONE);
		pwm_wr(PWM_ENS, 1u << (uint32_t)channel);
		p->enabled = 1;
	}

	/* Wait out the waveform load (per-channel BUSY bit). */
	{
		uint64_t start = x1600_ost_now_us();

		while (pwm_rd(PWM_BUSY) & (1u << (uint32_t)channel)) {
			if (x1600_ost_now_us() - start >= p->load_wait_us)
				return -1;
		}
	}

	if (constant && p->enabled) {
		/* The pin is held by the GPIO function; stop the channel. */
		pwm_wr(PWM_ENC, 1u << (uint32_t)channel);
		p->enabled = 0;
	}
	return 0;
}

int x1600_pwm_release(int channel)
{
	struct pwm_channel *p;

	if ((uint32_t)channel >= PWM_CHANNELS)
		return -1;
	p = &g_pwm[channel];
	if (p->enabled) {
		pwm_wr(PWM_ENC, 1u << (uint32_t)channel);
		p->enabled = 0;
	}
	if (p->gpio_forced) {
		p->gpio_forced = 0;
		x1600_gpio_set_func(p->pin, X1600_GPIO_INPUT, X1600_GPIO_PULL_NONE);
	}
	p->configed = 0;
	return 0;
}
