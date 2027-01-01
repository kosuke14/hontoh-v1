/*
 * Hontoh RTOS - TempoTec V1 board bring-up (X1600E).
 *
 * Initialises the M1 hardware drivers in dependency order and reports each
 * result on the UART console.  All failures are non-fatal so the console and
 * scheduler stay usable for diagnostics.
 */
#include "hontoh/platform.h"
#include "hontoh/irq.h"
#include "hontoh/power.h"
#include "hontoh/led.h"
#include "hontoh/display.h"
#include "hontoh/backlight.h"
#include "hontoh/input.h"
#include "hontoh/audio.h"
#include "hontoh/sd.h"
#include "hontoh/fs.h"

#include <stdint.h>

void con_puts(const char *s);
void con_put_dec(uint64_t v);

static void report(const char *name, int rc, int ok_rc)
{
	con_puts("board: ");
	con_puts(name);
	con_puts(rc == ok_rc ? " OK\n" : " failed (");
	if (rc != ok_rc) {
		if (rc < 0) {
			con_puts("-");
			con_put_dec((uint64_t)(uint32_t)(-rc));
		} else {
			con_put_dec((uint64_t)(uint32_t)rc);
		}
		con_puts(")\n");
	}
}

void board_v1_init(void)
{
	int rc;
	struct hontoh_battery bat;
	struct hontoh_sdcard_info sd;

	x1600_intc_init();
	con_puts("board: TempoTec V1 (X1600E) bring-up\n");

	rc = hontoh_power_init();
	report("power", rc, 0);
	rc = hontoh_led_init();
	report("led", rc, 0);

	rc = x1600_display_init();
	report("display", rc, 0);
	if (rc == 0) {
		hontoh_backlight_set(60);
		con_puts("board: backlight 60%\n");
	}

	rc = x1600_touch_init();
	report("touch", rc, 0);
	rc = x1600_keys_init();
	report("keys", rc, 0);

	rc = x1600_audio_init();
	report("audio", rc, 0);

	rc = hontoh_fs_init();
	report("filesystem", rc, 0);
	if (rc == 0) {
		rc = x1600_sd_get_info(X1600_SD_TF, &sd);
		if (rc == 0) {
			con_puts("board: SD blocks=");
			con_put_dec(sd.capacity_blocks);
			con_puts(" name=");
			con_puts(sd.product_name);
			con_puts("\n");
		}
	}

	if (hontoh_power_battery_read(&bat) == 0) {
		con_puts("board: battery ");
		if (bat.percent >= 0)
			con_put_dec((uint64_t)bat.percent);
		else
			con_puts("?");
		con_puts("% ");
		con_put_dec(bat.voltage_mv);
		con_puts(" mV");
		if (bat.charging)
			con_puts(" charging");
		con_puts("\n");
	}
}
