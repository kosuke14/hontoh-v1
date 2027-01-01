/*
 * X1600E bit-banged I2C bus 3: PB02 = SCL, PB03 = SDA (stock
 * i2c_gpio_add.sh: bus_num=3 rate=200000 scl=PB02 sda=PB03).
 *
 * Open-drain signalling on the Ingenic UAE GPIO (see the stock pinctrl
 * driver, which writes PAT0 for gpio_set_value regardless of direction):
 * a pin is left in input mode (PAT1 = 1) for the whole bus life; driving
 * a line low clears PAT0 (the output latch actively pulls the pad to 0
 * even in input mode) and releasing it sets PAT0 (input, pulled up by
 * the board resistors).  PXPIN always shows the real pad level, so SCL
 * can be read back for clock stretching (i2c-algo-bit sclhi()).
 *
 * Timing mirrors i2c-algo-bit with half period = 1000000 / rate us, as
 * documented by the stock module; the caller caps the rate at 200 kHz.
 * All waits use the OST microsecond clock (x1600_ost_now_us).
 */
#include "hontoh/platform.h"
#include "x1600_regs.h"
#include "i2c_internal.h"

#define GPIO_PB02	X1600_GPIO_PB(2u)
#define GPIO_PB03	X1600_GPIO_PB(3u)

/* Clock-stretch / bus-stuck budget, i2c-algo-bit default (HZ / 10). */
#define I2C_GPIO_STRETCH_US	100000u
/* Minimum half period the OST clock (1 us resolution) can pace. */
#define I2C_GPIO_MIN_HALF_US	2u

static struct i2c_gpio_bus g_i2c_gpio3 = {
	.scl_pin = GPIO_PB02,
	.sda_pin = GPIO_PB03,
	.half_period_us = 5u,		/* stock rate=200000 */
	.stretch_timeout_us = I2C_GPIO_STRETCH_US,
};

struct i2c_gpio_bus *i2c_gpio_bus3(void)
{
	return &g_i2c_gpio3;
}

/* ---- open-drain primitives ------------------------------------------- */

static void gpio_od_release(uint32_t pin)
{
	/* PAT0 = 1: input mode, line floats high on the pull-ups. */
	x1600_gpio_set_value(pin, 1);
}

static void gpio_od_low(uint32_t pin)
{
	/* PAT0 = 0: output latch drives the pad low (open drain). */
	x1600_gpio_set_value(pin, 0);
}

static int gpio_od_read(uint32_t pin)
{
	return x1600_gpio_get_value(pin);
}

/* ---- time ------------------------------------------------------------ */

static void i2c_gpio_wait(uint32_t us)
{
	uint64_t target = x1600_ost_now_us() + us;

	while ((int64_t)(x1600_ost_now_us() - target) < 0)
		;
}

/* Raise SCL and wait out a slave holding it low (clock stretching).
 * 0 ok, I2C_ERR_TIMEOUT when SCL would not come up. */
static int sclhi(struct i2c_gpio_bus *bus)
{
	uint64_t start = x1600_ost_now_us();

	gpio_od_release(bus->scl_pin);
	while (gpio_od_read(bus->scl_pin) == 0) {
		if (x1600_ost_now_us() - start >= bus->stretch_timeout_us)
			return I2C_ERR_TIMEOUT;
	}
	i2c_gpio_wait(bus->half_period_us);
	return I2C_OK;
}

static void scllo(struct i2c_gpio_bus *bus)
{
	gpio_od_low(bus->scl_pin);
	i2c_gpio_wait(bus->half_period_us / 2u);
}

static void sdalo(struct i2c_gpio_bus *bus)
{
	gpio_od_low(bus->sda_pin);
	i2c_gpio_wait((bus->half_period_us + 1u) / 2u);
}

static void sdahi(struct i2c_gpio_bus *bus)
{
	gpio_od_release(bus->sda_pin);
	i2c_gpio_wait((bus->half_period_us + 1u) / 2u);
}

/* ---- protocol (i2c-algo-bit shapes) ----------------------------------- */

static void i2c_gpio_start(struct i2c_gpio_bus *bus)
{
	/* SCL and SDA high. */
	sdalo(bus);
	scllo(bus);
}

static void i2c_gpio_repstart(struct i2c_gpio_bus *bus)
{
	/* SCL is low. */
	sdahi(bus);
	(void)sclhi(bus);
	gpio_od_low(bus->sda_pin);
	i2c_gpio_wait(bus->half_period_us);
	scllo(bus);
}

static void i2c_gpio_stop(struct i2c_gpio_bus *bus)
{
	/* SCL is low. */
	sdalo(bus);
	(void)sclhi(bus);
	sdahi(bus);
	i2c_gpio_wait(bus->half_period_us);
}

/* Send one byte: 1 acked, 0 nak, I2C_ERR_TIMEOUT when SCL stuck. */
static int i2c_gpio_outb(struct i2c_gpio_bus *bus, uint8_t c)
{
	int i, ack;

	for (i = 7; i >= 0; i--) {
		if ((c >> i) & 1)
			sdahi(bus);
		else
			sdalo(bus);
		if (sclhi(bus) != I2C_OK)
			return I2C_ERR_TIMEOUT;
		scllo(bus);
	}
	sdahi(bus);
	if (sclhi(bus) != I2C_OK)
		return I2C_ERR_TIMEOUT;

	/* The slave pulls SDA low to acknowledge. */
	ack = (gpio_od_read(bus->sda_pin) == 0);

	scllo(bus);
	return ack;
}

/* Read one byte (acknowledge is the caller's job). */
static int i2c_gpio_inb(struct i2c_gpio_bus *bus, uint8_t *out)
{
	int i;
	uint8_t v = 0;

	sdahi(bus);
	for (i = 0; i < 8; i++) {
		if (sclhi(bus) != I2C_OK)
			return I2C_ERR_TIMEOUT;
		v = (uint8_t)(v << 1);
		if (gpio_od_read(bus->sda_pin))
			v |= 0x01u;
		scllo(bus);
		i2c_gpio_wait(i == 7 ? bus->half_period_us / 2u
				     : bus->half_period_us);
	}
	*out = v;
	return I2C_OK;
}

/* Ack (more bytes follow) or nak (last byte). */
static int i2c_gpio_ack(struct i2c_gpio_bus *bus, int ack)
{
	if (ack)
		gpio_od_low(bus->sda_pin);
	i2c_gpio_wait((bus->half_period_us + 1u) / 2u);
	if (sclhi(bus) != I2C_OK)
		return I2C_ERR_TIMEOUT;
	scllo(bus);
	return I2C_OK;
}

/* ---- bus-level API ---------------------------------------------------- */

int i2c_gpio_init(struct i2c_gpio_bus *bus, uint32_t hz)
{
	if (!bus)
		return I2C_ERR_PARAM;

	if (hz == 0u)
		hz = 200000u;
	if (hz > 200000u)		/* stock bus 3 limit */
		hz = 200000u;
	/* Stock mapping: half period = 1000000 / rate. */
	bus->half_period_us = 1000000u / hz;
	if (bus->half_period_us < I2C_GPIO_MIN_HALF_US)
		bus->half_period_us = I2C_GPIO_MIN_HALF_US;
	bus->stretch_timeout_us = I2C_GPIO_STRETCH_US;

	/* Both pins: GPIO input, no internal pull (board pull-ups), PAT0
	 * set so both lines start released. */
	x1600_gpio_set_func(bus->scl_pin, X1600_GPIO_INPUT, X1600_GPIO_PULL_NONE);
	x1600_gpio_set_func(bus->sda_pin, X1600_GPIO_INPUT, X1600_GPIO_PULL_NONE);
	x1600_gpio_set_value(bus->scl_pin, 1);
	x1600_gpio_set_value(bus->sda_pin, 1);
	return I2C_OK;
}

int i2c_gpio_transfer(struct i2c_gpio_bus *bus, uint8_t addr7,
		      const uint8_t *tx, size_t txlen,
		      uint8_t *rx, size_t rxlen)
{
	int ret = I2C_OK;
	int r;
	size_t i;

	if (!bus || addr7 > 0x7fu || (txlen && !tx) || (rxlen && !rx) ||
	    (!txlen && !rxlen))
		return I2C_ERR_PARAM;
	if (bus->in_use)
		return I2C_ERR_BUSY;
	bus->in_use = 1u;

	i2c_gpio_start(bus);

	if (txlen) {
		/* outb: 1 = acked, 0 = nak, <0 = SCL stuck */
		r = i2c_gpio_outb(bus, (uint8_t)(addr7 << 1));
		if (r != 1) {
			ret = (r == 0) ? I2C_ERR_NAK : r;
			goto out;
		}
		for (i = 0; i < txlen; i++) {
			r = i2c_gpio_outb(bus, tx[i]);
			if (r != 1) {
				ret = (r == 0) ? I2C_ERR_NAK : r;
				goto out;
			}
		}
	}

	if (rxlen) {
		if (txlen)
			i2c_gpio_repstart(bus);	/* repeated start */
		r = i2c_gpio_outb(bus, (uint8_t)((addr7 << 1) | 1u));
		if (r != 1) {
			ret = (r == 0) ? I2C_ERR_NAK : r;
			goto out;
		}
		for (i = 0; i < rxlen; i++) {
			r = i2c_gpio_inb(bus, &rx[i]);
			if (r != I2C_OK) {
				ret = r;
				goto out;
			}
			/* ack all but the last byte */
			r = i2c_gpio_ack(bus, (i + 1u) < rxlen);
			if (r != I2C_OK) {
				ret = r;
				goto out;
			}
		}
	}

out:
	i2c_gpio_stop(bus);
	bus->in_use = 0u;
	return ret;
}
