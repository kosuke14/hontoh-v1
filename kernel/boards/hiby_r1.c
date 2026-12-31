/*
 * HiBy R1 board profile - preparation for the R1 port.
 *
 * The R1 has the same 2:3 portrait aspect with a larger 320x480 panel and the
 * same class of Ingenic/RTOS-friendly hardware.  The UI already takes every
 * dimension from this descriptor (ui_scale = 2 selects the regular geometry);
 * the audio/input/storage paths below are placeholders until the R1 BSP port
 * is enabled (see docs/PORTING.md).  Nothing in the kernel or player hard-codes
 * the V1 any more, so enabling BOARD=hiby_r1 only needs those BSP paths
 * verified on hardware.
 */
#include "board.h"

const hontoh_board_t hontoh_board_hiby_r1 = {
	.id = "hiby_r1",
		.display_name = "HiBy R1",
	.short_name = "R1",
	.soc = "Ingenic X1600-class",
	.dac = "HiBy R1 DAC",
	.screen_w = 320,
	.screen_h = 480,
	.padding = 10,
	.status_bar_h = 30,
	.tile_radius = 14,
	.screen_corner_radius = 20,
	.header_button_size = 44,
	.header_button_gap = 6,
	.ui_scale = 2,
	.touch_supported = true,
	.bluetooth_supported = true,
	.wifi_supported = false,
	.usb_dac_supported = true,
	.fb_path = "/dev/fb0",
	.touch_event = "/dev/input/event1",
	.touch_name_hint = "touch",
	.backlight_brightness = "/sys/class/backlight/backlight/brightness",
	.backlight_max = "/sys/class/backlight/backlight/max_brightness",
	.blank_path = "/sys/class/graphics/fb0/blank",
	.power_state_path = "/sys/power/state",
	.alsa_card = "hw:0,0",
	.sd_mount = "/mnt/sd_0",
};
