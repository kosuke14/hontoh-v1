#ifndef HONTOH_I2C_H
#define HONTOH_I2C_H

#include <stdint.h>
#include <stddef.h>

/*
 * X1600E I2C buses as wired on TempoTec V1:
 *   bus 0: hardware I2C0 @ 0x10050000, PB30 SCL / PB31 SDA (AXP2101, CW2015,
 *          SGM31324)
 *   bus 1: hardware I2C1 @ 0x10051000, PB19 SCL / PB20 SDA (CST8xx touch)
 *   bus 3: bit-banged GPIO I2C, PB02 SCL / PB03 SDA (CS4313x codec)
 */
#define X1600_I2C_BUS0 0
#define X1600_I2C_BUS1 1
#define X1600_I2C_BUS3 3

int x1600_i2c_init(int bus, uint32_t hz);
int x1600_i2c_transfer(int bus, uint8_t addr7,
		       const uint8_t *tx, size_t txlen,
		       uint8_t *rx, size_t rxlen);
int x1600_i2c_write(int bus, uint8_t addr7, const uint8_t *buf, size_t len);
int x1600_i2c_read(int bus, uint8_t addr7, uint8_t *buf, size_t len);
int x1600_i2c_write_reg(int bus, uint8_t addr7, uint8_t reg, uint8_t val);
int x1600_i2c_read_reg(int bus, uint8_t addr7, uint8_t reg, uint8_t *val);
int x1600_i2c_read_regs(int bus, uint8_t addr7, uint8_t reg,
			uint8_t *buf, size_t len);

#endif /* HONTOH_I2C_H */
