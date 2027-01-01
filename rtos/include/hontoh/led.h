#ifndef HONTOH_LED_H
#define HONTOH_LED_H

/*
 * Charger / status LED: SGMICRO SGM31324 RGB LED controller on I2C bus 0
 * (7-bit address 0x30) plus a white LED on GPIO PC01 (active high), as wired
 * on the TempoTec V1.  Implemented in rtos/src/drivers/sgm31324.c using the
 * register sequences the stock leds_sgm31324_add.ko is configured with by
 * /root/module_driver/leds_sgm31324_add.sh.
 */

enum hontoh_led_state {
	HONTOH_LED_OFF = 0,	/* everything dark (stock pattern 0) */
	HONTOH_LED_CHARGING,	/* breathing pattern while charging */
	HONTOH_LED_FULL,	/* steady light, charge finished */
	HONTOH_LED_BLINK,	/* blinking attention pattern */
};

/* Probe the controller (I2C bus 0) and drive the off pattern.  Idempotent:
 * returns 0 when the controller answers, -1 when it does not. */
int hontoh_led_init(void);

/* Select one of the semantic states above. */
int hontoh_led_set_state(enum hontoh_led_state state);

/*
 * Direct access to the stock pattern table: 0 is off, 1..11 are the register
 * sequences of the stock leds_sgm31324_add.sh in the order written there
 * (pattern 11 lights the white LED on PC01 instead of the RGB controller).
 */
int hontoh_led_set_pattern(int pattern);

#endif /* HONTOH_LED_H */
