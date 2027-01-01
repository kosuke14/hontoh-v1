/*
 * sgm31324 -- SGMICRO SGM31324 RGB charger LED of the TempoTec V1, I2C bus 0,
 * 7-bit address 0x30, plus the white LED on GPIO PC01 (active high).
 *
 * Bare-metal port of the stock leds_sgm31324_add.ko as configured by
 * /root/module_driver/leds_sgm31324_add.sh: enable_gpio=-1 (none),
 * wled_gpio=PC01, wled_active_level=1, wled_pattern_id=11, and the eleven
 * register patterns written there (registers 0..9, two hex digits each).
 * A "pattern" is one full write of the controller's registers 0 to 9;
 * pattern 0 is the driver's built-in off pattern, patterns 1..11 are the
 * stock sequences in the order the script writes them.
 *
 * The SGM31324 register semantics are not publicly documented, so the
 * stock sequences are reproduced verbatim.  The mapping of the semantic
 * states is an assumption (the stock application's choice is not visible
 * here): charging = breathing pattern 1, full = steady pattern 8, blink =
 * pattern 3.  hontoh_led_set_pattern() allows retuning without touching
 * the driver.
 *
 * No Linux/POSIX dependency: only the freestanding headers and hontoh headers.
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "hontoh/platform.h"
#include "hontoh/i2c.h"
#include "hontoh/led.h"

#define SGM_BUS			X1600_I2C_BUS0
#define SGM_BUS_HZ		400000u
#define SGM_I2C_ADDR		0x30
#define SGM_NREGS		10

/* GPIO function codes (5-bit UAE codes of x1600_regs.h, duplicated so this
 * driver only depends on the hontoh headers). */
#define GPIO_FUNC_OUT0		0x0104u
#define GPIO_FUNC_OUT1		0x0105u
#define PIN_WLED		(2u * 32u + 1u)		/* PC01 */

/* The stock leds_sgm31324_add.sh pattern table: index 0 is the driver's
 * built-in off pattern (all registers 0, control register 9 = 0x06), rows
 * 1..11 are the "regs=" lines of the script in order.  Pattern 11 is the
 * white-LED pattern: the controller is driven dark and PC01 goes high. */
static const uint8_t sgm_off_pattern[SGM_NREGS] = {
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06,
};

static const uint8_t sgm_patterns[][SGM_NREGS] = {
	{ 0x00, 0x00, 0x00, 0x00, 0x54, 0x00, 0x01, 0x01, 0x07, 0x06 },
	{ 0x00, 0x00, 0x00, 0x00, 0x45, 0x00, 0x38, 0x0b, 0x00, 0x00 },
	{ 0x00, 0x00, 0x00, 0x00, 0x54, 0x00, 0x00, 0x06, 0x06, 0x00 },
	{ 0x00, 0x00, 0x00, 0x00, 0x45, 0x00, 0x40, 0x04, 0x00, 0x00 },
	{ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06 },
	{ 0x00, 0x1e, 0x7d, 0x00, 0x42, 0xbb, 0x2f, 0x00, 0x00, 0x06 },
	{ 0x00, 0x0e, 0x7d, 0x00, 0x42, 0x66, 0x3f, 0x00, 0x00, 0x06 },
	{ 0x00, 0x00, 0x00, 0x00, 0x44, 0x00, 0x00, 0x05, 0x00, 0x06 },
	{ 0x00, 0x00, 0x00, 0x00, 0x54, 0x00, 0x00, 0x00, 0x0d, 0x06 },
	{ 0x00, 0x00, 0x00, 0x00, 0x51, 0x00, 0x1c, 0x00, 0x05, 0x06 },
	{ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06 },
};

#define SGM_NR_PATTERNS		(int)(sizeof(sgm_patterns) / SGM_NREGS)
#define SGM_WLED_PATTERN	11	/* stock wled_pattern_id */

static int led_inited;
static int led_ok;
static int led_pattern = -1;	/* pattern currently driven, -1 = none */

static void sgm_wled_pin(int on)
{
	x1600_gpio_set_func(PIN_WLED, on ? GPIO_FUNC_OUT1 : GPIO_FUNC_OUT0, 0);
}

/* Write one full register frame (registers 0..9). */
static int sgm_write(const uint8_t *regs)
{
	unsigned int i;

	for (i = 0; i < SGM_NREGS; i++)
		if (x1600_i2c_write_reg(SGM_BUS, SGM_I2C_ADDR, (uint8_t)i,
					regs[i]) != 0)
			return -1;
	return 0;
}

/* compas sgm31324_run_predef_led_pattern(): pattern 0 is off (controller
 * dark, both LEDs inactive), the white-LED pattern lights PC01 and turns
 * the controller dark, everything else drives the RGB controller. */
static int sgm_run_pattern(int id)
{
	const uint8_t *regs;

	if (id == 0) {
		sgm_wled_pin(0);
		regs = sgm_off_pattern;
	} else if (id == SGM_WLED_PATTERN) {
		sgm_wled_pin(1);
		regs = sgm_off_pattern;
	} else {
		sgm_wled_pin(0);
		regs = sgm_patterns[id - 1];
	}

	if (sgm_write(regs) != 0)
		return -1;
	led_pattern = id;
	return 0;
}

int hontoh_led_init(void)
{
	if (led_inited)
		return led_ok ? 0 : -1;
	led_inited = 1;

	if (x1600_i2c_init(SGM_BUS, SGM_BUS_HZ) != 0)
		return -1;

	/* The white LED starts off; probing the controller by driving the
	 * off pattern is the detection step (the SGM31324 has no ID
	 * register the compas driver reads). */
	sgm_wled_pin(0);
	if (sgm_run_pattern(0) != 0) {
		x1600_uart_puts("sgm31324: LED controller not responding\n");
		return -1;
	}

	led_ok = 1;
	return 0;
}

int hontoh_led_set_pattern(int pattern)
{
	if (!led_inited && hontoh_led_init() != 0)
		return -1;
	if (!led_ok)
		return -1;
	if (pattern < 0 || pattern > SGM_NR_PATTERNS)
		return -1;
	if (pattern == led_pattern)
		return 0;
	return sgm_run_pattern(pattern);
}

int hontoh_led_set_state(enum hontoh_led_state state)
{
	/*
	 * Semantic mapping (assumption, see the header comment):
	 *   OFF      -> pattern 0   (off)
	 *   CHARGING -> pattern 1   (breathing ramp: 54 00 01 01 07 06)
	 *   FULL     -> pattern 8   (steady: 44 00 00 05 00 06)
	 *   BLINK    -> pattern 3   (blink: 54 00 00 06 06 00)
	 */
	static const int map[] = {
		[HONTOH_LED_OFF] = 0,
		[HONTOH_LED_CHARGING] = 1,
		[HONTOH_LED_FULL] = 8,
		[HONTOH_LED_BLINK] = 3,
	};

	if ((unsigned int)state >= sizeof(map) / sizeof(map[0]))
		return -1;
	return hontoh_led_set_pattern(map[state]);
}
