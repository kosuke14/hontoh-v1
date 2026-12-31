/*
 * Hontoh hardware abstraction / board profile table.
 *
 * All board-specific constants live in a hontoh_board_t selected at build time
 * with BOARD=<name> (see ../boards/<name>.c).  A new supported player only
 * needs a new board descriptor here plus its BSP setup; the kernel, runtime
 * compatibility layer and player UI stay untouched.
 */
#ifndef HONTOH_BOARD_H
#define HONTOH_BOARD_H

#include <stdbool.h>

typedef struct hontoh_board {
	const char *id;              /* build-time id, e.g. "tempotec_v1" */
	const char *display_name;    /* user-facing model name */
	const char *short_name;      /* slogan model code, e.g. V1 / R1 */
	const char *soc;             /* e.g. "Ingenic X1600" */
	const char *dac;             /* audio codec description */
	int screen_w;                /* native portrait panel width */
	int screen_h;                /* native portrait panel height */
	int padding;                 /* compact layout padding */
	int status_bar_h;
	int tile_radius;
	int screen_corner_radius;
	int header_button_size;
	int header_button_gap;
	int ui_scale;                /* 1 = 240-px compact layout, 2 = 480+ */
	bool touch_supported;
	bool bluetooth_supported;
	bool wifi_supported;
	bool usb_dac_supported;

	/* Device nodes used by the BSP. */
	const char *fb_path;
	const char *touch_event;     /* fallback evdev node */
	const char *touch_name_hint; /* substring matched in /proc/bus/input/devices */
	const char *backlight_brightness;
	const char *backlight_max;
	const char *blank_path;
	const char *power_state_path;
	const char *alsa_card;
	const char *sd_mount;
} hontoh_board_t;

const hontoh_board_t *hontoh_board_current(void);

/* Built-in descriptors (one translation unit is linked per build). */
extern const hontoh_board_t hontoh_board_v1;
extern const hontoh_board_t hontoh_board_hiby_r1;

#endif /* HONTOH_BOARD_H */
