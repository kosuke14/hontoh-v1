#ifndef HONTOH_BACKLIGHT_H
#define HONTOH_BACKLIGHT_H

#include <stdint.h>

/* PWM backlight on PC00, panel power enable PA22, ~10 kHz. */
int hontoh_backlight_init(void);
void hontoh_backlight_set(uint8_t percent);

#endif /* HONTOH_BACKLIGHT_H */
