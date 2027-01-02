#ifndef HONTOH_RTC_H
#define HONTOH_RTC_H

#include <stdint.h>

/* X1600E battery-backed RTC @ 0x10003000 (seconds since Unix epoch). */
int hontoh_rtc_init(void);
/* Returns 0 and a plausible epoch (>= 2020-01-01) when the RTC holds time. */
int hontoh_rtc_read(uint32_t *epoch);
int hontoh_rtc_write(uint32_t epoch);

#endif /* HONTOH_RTC_H */
