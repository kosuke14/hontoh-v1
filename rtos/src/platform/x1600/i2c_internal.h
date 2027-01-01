/*
 * Shared internals of the X1600E I2C drivers (i2c.c / i2c_gpio.c).
 * Not installed: only the two bus back ends include this.
 */
#ifndef HONTOH_X1600_I2C_INTERNAL_H
#define HONTOH_X1600_I2C_INTERNAL_H

#include <stdint.h>
#include <stddef.h>

/* Error codes shared by both back ends (returned by x1600_i2c_*). */
#define I2C_OK			0
#define I2C_ERR_PARAM		(-1)	/* bad bus / address / length   */
#define I2C_ERR_TIMEOUT		(-2)	/* hw or bus stuck, timed out   */
#define I2C_ERR_NAK		(-3)	/* address or data not acked    */
#define I2C_ERR_BUSY		(-4)	/* transfer already in progress */
#define I2C_ERR_IO		(-5)	/* controller abort / bus error */

/*
 * Bit-banged GPIO bus (bus 3, PB02 SCL / PB03 SDA per stock
 * i2c_gpio_add.sh), implemented in i2c_gpio.c.
 *
 * half_period_us follows the stock module: udelay = 1000000 / rate, so
 * the stock rate=200000 line gives a 5 us half period.  200 kHz is the
 * supported maximum.
 */
struct i2c_gpio_bus {
	uint32_t scl_pin;
	uint32_t sda_pin;
	uint32_t half_period_us;	/* >= 2 us */
	uint32_t stretch_timeout_us;	/* clock stretching budget   */
	volatile uint8_t in_use;
};

int i2c_gpio_init(struct i2c_gpio_bus *bus, uint32_t hz);
int i2c_gpio_transfer(struct i2c_gpio_bus *bus, uint8_t addr7,
		      const uint8_t *tx, size_t txlen,
		      uint8_t *rx, size_t rxlen);

/* The bus 3 descriptor owned by i2c_gpio.c (PB02 SCL / PB03 SDA). */
struct i2c_gpio_bus *i2c_gpio_bus3(void);

#endif /* HONTOH_X1600_I2C_INTERNAL_H */
