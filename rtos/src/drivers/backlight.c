/*
 * Hontoh RTOS - X1600E PWM display backlight.
 *
 * Stock wiring (pwm_backlight.sh on the TempoTec V1):
 *   pwm_gpio=PC00 (pwm0)  pwm_active_level=1  power_gpio=PA22
 *   power_gpio_vaild_level=1  pwm_freq=10000
 *   default_brightness=0 max_brightness=101
 *
 * Behaviour mirrors compas pwm_backlight.c over compas soc_pwm.c:
 *   - the active level is the PWM high time (idle level 0), so
 *     brightness 0 holds the pin low and brightness max is ~full on;
 *   - brightness 0 also switches the panel power GPIO off;
 *   - percent steps map onto a finer internal level range (1000
 *     levels, 10 per percent) so ramping stays smooth.
 *
 * The low level is x1600_pwm_* in rtos/src/platform/x1600/pwm.c.
 */
#include "hontoh/backlight.h"
#include "hontoh/platform.h"
#include "../platform/x1600/x1600_regs.h"	/* X1600_GPIO_* pin numbers */

/* Channel API of rtos/src/platform/x1600/pwm.c. */
int x1600_pwm_channel_of(uint32_t pin);
int x1600_pwm_init(int channel, uint32_t freq, uint32_t levels, int idle_level);
int x1600_pwm_set_level(int channel, uint32_t level);
int x1600_pwm_release(int channel);

#define BL_PWM_PIN	X1600_GPIO_PC(0u)	/* PC00 = pwm0 */
#define BL_POWER_PIN	X1600_GPIO_PA(22u)	/* PA22, active high */

#define BL_PWM_HZ	10000u			/* stock pwm_freq	 */
#define BL_LEVELS	1000u			/* 10 steps per percent	 */

static int g_bl_channel = -1;
static uint8_t g_bl_percent;

int hontoh_backlight_init(void)
{
	int ch;

	if (g_bl_channel >= 0)
		return 0;		/* already up */

	ch = x1600_pwm_channel_of(BL_PWM_PIN);
	if (ch < 0)
		return -1;
	if (x1600_pwm_init(ch, BL_PWM_HZ, BL_LEVELS, 0) != 0)
		return -1;

	/* Panel power off while dark (stock boots at default_brightness=0). */
	x1600_gpio_set_dir(BL_POWER_PIN, 1);
	x1600_gpio_set_value(BL_POWER_PIN, 0);

	g_bl_channel = ch;
	g_bl_percent = 0;

	/* Level 0: pin constant low, channel parked. */
	x1600_pwm_set_level(ch, 0);
	return 0;
}

void hontoh_backlight_set(uint8_t percent)
{
	if (g_bl_channel < 0)
		return;

	if (percent > 100u)
		percent = 100u;
	g_bl_percent = percent;

	/* Smooth linear mapping: 0.1 % PWM resolution per step. */
	(void)x1600_pwm_set_level(g_bl_channel,
				  (uint32_t)percent * BL_LEVELS / 100u);

	/* Power enable follows light, stock power_gpio_vaild_level=1. */
	x1600_gpio_set_value(BL_POWER_PIN, percent ? 1 : 0);
}
