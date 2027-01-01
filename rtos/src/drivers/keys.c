/*
 * Hontoh RTOS - X1600E hardware keys: two GPIO keys + the resistor-ladder
 * ADC key group on SADC channel 0.
 *
 * Stock board config (keyboard_gpio_add.sh / keyboard_adc.sh):
 *   GPIO  PC31 KEY_POWER     (code 116) active_level=0, pull enabled
 *   GPIO  PC28 KEY_PREVIOUS  (code 165) active_level=1, no pull
 *   ADC   channel 0, vref 3300 mV, deviation 100 mV,
 *         key1 code 164 (PLAYPAUSE)  at    0 mV
 *         key2 code 163 (NEXTSONG)   at 2200 mV
 *         key3 code 115 (VOLUMEUP)   at 1750 mV
 *         key4 code 114 (VOLUMEDOWN) at 1115 mV
 *         adc_key_detectime = 100 (ms)
 *
 * x1600_key_poll() samples every source, debounces each against the
 * stock 100 ms detect time using the OST clock, and returns one edge
 * event per call (Linux KEY_* code + pressed flag).  ADC conversion is
 * polled via x1600_sadc_* (rtos/src/platform/x1600/sadc.c).
 */
#include "hontoh/input.h"
#include "hontoh/platform.h"
#include "../platform/x1600/x1600_regs.h"	/* X1600_GPIO_* pin numbers */

/* Channel API of rtos/src/platform/x1600/sadc.c. */
int x1600_sadc_init(uint32_t vref_mv);
int x1600_sadc_read_mv(int channel);

#define KEYS_ADC_CHANNEL	0
#define KEYS_ADC_VREF_MV	3300u
#define KEYS_ADC_DEVIATION	100		/* mV, stock adc_deviation  */
#define KEYS_DEBOUNCE_US	100000u		/* stock detectime 100 ms	*/

#define KEYS_NR_GPIO		2u
#define KEYS_NR_ADC		1u
#define KEYS_NR_SOURCES		(KEYS_NR_GPIO + KEYS_NR_ADC)

struct gpio_key {
	uint32_t pin;
	uint32_t code;
	int active_low;
	int pull;
};

static const struct gpio_key g_keys_gpio[KEYS_NR_GPIO] = {
	{ X1600_GPIO_PC(31u), HONTOH_KEY_POWER,    1, X1600_GPIO_PULL_UP   },
	{ X1600_GPIO_PC(28u), HONTOH_KEY_PREVIOUS, 0, X1600_GPIO_PULL_NONE },
};

struct adc_key {
	uint32_t code;
	uint32_t value_mv;
};

static const struct adc_key g_keys_adc[] = {
	{ HONTOH_KEY_PLAYPAUSE,	 0u },		/* key1 */
	{ HONTOH_KEY_NEXTSONG,	 2200u },	/* key2 */
	{ HONTOH_KEY_VOLUMEUP,	 1750u },	/* key3 */
	{ HONTOH_KEY_VOLUMEDOWN, 1115u },	/* key4 */
};

struct key_src {
	uint32_t pressed;	/* reported key code, 0 = up	 */
	uint32_t candidate;	/* state being debounced	 */
	uint64_t cand_since;	/* when the candidate appeared	 */
	int adc_ok;
};

static struct key_src g_keys[KEYS_NR_SOURCES];
static int g_keys_ready;

/* ---- sampling ------------------------------------------------------------ */

/* Current GPIO key code (0 = up). */
static uint32_t keys_sample_gpio(uint32_t idx)
{
	const struct gpio_key *k = &g_keys_gpio[idx];
	int raw = x1600_gpio_get_value(k->pin);
	int state;

	if (raw < 0)
		return 0;
	state = raw ? 1 : 0;
	if (k->active_low)
		state = !state;
	return state ? k->code : 0u;
}

/* Current ADC key code from the resistor ladder (0 = none/error). */
static uint32_t keys_sample_adc(void)
{
	int mv = x1600_sadc_read_mv(KEYS_ADC_CHANNEL);
	const struct adc_key *best = 0;
	int best_dist = 0;
	uint32_t i;

	if (mv < 0)
		return 0;	/* conversion failed: no reading this poll */

	for (i = 0; i < sizeof(g_keys_adc) / sizeof(g_keys_adc[0]); i++) {
		int dist = mv - (int)g_keys_adc[i].value_mv;

		if (dist < 0)
			dist = -dist;
		if (dist <= KEYS_ADC_DEVIATION &&
		    (!best || dist < best_dist)) {
			best = &g_keys_adc[i];
			best_dist = dist;
		}
	}
	return best ? best->code : 0u;
}

/* ---- public API (hontoh/input.h) ------------------------------------------ */

int x1600_keys_init(void)
{
	uint32_t i;

	if (g_keys_ready)
		return 0;

	/* GPIO keys: input, pull per the stock keyboard_gpio_add.c
	 * (active-low keys get the pull, active-high ones none). */
	for (i = 0; i < KEYS_NR_GPIO; i++)
		x1600_gpio_set_func(g_keys_gpio[i].pin, X1600_GPIO_INPUT,
				    g_keys_gpio[i].pull);

	/* ADC ladder. */
	if (x1600_sadc_init(KEYS_ADC_VREF_MV) != 0) {
		g_keys[KEYS_NR_GPIO].adc_ok = 0;
	} else {
		g_keys[KEYS_NR_GPIO].adc_ok = 1;
	}

	/* Seed every source with its current level so boot-time pin
	 * states are not reported as key presses. */
	for (i = 0; i < KEYS_NR_GPIO; i++) {
		uint32_t now = keys_sample_gpio(i);

		g_keys[i].pressed = now;
		g_keys[i].candidate = now;
		g_keys[i].cand_since = x1600_ost_now_us();
	}
	{
		uint32_t now = keys_sample_adc();

		g_keys[KEYS_NR_GPIO].pressed = now;
		g_keys[KEYS_NR_GPIO].candidate = now;
		g_keys[KEYS_NR_GPIO].cand_since = x1600_ost_now_us();
	}

	g_keys_ready = 1;
	return g_keys[KEYS_NR_GPIO].adc_ok ? 0 : -1;
}

int x1600_key_poll(uint32_t *keycode, int *pressed)
{
	uint64_t now;
	uint32_t i;

	if (!g_keys_ready)
		x1600_keys_init();

	now = x1600_ost_now_us();

	for (i = 0; i < KEYS_NR_SOURCES; i++) {
		struct key_src *s = &g_keys[i];
		uint32_t cur;

		if (i >= KEYS_NR_GPIO && !s->adc_ok)
			continue;

		cur = (i < KEYS_NR_GPIO) ? keys_sample_gpio(i)
					 : keys_sample_adc();

		if (cur != s->candidate) {
			/* Level changed: restart the debounce window. */
			s->candidate = cur;
			s->cand_since = now;
			continue;
		}
		if (cur != s->pressed &&
		    now - s->cand_since >= KEYS_DEBOUNCE_US) {
			/* Stable for the detect time: report the edge. */
			s->pressed = cur;
			if (keycode)
				*keycode = cur;
			if (pressed)
				*pressed = cur ? 1 : 0;
			return 1;
		}
	}
	return 0;
}
