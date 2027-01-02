#ifndef HONTOH_WATCHDOG_H
#define HONTOH_WATCHDOG_H

#include <stdint.h>

/* TCU watchdog (WDT @ TCU base + 0x00, RTC-derived 46.875 kHz clock). */
void x1600_watchdog_start(uint32_t seconds);
void x1600_watchdog_ping(void);
void x1600_watchdog_stop(void);
void x1600_system_reset(void) __attribute__((noreturn));

#endif /* HONTOH_WATCHDOG_H */
