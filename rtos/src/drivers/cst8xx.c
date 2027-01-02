/*
 * cst8xx -- Hynitron CST8xx capacitive touch panel of the TempoTec V1,
 * I2C bus 1, 7-bit address 0x15, reset GPIO PA17 (active low), interrupt
 * GPIO PA16, supply regulator "aldo2" (3.3 V), panel 240x320, one contact,
 * no swap/flip/exchange -- the stock /root/module_driver/cst8xx_touch.sh
 * parameters.
 *
 * Bare-metal poll port of compas kit/boards/r1/modules/cst8xx_touch (the
 * stock cst8xx_touch.ko is the same Hynitron "hyn_ts" driver).  The panel
 * frame is read over I2C from register 0x00: report flag, gesture, number
 * of contacts in bits 3..0, then 6 bytes per contact (event in bits 7..6
 * and X 11..8, X 7..0, ID in bits 7..4 and Y 11..8, Y 7..0, weight, area).
 * x1600_touch_poll() turns the frames into down/move/up transitions for
 * the single tracked contact.
 *
 * Differences against the kernel module, deliberate:
 *   - polling instead of the panel interrupt: PA16 is configured as input
 *     but no IRQ is taken (x1600_touch_poll reads the current frame; the
 *     panel keeps the frame registers current, and a down frame is read
 *     twice and only used when both reads agree, so a frame that changes
 *     mid-read is dropped);
 *   - with cst_max_touch_number=1 a frame reporting two contacts is
 *     tracked through its first contact (the kernel module drops the whole
 *     frame, which would also stall release reporting);
 *   - firmware: the stock module carries an embedded CST836U firmware image
 *     and flashes it into the panel at probe ("fw update start/end"); no
 *     firmware array is available in the compas sources, so this driver
 *     does not flash anything and relies on the firmware already present in
 *     the panel's flash (every stock boot leaves it programmed).  If a
 *     panel ever comes up blank, a firmware image must be added here.
 *
 * No Linux/POSIX dependency: only the freestanding headers, hontoh headers and
 * the OST microsecond clock for the reset/settle busy-waits.
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "hontoh/platform.h"
#include "hontoh/i2c.h"
#include "hontoh/input.h"
#include "hontoh/power.h"

#define TOUCH_BUS		X1600_I2C_BUS1
#define TOUCH_BUS_HZ		400000u
#define TOUCH_I2C_ADDR		0x15

#define HYN_REG_DATA		0x00	/* the touch frame */
#define HYN_REG_POWER_MODE	0xa5
#define HYN_REG_FW_VER		0xa6
#define HYN_REG_VENDOR_ID	0xa8
#define HYN_REG_CHIP_ID		0xaa

#define HYN_POWER_HIBERNATE	0x03

#define HYN_POINT_LEN		6
#define HYN_POINTS_OFF		3
#define HYN_MAX_ID		2	/* contact ids 0 and 1 are valid */

#define HYN_EVENT_UP		1	/* any other event: the contact is down */

#define TOUCH_X_MAX		240
#define TOUCH_Y_MAX		320

#define TOUCH_RESET_PIN		(0u * 32u + 17u)	/* PA17, active low */
#define TOUCH_IRQ_PIN		(0u * 32u + 16u)	/* PA16, unused */

/* Frame length for one tracked contact. */
#define TOUCH_BUF_LEN		(HYN_POINTS_OFF + HYN_POINT_LEN)

/* GPIO function codes (5-bit UAE codes of x1600_regs.h, duplicated so this
 * driver only depends on the hontoh headers). */
#define GPIO_FUNC_OUT0		0x0104u
#define GPIO_FUNC_OUT1		0x0105u
#define GPIO_FUNC_IN		0x0106u

static int touch_inited;
static uint8_t ic_id, fw_ver, vendor_id;
static int prev_down;
static uint16_t prev_x, prev_y;

static void touch_delay_ms(uint32_t ms)
{
	uint64_t end = x1600_ost_now_us() + (uint64_t)ms * 1000u;

	while (x1600_ost_now_us() < end)
		;
}

/* Pulses reset, then waits delay_ms for the panel to start (compas
 * hyn_reset_proc). */
static void touch_reset(int delay_ms_)
{
	x1600_gpio_set_value(TOUCH_RESET_PIN, 0);
	touch_delay_ms(20);
	x1600_gpio_set_value(TOUCH_RESET_PIN, 1);
	touch_delay_ms((uint32_t)delay_ms_);
}

static int touch_rd(uint8_t reg, uint8_t *val)
{
	return x1600_i2c_read_reg(TOUCH_BUS, TOUCH_I2C_ADDR, reg, val);
}

/* Chip ID, firmware version and vendor ID; retries like compas
 * hyn_get_ic_information, 0xff/0/0xff when the panel does not answer. */
static int touch_get_ic_info(void)
{
	uint8_t id[3] = { 0, 0, 0 };
	int i;

	for (i = 0; i < 5; i++) {
		if (touch_rd(HYN_REG_CHIP_ID, &id[0]) == 0 &&
		    touch_rd(HYN_REG_FW_VER, &id[1]) == 0 &&
		    touch_rd(HYN_REG_VENDOR_ID, &id[2]) == 0) {
			ic_id = id[0];
			fw_ver = id[1];
			vendor_id = id[2];
			return 0;
		}
		touch_delay_ms(200);
	}

	ic_id = 0xff;
	fw_ver = 0;
	vendor_id = 0xff;
	return -1;
}

int x1600_touch_init(void)
{
	if (touch_inited)
		return 0;
	touch_inited = 1;

	/* Panel supply: stock cst_regulator_name=aldo2.  hontoh_power_init()
	 * is idempotent and sets aldo2 to 3300 mV; here it is enabled.  A
	 * failure is not fatal: on a board without the PMIC the probe below
	 * reports the panel as absent. */
	if (hontoh_power_regulator_set_voltage("aldo2", 3300) != 0)
		x1600_uart_puts("cst8xx: aldo2 voltage not set (no PMIC?)\n");
	if (hontoh_power_regulator_enable("aldo2", 1) != 0)
		x1600_uart_puts("cst8xx: aldo2 not enabled (no PMIC?)\n");
	touch_delay_ms(5);

	if (x1600_i2c_init(TOUCH_BUS, TOUCH_BUS_HZ) != 0)
		return -1;

	/* Interrupt pin: input, unused in poll mode. */
	x1600_gpio_set_func(TOUCH_IRQ_PIN, GPIO_FUNC_IN, 0);
	/* Reset pin: output, released. */
	x1600_gpio_set_func(TOUCH_RESET_PIN, GPIO_FUNC_OUT1, 0);

	touch_reset(200);

	if (touch_get_ic_info() != 0) {
		x1600_uart_puts("cst8xx: touch panel not responding\n");
		return -1;
	}

	return 0;
}

/* Power the panel down for screen blank (compas hyn_ts_suspend); poll
 * returns errors until x1600_touch_init() runs again. */
void x1600_touch_suspend(void)
{
	uint8_t cmd = HYN_POWER_HIBERNATE;

	if (!touch_inited)
		return;
	x1600_i2c_write(TOUCH_BUS, TOUCH_I2C_ADDR, &cmd, 1);
	x1600_gpio_set_value(TOUCH_RESET_PIN, 0);
}

/* Read the 9-byte frame of the first contact.  Returns 0 on success. */
static int touch_read_frame(uint8_t *buf)
{
	return x1600_i2c_read_regs(TOUCH_BUS, TOUCH_I2C_ADDR, HYN_REG_DATA,
				   buf, TOUCH_BUF_LEN);
}

int x1600_touch_poll(struct hontoh_touch_event *ev)
{
	uint8_t buf[TOUCH_BUF_LEN];

	if (ev == NULL)
		return -1;
	if (!touch_inited)
		return -1;

	if (touch_read_frame(buf) != 0)
		return -1;

	{
		unsigned int num = buf[2] & 0x0f;
		const uint8_t *p = buf + HYN_POINTS_OFF;
		unsigned int event;
		uint16_t px, py;
		int down;
		uint8_t pressure;

		if (num == 0 || (p[2] >> 4) >= HYN_MAX_ID) {
			/* No (valid) contact: report the release once. */
			if (!prev_down)
				return 0;
			prev_down = 0;
			ev->x = prev_x;
			ev->y = prev_y;
			ev->pressure = 0;
			ev->down = 0;
			return 1;
		}

		/* One contact is tracked (stock cst_max_touch_number=1);
		 * frames with more are followed through their first
		 * contact. */
		event = p[0] >> 6;
		px = (uint16_t)(((p[0] & 0x0f) << 8) | p[1]);
		py = (uint16_t)(((p[2] & 0x0f) << 8) | p[3]);
		pressure = p[4] != 0 ? p[4] : 0x3f;
		down = (event != HYN_EVENT_UP);

		if (px >= TOUCH_X_MAX)
			px = TOUCH_X_MAX - 1;
		if (py >= TOUCH_Y_MAX)
			py = TOUCH_Y_MAX - 1;

		if (down) {
			/* A down/move frame may change under the read:
			 * take a second frame and require agreement. */
			uint8_t buf2[TOUCH_BUF_LEN];

			if (touch_read_frame(buf2) != 0)
				return -1;
			if ((buf2[2] & 0x0f) != num ||
			    buf2[HYN_POINTS_OFF] != p[0] ||
			    buf2[HYN_POINTS_OFF + 1] != p[1] ||
			    buf2[HYN_POINTS_OFF + 3] != p[3])
				return 0;
		}

		if (!down && !prev_down)
			return 0;

		if (down && prev_down && px == prev_x && py == prev_y)
			return 0;	/* unchanged contact: idle */

		prev_down = down;
		prev_x = px;
		prev_y = py;
		ev->x = px;
		ev->y = py;
		ev->pressure = down ? pressure : 0;
		ev->down = down ? 1 : 0;
		return 1;
	}
}
