#ifndef HONTOH_INPUT_H
#define HONTOH_INPUT_H

#include <stdint.h>

/* Linux KEY_* codes are used by the UI layer for hardware keys. */
#define HONTOH_KEY_POWER        116
#define HONTOH_KEY_PREVIOUS     165
#define HONTOH_KEY_PLAYPAUSE    164
#define HONTOH_KEY_NEXTSONG     163
#define HONTOH_KEY_VOLUMEUP     115
#define HONTOH_KEY_VOLUMEDOWN   114

struct hontoh_touch_event {
	uint16_t x;
	uint16_t y;
	uint8_t pressure;
	uint8_t down;
};

int x1600_touch_init(void);
/* returns 1 and fills ev when an event is ready, 0 when idle, <0 error */
int x1600_touch_poll(struct hontoh_touch_event *ev);

int x1600_keys_init(void);
/* returns 1 and fills key/released when a key transition is ready */
int x1600_key_poll(uint32_t *keycode, int *pressed);

#endif /* HONTOH_INPUT_H */
