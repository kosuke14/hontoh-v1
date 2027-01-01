#ifndef HONTOH_DRIVERS_CW2015_H
#define HONTOH_DRIVERS_CW2015_H

#include <stdint.h>

/*
 * CellWise CW2015 fuel gauge, I2C bus 0, 7-bit address 0x62
 * (rtos/src/drivers/cw2015.c).
 *
 * axp2101.c uses this gauge as the primary battery source: when
 * cw2015_read_percent() succeeds, its percent and voltage are reported.
 */

/* Probe and initialise (loads the V1 battery profile if the gauge does not
 * hold it).  Idempotent: 0 when the gauge answers, -1 when it does not. */
int cw2015_init(void);

/* 1 after a successful cw2015_init(), 0 otherwise. */
int cw2015_present(void);

/*
 * Battery level in percent (0..100) and voltage in mV.  Initialises on first
 * use.  0 on success, -1 when the gauge is absent or the reading is unusable.
 */
int cw2015_read_percent(int *pct, uint32_t *mv);

#endif /* HONTOH_DRIVERS_CW2015_H */
