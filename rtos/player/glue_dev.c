/*
 * Hontoh RTOS player glue - virtual /dev, /sys and /proc trees, the UART
 * console descriptors and the ioctl/fcntl surface.
 *
 * The player was written against a Linux board: it opens /dev/fb0, reads
 * the touch panel and the keys through /dev/input/event*, drives the
 * backlight, the LEDs, the battery and the panel blank through sysfs text
 * files, and expects descriptors 0/1/2 to be the console.  This file
 * synthesises exactly those nodes on top of the RTOS drivers (hontoh
 * headers) and the freestanding VFS; nothing is forwarded to Linux and
 * nothing here touches FatFs - paths never fall through (see vfs.c's weak
 * hontoh_dev_* hooks, which the foundation build leaves unset).
 *
 * Node inventory (see the table below):
 *   /dev/fb0                ST7789 240x320 RGB565 panel (x1600_display_*)
 *   /dev/input/event0       keys "md-gpio-keys"   (KEY_POWER, KEY_PREVIOUS)
 *   /dev/input/event1       touch "cst8xx"        (x1600_touch_poll)
 *   /dev/input/event2       keys "jz adc keyboard" (transport + volume keys)
 *   /dev/input/event3       keys "earpods_adc"     (wired remote, ADC)
 *   /dev/null, /dev/zero, /dev/urandom, /dev/random
 *   /dev/console, /dev/tty, /dev/tty0 and descriptors 0/1/2: UART console
 *   /dev/watchdog           API-only (no WDT driver on this platform yet)
 *   /dev/i2c-0              hardware I2C0 (AXP2101, CW2015, SGM31324)
 *   /dev/mmcblk0, /dev/mmcblk0p1   raw card reads (SD health / benchmark)
 *   /sys/class/backlight/backlight_pwm0/{brightness,max_brightness}
 *   /sys/class/graphics/fb0/blank
 *   /sys/power/state        (accepts "mem"; see the suspend note below)
 *   /sys/class/power_supply/{battery,usb,mp2731-charger}/...
 *   /sys/class/leds/{sgm31324-leds,red,blue}/...
 *   /sys/module/axp2101/parameters/{detected_soc_id,_valid}
 *   /proc/{meminfo,uptime,cpuinfo,stat,buddyinfo,mounts}
 *   /proc/self/{status,maps,cmdline,comm,oom_score_adj,task/...}
 *   /proc/sys/{kernel/{panic*,sched_rt_*},vm/drop_caches}
 *
 * Semantics that differ from Linux (all deliberate, none hidden):
 *   - Single framebuffer page.  The panel has one 150 KB RGB565 buffer;
 *     FBIOPAN_DISPLAY flushes the dirty region to the glass, and
 *     FBIOGET_FSCREENINFO reports smem_len = 150 KB, so the player's
 *     two-page page-flip path declines itself (it wants 300 KB) and runs
 *     on the plain fbdev driver.
 *   - mmap of /dev/fb0 exists as hontoh_dev_mmap() below, but the generic
 *     mmap() in glue_stat.c currently refuses fd-backed mappings; until
 *     that file consults this hook, both display drivers fall back to
 *     read/write (which this file implements).
 *   - FBIO_WAITFORVSYNC returns immediately after flushing (no panel
 *     vsync); the player's plausibility check then uses its fixed delay.
 *   - Writing "mem" to /sys/power/state records the request and returns:
 *     there is no suspend/resume path on this platform yet, so suspend is
 *     a no-op rather than a power-off.
 *   - /dev/ttyS* does not exist: the RTOS wires no second UART for the
 *     Bluetooth chip, so bluetooth.c fails its probe cleanly instead of
 *     talking AT commands into the debug console.
 *   - /dev/urandom is an OST-seeded LCG: good enough for session ids and
 *     salts, NOT cryptographic.
 *   - Keys are a single hardware source (x1600_key_poll) shared by two
 *     event nodes; a poll() implementation can ask hontoh_dev_input_ready()
 *     which of its fds have pending traffic.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <termios.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>

/* Compile-time device numbers (makedev() is not a constant expression). */
#define DEVNUM(maj, min)	((((dev_t)(maj)) << 8) | (dev_t)(min))
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/time.h>
#include <sys/klog.h>
#include <sys/prctl.h>
#include <dirent.h>
#include <termios.h>

#include <linux/fb.h>
#include <linux/input.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#include <linux/watchdog.h>
#include <linux/rtc.h>
#include <time.h>

#include "tron/tron.h"
#include "hontoh/fs.h"
#include "hontoh/platform.h"
#include "hontoh/display.h"
#include "hontoh/input.h"
#include "hontoh/backlight.h"
#include "hontoh/power.h"
#include "hontoh/led.h"
#include "hontoh/sd.h"
#include "hontoh/i2c.h"
#include "hontoh/rtc.h"
#include "hontoh/sound_switch.h"

/* Provided by rtos/src/drivers/cst8xx.c (panel touch power, unused here:
 * see the blank note below). */
void x1600_touch_suspend(void);

/*
 * IPC descriptors (pipes/eventfd, rtos/player/glue_ipc.c) live above the
 * VFS maximum at 4096.. and ride these same VFS hooks: the read/write/
 * close/fstat/lseek/fcntl entry points below delegate anything in that
 * range to the hontoh_ipc_* handlers, which answer 1 when the fd is
 * theirs.  Sockets (glue_net.c, 8192..) follow the same pattern once a
 * TCP/IP stack registers.
 */
extern int hontoh_ipc_read(int fd, void *buf, size_t count, ssize_t *out);
extern int hontoh_ipc_write(int fd, const void *buf, size_t count, ssize_t *out);
extern int hontoh_ipc_close(int fd, int *rc);
extern int hontoh_ipc_fstat(int fd, struct stat *st);
extern int hontoh_ipc_lseek(int fd, off_t offset, int whence, off_t *out);
extern int hontoh_ipc_fcntl(int fd, int cmd, long arg, long *out);

/* Linker-provided geometry (link.player.ld). */
extern char etext[];
extern char _heap_start[];
extern char _heap_end[];

/* ---- node kinds ----------------------------------------------------------- */

enum dev_kind {
	K_DIR = 0,	/* synthesized directory                    */
	K_TEXT,		/* sysfs/procfs text file (gen + applier)   */
	K_FB,		/* /dev/fb0                                 */
	K_INPUT,	/* /dev/input/eventN                        */
	K_CONSOLE,	/* /dev/console, /dev/tty, fds 0..2         */
	K_NULL,
	K_ZERO,
	K_URANDOM,
	K_I2C,
	K_MMC,		/* raw card block device (read-only)        */
	K_WATCHDOG,
	K_MEM,		/* /dev/mem: physical MMIO/RAM mapping      */
	K_RTC,		/* /dev/rtc0, /dev/rtc, /dev/misc/rtc       */
};

struct dev_node {
	const char *path;
	uint8_t kind;
	uint8_t writable;
	const char *text;				/* static K_TEXT   */
	char *(*gen)(char *buf, size_t cap);		/* dynamic K_TEXT  */
	int (*apply)(const char *data, size_t len);	/* writable K_TEXT */
	uint8_t aux;					/* K_INPUT device index, K_MMC partition flag */
	dev_t rdev;
};

/* ---- generated text --------------------------------------------------------- */

#define DEV_FB_BYTES (HONTOH_SCREEN_WIDTH * HONTOH_SCREEN_HEIGHT * 2u)	/* 150 KB */
#define DEV_FB_PAGES 2u
#define DEV_FB_PAGES_BYTES (DEV_FB_BYTES * DEV_FB_PAGES)

/* Two RGB565 pages for LVGL direct-mode double buffering; FBIOPAN_DISPLAY
 * streams the selected page to the panel. */
static uint8_t g_fb_pages[DEV_FB_PAGES_BYTES] __attribute__((aligned(16)));

static long g_max_brightness = 101;	/* stock pwm_backlight max_brightness  */
static long g_brightness_raw = 101;	/* last value written to the node      */
static long g_fb_blank;			/* last value of .../fb0/blank         */
static char g_power_state[16] = "on";	/* /sys/power/state                    */
static long g_led_pattern;		/* last pattern written to led_pattern */
static int g_earpods_enabled;		/* earpods_adc_sw: remote controls on */
/* PR_SET_NAME target, read back by /proc/self/comm (glue_platform.c). */
char g_comm[17] = "hontoh_player";
static int g_bl_ready, g_led_ready, g_disp_ready, g_i2c_ready;

static int text_to_long(const char *s, long *out)
{
	long v = 0;
	int neg = 0, any = 0;

	while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')
		s++;
	if (*s == '-' || *s == '+') {
		neg = (*s == '-');
		s++;
	}
	while (*s >= '0' && *s <= '9') {
		v = v * 10 + (*s - '0');
		any = 1;
		s++;
	}
	if (!any)
		return -1;
	*out = neg ? -v : v;
	return 0;
}

static int battery_read(struct hontoh_battery *b)
{
	if (hontoh_power_battery_read(b) != 0)
		return -1;
	return 0;
}

/* NULL return = the node answers EIO, as a dead sysfs attribute would. */
static char *gen_battery_capacity(char *buf, size_t cap)
{
	struct hontoh_battery b;

	if (battery_read(&b) != 0)
		return NULL;
	snprintf(buf, cap, "%d\n", b.percent);
	return buf;
}

static char *gen_battery_status(char *buf, size_t cap)
{
	struct hontoh_battery b;

	if (battery_read(&b) != 0)
		return NULL;
	if (b.charging)
		snprintf(buf, cap, "Charging\n");
	else if (b.usb_online)
		snprintf(buf, cap, "Not charging\n");
	else
		snprintf(buf, cap, "Discharging\n");
	return buf;
}

static char *gen_battery_voltage(char *buf, size_t cap)
{
	struct hontoh_battery b;

	if (battery_read(&b) != 0)
		return NULL;
	snprintf(buf, cap, "%u\n", (unsigned)b.voltage_mv * 1000u);	/* uV */
	return buf;
}

static char *gen_battery_current(char *buf, size_t cap)
{
	struct hontoh_battery b;

	if (battery_read(&b) != 0)
		return NULL;
	snprintf(buf, cap, "%d\n", b.current_ma * 1000);	/* uA, + = charging */
	return buf;
}

static char *gen_battery_temp(char *buf, size_t cap)
{
	struct hontoh_battery b;

	if (battery_read(&b) != 0)
		return NULL;
	snprintf(buf, cap, "%d\n", b.temp_c);
	return buf;
}

static char *gen_battery_present(char *buf, size_t cap)
{
	struct hontoh_battery b;

	if (battery_read(&b) != 0)
		return NULL;
	snprintf(buf, cap, "%d\n", b.present);
	return buf;
}

static char *gen_battery_uevent(char *buf, size_t cap)
{
	struct hontoh_battery b;
	const char *status;
	size_t n;

	if (battery_read(&b) != 0)
		return NULL;
	if (b.charging)
		status = "Charging";
	else if (b.usb_online)
		status = "Not charging";
	else
		status = "Discharging";
	n = (size_t)snprintf(buf, cap,
			     "POWER_SUPPLY_NAME=battery\n"
			     "POWER_SUPPLY_TYPE=Battery\n"
			     "POWER_SUPPLY_STATUS=%s\n"
			     "POWER_SUPPLY_PRESENT=%d\n"
			     "POWER_SUPPLY_CAPACITY=%d\n"
			     "POWER_SUPPLY_VOLTAGE_NOW=%u\n"
			     "POWER_SUPPLY_CURRENT_NOW=%d\n",
			     status, b.present, b.percent,
			     (unsigned)b.voltage_mv * 1000u, b.current_ma * 1000);
	return n < cap ? buf : NULL;
}

static char *gen_charger_online(char *buf, size_t cap)
{
	struct hontoh_battery b;

	if (battery_read(&b) != 0)
		return NULL;
	snprintf(buf, cap, "%d\n", b.usb_online);
	return buf;
}

static char *gen_charger_status(char *buf, size_t cap)
{
	struct hontoh_battery b;

	if (battery_read(&b) != 0)
		return NULL;
	snprintf(buf, cap, "%s\n", b.usb_online ? "Charging" : "Discharging");
	return buf;
}

static char *gen_brightness(char *buf, size_t cap)
{
	snprintf(buf, cap, "%ld\n", g_brightness_raw);
	return buf;
}

static int apply_brightness(const char *data, size_t len)
{
	long v;
	long pct;
	char tmp[24];
	size_t n = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;

	(void)data;
	memcpy(tmp, data, n);
	tmp[n] = '\0';
	if (text_to_long(tmp, &v) != 0)
		return -1;
	if (v < 0)
		v = 0;
	if (v > g_max_brightness)
		v = g_max_brightness;
	if (!g_bl_ready) {
		hontoh_backlight_init();
		g_bl_ready = 1;
	}
	g_brightness_raw = v;
	pct = (v * 100 + g_max_brightness / 2) / g_max_brightness;
	if (pct > 100)
		pct = 100;
	hontoh_backlight_set((uint8_t)pct);
	if (!g_fb_blank && v > 0)
		g_fb_blank = 0;
	return 0;
}

static char *gen_max_brightness(char *buf, size_t cap)
{
	snprintf(buf, cap, "%ld\n", g_max_brightness);
	return buf;
}

static void display_ensure(void)
{
	if (!g_disp_ready) {
		int rc = x1600_display_init();

		if (rc == 0) {
			g_disp_ready = 1;
		} else {
			/* Leave g_disp_ready clear so the next fb operation
			 * retries; do not silently latch a dead panel. */
			x1600_uart_puts("fb: display init failed\n");
		}
	}
}

/* Shared by the fb0/blank sysfs node and FBIOBLANK.  Only the backlight is
 * driven: x1600_touch_suspend() powers the touch panel down but the driver
 * has no resume path (x1600_touch_init() early-returns once inited), so
 * touching it here would kill input until the next boot. */
static void fb_blank_apply(long level)
{
	long pct;

	if (!g_bl_ready) {
		hontoh_backlight_init();
		g_bl_ready = 1;
	}
	if (level == 0) {
		g_fb_blank = 0;
		pct = (g_brightness_raw * 100 + g_max_brightness / 2) / g_max_brightness;
		if (pct > 100)
			pct = 100;
		hontoh_backlight_set((uint8_t)pct);
	} else {
		g_fb_blank = level;
		hontoh_backlight_set(0);
	}
}

static char *gen_blank(char *buf, size_t cap)
{
	snprintf(buf, cap, "%ld\n", g_fb_blank);
	return buf;
}

static int apply_blank(const char *data, size_t len)
{
	long v;
	char tmp[24];
	size_t n = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;

	(void)data;
	memcpy(tmp, data, n);
	tmp[n] = '\0';
	if (text_to_long(tmp, &v) != 0)
		return -1;
	fb_blank_apply(v);
	return 0;
}

static char *gen_power_state(char *buf, size_t cap)
{
	snprintf(buf, cap, "%s\n", g_power_state);
	return buf;
}

/*
 * Accepted, recorded, and answered with a console note: suspend would
 * require a platform power path this port does not have yet.  Returning
 * success keeps the player's suspend bookkeeping honest (it believes the
 * machine slept for 0 s and resumes its timers normally).
 */
static int apply_power_state(const char *data, size_t len)
{
	char tmp[16];
	size_t n = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;
	size_t i;

	(void)data;
	memcpy(tmp, data, n);
	tmp[n] = '\0';
	for (i = 0; i < n; i++) {
		if (tmp[i] == '\n' || tmp[i] == '\r' || tmp[i] == ' ') {
			tmp[i] = '\0';
			break;
		}
	}
	if (!tmp[0])
		return -1;
	snprintf(g_power_state, sizeof(g_power_state), "%s", tmp);
	if (strcmp(g_power_state, "on") != 0)
		x1600_uart_puts("dev: /sys/power/state: suspend requested but not "
				"implemented; continuing\n");
	return 0;
}

static void led_ensure(void)
{
	if (!g_led_ready) {
		hontoh_led_init();
		g_led_ready = 1;
	}
}

static char *gen_led_pattern(char *buf, size_t cap)
{
	snprintf(buf, cap, "%ld\n", g_led_pattern);
	return buf;
}

/* Patterns 0..11 map 1:1 onto hontoh_led_set_pattern().  12..14 are the
 * user-added stock patterns (transfer / podcast / Bluetooth receiver); the
 * controller driver knows no such patterns, so the closest semantic state
 * stands in. */
static int apply_led_pattern(const char *data, size_t len)
{
	long v;
	char tmp[16];
	size_t n = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;

	(void)data;
	memcpy(tmp, data, n);
	tmp[n] = '\0';
	if (text_to_long(tmp, &v) != 0)
		return -1;
	led_ensure();
	g_led_pattern = v;
	if (v >= 0 && v <= 11)
		hontoh_led_set_pattern((int)v);
	else if (v == 12)
		hontoh_led_set_pattern(11);	/* white (transfer) */
	else if (v == 13)
		hontoh_led_set_state(HONTOH_LED_BLINK);
	else if (v == 14)
		hontoh_led_set_state(HONTOH_LED_FULL);
	else
		hontoh_led_set_state(HONTOH_LED_OFF);
	return 0;
}

static char *gen_red_brightness(char *buf, size_t cap)
{
	snprintf(buf, cap, "%d\n", g_led_pattern == 6 ? 255 : 0);
	return buf;
}

/* The "red" LED is the charge indicator pattern of the RGB controller. */
static int apply_red_brightness(const char *data, size_t len)
{
	long v;
	char tmp[16];
	size_t n = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;

	(void)data;
	memcpy(tmp, data, n);
	tmp[n] = '\0';
	if (text_to_long(tmp, &v) != 0)
		return -1;
	led_ensure();
	g_led_pattern = v > 0 ? 6 : 5;	/* 6 = charging red, 5 = off */
	hontoh_led_set_pattern(v > 0 ? 6 : 5);
	return 0;
}

static char *gen_blue_brightness(char *buf, size_t cap)
{
	snprintf(buf, cap, "%d\n", g_led_pattern == 11 ? 50 : 0);
	return buf;
}

/* The "blue" LED is the white PC01 LED (pattern 11 in the stock table). */
static int apply_blue_brightness(const char *data, size_t len)
{
	long v;
	char tmp[16];
	size_t n = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;

	(void)data;
	memcpy(tmp, data, n);
	tmp[n] = '\0';
	if (text_to_long(tmp, &v) != 0)
		return -1;
	led_ensure();
	g_led_pattern = v > 0 ? 11 : 0;
	hontoh_led_set_pattern(v > 0 ? 11 : 0);
	return 0;
}

static int apply_ignore(const char *data, size_t len)
{
	(void)data;
	(void)len;
	return 0;		/* accepted, nothing to actuate */
}

static char *gen_meminfo(char *buf, size_t cap)
{
	unsigned long kb = (unsigned long)(_heap_end - _heap_start) / 1024u;

	snprintf(buf, cap,
		 "MemTotal:     %lu kB\n"
		 "MemFree:      %lu kB\n"
		 "MemAvailable: %lu kB\n"
		 "Buffers:         0 kB\n"
		 "Cached:          0 kB\n"
		 "Dirty:           0 kB\n"
		 "Writeback:       0 kB\n",
		 kb, kb, kb);
	return buf;
}

static char *gen_uptime(char *buf, size_t cap)
{
	uint64_t us = x1600_ost_now_us();

	snprintf(buf, cap, "%llu.%02llu 0.00\n",
		 (unsigned long long)(us / 1000000u),
		 (unsigned long long)((us / 10000u) % 100u));
	return buf;
}

static char *gen_cpuinfo(char *buf, size_t cap)
{
	snprintf(buf, cap,
		 "processor\t\t: 0\n"
		 "cpu model\t\t: Ingenic X1600E (MIPS32r2)\n"
		 "BogoMIPS\t\t: 1200.00\n"
		 "hardware\t\t: TempoTec V1 (Hontoh RTOS)\n");
	return buf;
}

/* The "cpu" line with idle == total: a constant 0 % busy reading.  There is
 * no scheduler tick accounting to draw real numbers from. */
static char *gen_proc_stat(char *buf, size_t cap)
{
	unsigned long long ticks = (unsigned long long)(x1600_ost_now_us() / 10000u);

	snprintf(buf, cap,
		 "cpu  %llu %llu %llu %llu 0 0 0 0 0 0\n"
		 "cpu0 %llu %llu %llu %llu 0 0 0 0 0 0\n"
		 "intr 0\n"
		 "ctxt 0\n"
		 "btime 1798761601\n"
		 "processes 1\n"
		 "procs_running 1\n"
		 "procs_blocked 0\n",
		 ticks, ticks, ticks, ticks, ticks, ticks, ticks, ticks);
	return buf;
}

static char *gen_buddyinfo(char *buf, size_t cap)
{
	snprintf(buf, cap,
		 "Node 0, zone   DMA    0 0 0 0 0 0 0 0 0 0 0\n");
	return buf;
}

static char *gen_mounts(char *buf, size_t cap)
{
	if (!hontoh_fs_is_mounted())
		return NULL;	/* no card: no mount line, like a dead mount */
	snprintf(buf, cap,
		 "/dev/mmcblk0p1 /mnt/sd_0 vfat rw,relatime,fmask=0022,dmask=0022,utf8 0 0\n");
	return buf;
}

static char *gen_self_status(char *buf, size_t cap)
{
	unsigned long kb = (unsigned long)(_heap_end - _heap_start) / 1024u;

	snprintf(buf, cap,
		 "Name:\t%s\n"
		 "State:\tR (running)\n"
		 "Tgid:\t1\n"
		 "Pid:\t1\n"
		 "PPid:\t0\n"
		 "Uid:\t0\t0\t0\t0\n"
		 "Gid:\t0\t0\t0\t0\n"
		 "VmSize:\t%lu kB\n"
		 "VmLck:\t   0 kB\n"
		 "VmRSS:\t%lu kB\n"
		 "Threads:\t1\n",
		 g_comm, kb, kb);
	return buf;
}

/* Real image geometry; consumed for logs (and, with the glue mmap gap
 * closed, would be safe to mlock: these ranges are real). */
static char *gen_self_maps(char *buf, size_t cap)
{
	unsigned long img = (unsigned long)0x80F00000u;
	unsigned long et = (unsigned long)etext;
	unsigned long end = (unsigned long)_heap_start;
	unsigned long heap_end = (unsigned long)_heap_end;

	snprintf(buf, cap,
		 "%08lx-%08lx r-xp 00000000 00:00 0  /hontoh-player\n"
		 "%08lx-%08lx r--p %08lx 00:00 0  /hontoh-player\n"
		 "%08lx-%08lx rw-p 00000000 00:00 0  [heap]\n",
		 img, et, et, end, et - img, end, heap_end);
	return buf;
}

static char *gen_self_cmdline(char *buf, size_t cap)
{
	snprintf(buf, cap, "/usr/bin/hontoh_player");
	return buf;
}

static char *gen_self_comm(char *buf, size_t cap)
{
	snprintf(buf, cap, "%s\n", g_comm);
	return buf;
}

static int apply_oom_score_adj(const char *data, size_t len)
{
	(void)data;
	(void)len;
	return 0;	/* single process, nothing to prioritise */
}

static char *gen_oom_score_adj(char *buf, size_t cap)
{
	snprintf(buf, cap, "-1000\n");
	return buf;
}

static char *gen_task_comm(char *buf, size_t cap)
{
	return gen_self_comm(buf, cap);
}

static char *gen_task_stat(char *buf, size_t cap)
{
	snprintf(buf, cap,
		 "1 (%s) R 1 1 0 0 -1 0 0 0 0 0 0 0 0 0 0 0 1 0 0 0 0 0 0 0 0 0 0 0 0\n",
		 g_comm);
	return buf;
}

static char *gen_task_wchan(char *buf, size_t cap)
{
	snprintf(buf, cap, "0\n");
	return buf;
}

static char *gen_sched_rt_period(char *buf, size_t cap)
{
	snprintf(buf, cap, "1000000\n");
	return buf;
}

static char *gen_sched_rt_runtime(char *buf, size_t cap)
{
	snprintf(buf, cap, "950000\n");
	return buf;
}

static char *gen_panic(char *buf, size_t cap)
{
	snprintf(buf, cap, "0\n");
	return buf;
}

static char *gen_soc_id(char *buf, size_t cap)
{
	snprintf(buf, cap, "0x0A00\n");
	return buf;
}

static char *gen_soc_valid(char *buf, size_t cap)
{
	snprintf(buf, cap, "1\n");
	return buf;
}

static char *gen_headset_state(char *buf, size_t cap)
{
	int hp = 0, lo = 0;

	if (x1600_sound_detect(&hp, &lo) != 0)
		return NULL;
	/* V1 switch encoding: 1 while both sockets are empty, 0 when plugged
	 * (see alsa-controls.c headphone_jack_state_raw / sysinfo model). */
	snprintf(buf, cap, "%d\n", hp);
	return buf;
}

static char *gen_earpods_sw(char *buf, size_t cap)
{
	snprintf(buf, cap, "%d\n", g_earpods_enabled);
	return buf;
}

static int apply_earpods_sw(const char *data, size_t len)
{
	g_earpods_enabled = (len >= 2 && data[0] == 'o' && data[1] == 'n');
	return 0;
}

/* ---- node table (paths exact after light normalization) ------------------- */

static const struct dev_node g_nodes[] = {
	/* devices */
	{ "/dev/fb0", K_FB, 1, NULL, NULL, NULL, 0, DEVNUM(29, 0) },
	{ "/dev/input/event0", K_INPUT, 0, NULL, NULL, NULL, 0, DEVNUM(13, 64) },
	{ "/dev/input/event1", K_INPUT, 0, NULL, NULL, NULL, 1, DEVNUM(13, 65) },
	{ "/dev/input/event2", K_INPUT, 0, NULL, NULL, NULL, 2, DEVNUM(13, 66) },
	{ "/dev/input/event3", K_INPUT, 0, NULL, NULL, NULL, 3, DEVNUM(13, 67) },
	{ "/dev/console", K_CONSOLE, 1, NULL, NULL, NULL, 0, DEVNUM(4, 64) },
	{ "/dev/tty", K_CONSOLE, 1, NULL, NULL, NULL, 0, DEVNUM(4, 0) },
	{ "/dev/tty0", K_CONSOLE, 1, NULL, NULL, NULL, 0, DEVNUM(4, 0) },
	{ "/dev/null", K_NULL, 1, NULL, NULL, NULL, 0, DEVNUM(1, 3) },
	{ "/dev/zero", K_ZERO, 1, NULL, NULL, NULL, 0, DEVNUM(1, 5) },
	{ "/dev/urandom", K_URANDOM, 0, NULL, NULL, NULL, 0, DEVNUM(1, 8) },
	{ "/dev/random", K_URANDOM, 0, NULL, NULL, NULL, 0, DEVNUM(1, 8) },
	{ "/dev/watchdog", K_WATCHDOG, 1, NULL, NULL, NULL, 0, DEVNUM(10, 130) },
	{ "/dev/mem", K_MEM, 1, NULL, NULL, NULL, 0, DEVNUM(1, 1) },
	{ "/dev/rtc0", K_RTC, 1, NULL, NULL, NULL, 0, DEVNUM(254, 0) },
	{ "/dev/rtc", K_RTC, 1, NULL, NULL, NULL, 0, DEVNUM(10, 135) },
	{ "/dev/misc/rtc", K_RTC, 1, NULL, NULL, NULL, 0, DEVNUM(10, 135) },
	{ "/dev/i2c-0", K_I2C, 1, NULL, NULL, NULL, 0, DEVNUM(89, 0) },
	{ "/dev/mmcblk0", K_MMC, 0, NULL, NULL, NULL, 0, DEVNUM(179, 0) },
	{ "/dev/mmcblk0p1", K_MMC, 0, NULL, NULL, NULL, 1, DEVNUM(179, 1) },

	/* sysfs */
	{ "/sys/class/backlight/backlight_pwm0/brightness", K_TEXT, 1, NULL,
	  gen_brightness, apply_brightness, 0, 0 },
	{ "/sys/class/backlight/backlight_pwm0/max_brightness", K_TEXT, 0, NULL,
	  gen_max_brightness, NULL, 0, 0 },
	{ "/sys/class/graphics/fb0/blank", K_TEXT, 1, NULL,
	  gen_blank, apply_blank, 0, 0 },
	{ "/sys/power/state", K_TEXT, 1, NULL,
	  gen_power_state, apply_power_state, 0, 0 },

	{ "/sys/class/power_supply/battery/type", K_TEXT, 0, "Battery\n", NULL, NULL, 0, 0 },
	{ "/sys/class/power_supply/battery/capacity", K_TEXT, 0, NULL,
	  gen_battery_capacity, NULL, 0, 0 },
	{ "/sys/class/power_supply/battery/status", K_TEXT, 0, NULL,
	  gen_battery_status, NULL, 0, 0 },
	{ "/sys/class/power_supply/battery/voltage_now", K_TEXT, 0, NULL,
	  gen_battery_voltage, NULL, 0, 0 },
	{ "/sys/class/power_supply/battery/current_now", K_TEXT, 0, NULL,
	  gen_battery_current, NULL, 0, 0 },
	{ "/sys/class/power_supply/battery/temp", K_TEXT, 0, NULL,
	  gen_battery_temp, NULL, 0, 0 },
	{ "/sys/class/power_supply/battery/present", K_TEXT, 0, NULL,
	  gen_battery_present, NULL, 0, 0 },
	{ "/sys/class/power_supply/battery/uevent", K_TEXT, 0, NULL,
	  gen_battery_uevent, NULL, 0, 0 },
	{ "/sys/class/power_supply/usb/type", K_TEXT, 0, "Mains\n", NULL, NULL, 0, 0 },
	{ "/sys/class/power_supply/usb/online", K_TEXT, 0, NULL,
	  gen_charger_online, NULL, 0, 0 },
	{ "/sys/class/power_supply/usb/status", K_TEXT, 0, NULL,
	  gen_charger_status, NULL, 0, 0 },
	{ "/sys/class/power_supply/mp2731-charger/type", K_TEXT, 0, "Mains\n", NULL, NULL, 0, 0 },
	{ "/sys/class/power_supply/mp2731-charger/online", K_TEXT, 0, NULL,
	  gen_charger_online, NULL, 0, 0 },
	{ "/sys/class/power_supply/mp2731-charger/status", K_TEXT, 0, NULL,
	  gen_charger_status, NULL, 0, 0 },
	{ "/sys/class/power_supply/mp2731-charger/step_charging_enabled", K_TEXT, 1,
	  "1\n", NULL, apply_ignore, 0, 0 },

	{ "/sys/class/switch/headset/state", K_TEXT, 0, NULL,
	  gen_headset_state, NULL, 0, 0 },
	{ "/sys/devices/platform/earpods_adc/earpods_adc/earpods_adc_sw", K_TEXT, 1,
	  NULL, gen_earpods_sw, apply_earpods_sw, 0, 0 },

	{ "/sys/class/leds/sgm31324-leds/led_pattern", K_TEXT, 1, NULL,
	  gen_led_pattern, apply_led_pattern, 0, 0 },
	{ "/sys/class/leds/red/trigger", K_TEXT, 1, "none\n", NULL, apply_ignore, 0, 0 },
	{ "/sys/class/leds/red/brightness", K_TEXT, 1, NULL,
	  gen_red_brightness, apply_red_brightness, 0, 0 },
	{ "/sys/class/leds/blue/brightness", K_TEXT, 1, NULL,
	  gen_blue_brightness, apply_blue_brightness, 0, 0 },
	{ "/sys/class/leds/blue/max_brightness", K_TEXT, 0, "100\n", NULL, NULL, 0, 0 },

	{ "/sys/module/axp2101/parameters/detected_soc_id", K_TEXT, 0, NULL,
	  gen_soc_id, NULL, 0, 0 },
	{ "/sys/module/axp2101/parameters/_valid", K_TEXT, 0, NULL,
	  gen_soc_valid, NULL, 0, 0 },

	/* procfs */
	{ "/proc/meminfo", K_TEXT, 0, NULL, gen_meminfo, NULL, 0, 0 },
	{ "/proc/uptime", K_TEXT, 0, NULL, gen_uptime, NULL, 0, 0 },
	{ "/proc/cpuinfo", K_TEXT, 0, NULL, gen_cpuinfo, NULL, 0, 0 },
	{ "/proc/stat", K_TEXT, 0, NULL, gen_proc_stat, NULL, 0, 0 },
	{ "/proc/buddyinfo", K_TEXT, 0, NULL, gen_buddyinfo, NULL, 0, 0 },
	{ "/proc/mounts", K_TEXT, 0, NULL, gen_mounts, NULL, 0, 0 },
	{ "/proc/self/status", K_TEXT, 0, NULL, gen_self_status, NULL, 0, 0 },
	{ "/proc/self/maps", K_TEXT, 0, NULL, gen_self_maps, NULL, 0, 0 },
	{ "/proc/self/cmdline", K_TEXT, 0, NULL, gen_self_cmdline, NULL, 0, 0 },
	{ "/proc/self/comm", K_TEXT, 1, NULL, gen_self_comm, NULL, 0, 0 },
	{ "/proc/self/oom_score_adj", K_TEXT, 1, NULL,
	  gen_oom_score_adj, apply_oom_score_adj, 0, 0 },
	{ "/proc/self/task/#/comm", K_TEXT, 0, NULL, gen_task_comm, NULL, 0, 0 },
	{ "/proc/self/task/#/stat", K_TEXT, 0, NULL, gen_task_stat, NULL, 0, 0 },
	{ "/proc/self/task/#/wchan", K_TEXT, 0, NULL, gen_task_wchan, NULL, 0, 0 },
	{ "/proc/sys/kernel/panic_on_oops", K_TEXT, 1, "1\n", NULL, apply_ignore, 0, 0 },
	{ "/proc/sys/kernel/panic", K_TEXT, 1, NULL, gen_panic, apply_ignore, 0, 0 },
	{ "/proc/sys/kernel/sched_rt_period_us", K_TEXT, 1, NULL,
	  gen_sched_rt_period, apply_ignore, 0, 0 },
	{ "/proc/sys/kernel/sched_rt_runtime_us", K_TEXT, 1, NULL,
	  gen_sched_rt_runtime, apply_ignore, 0, 0 },
	{ "/proc/sys/vm/drop_caches", K_TEXT, 1, "0\n", NULL, apply_ignore, 0, 0 },
};

/* Directories with fixed children (readdir lists direct children of the
 * table plus the special cases handled in dev_dir_next). */
static const char *const g_dir_children[] = {
	"/dev", "console\0tty\0tty0\0fb0\0null\0zero\0urandom\0random\0"
		"watchdog\0i2c-0\0mmcblk0\0mmcblk0p1\0input",
	"/dev/input", "event0\0event1\0event2\0event3",
	"/proc", "meminfo\0uptime\0cpuinfo\0stat\0buddyinfo\0mounts\0self\0sys",
	"/proc/self", "status\0maps\0cmdline\0comm\0oom_score_adj\0task",
	"/proc/self/task/#", "comm\0stat\0wchan",
	"/proc/sys", "kernel\0vm",
	"/proc/sys/kernel", "panic_on_oops\0panic\0sched_rt_period_us\0sched_rt_runtime_us",
	"/proc/sys/vm", "drop_caches",
	"/sys", "class\0module\0power\0devices",
	"/sys/devices", "platform",
	"/sys/devices/platform", "earpods_adc",
	"/sys/devices/platform/earpods_adc", "earpods_adc",
	"/sys/devices/platform/earpods_adc/earpods_adc", "earpods_adc_sw",
	"/sys/class", "backlight\0graphics\0leds\0power_supply\0switch",
	"/sys/class/switch", "headset",
	"/sys/class/switch/headset", "state",
	"/sys/class/backlight", "backlight_pwm0",
	"/sys/class/backlight/backlight_pwm0", "brightness\0max_brightness",
	"/sys/class/graphics", "fb0",
	"/sys/class/graphics/fb0", "blank",
	"/sys/class/leds", "sgm31324-leds\0red\0blue",
	"/sys/class/leds/sgm31324-leds", "led_pattern",
	"/sys/class/leds/red", "trigger\0brightness",
	"/sys/class/leds/blue", "brightness\0max_brightness",
	"/sys/class/power_supply", "battery\0usb\0mp2731-charger",
	"/sys/class/power_supply/battery",
	"type\0capacity\0status\0voltage_now\0current_now\0temp\0present\0uevent",
	"/sys/class/power_supply/usb", "type\0online\0status",
	"/sys/class/power_supply/mp2731-charger",
	"type\0online\0status\0step_charging_enabled",
	"/sys/module", "axp2101",
	"/sys/module/axp2101", "parameters",
	"/sys/module/axp2101/parameters", "detected_soc_id\0_valid",
	"/sys/power", "state",
};

#define DEV_TASK_DIR "/proc/self/task/#"

/* Rewrite /proc/self/task/<tid>/... onto the canonical '#' path so the
 * fixed table can serve the one task this RTOS runs.  Any numeric tid is
 * accepted (callers iterate the one synthesized entry). */
static void dev_canonicalize(char *out, size_t cap, const char *in)
{
	const char *slash;

	if (strncmp(in, "/proc/self/task/", 16) == 0) {
		if (!strchr(in + 16, '/')) {
			snprintf(out, cap, DEV_TASK_DIR);	/* the task dir */
			return;
		}
		slash = strchr(in + 16, '/');
		snprintf(out, cap, DEV_TASK_DIR "%s", slash);
		return;
	}
	if (strcmp(in, "/proc/self/task") == 0) {
		snprintf(out, cap, DEV_TASK_DIR);
		return;
	}
	snprintf(out, cap, "%s", in);
}

/* Collapse duplicate slashes and strip a trailing slash.  ".." is not
 * handled: device paths are always written literally by the player.  A
 * path made only of slashes stays "/" so it falls through to FatFs. */
static void dev_norm(char *out, size_t cap, const char *in)
{
	size_t o = 0;
	const char *p = in;

	if (!p)
		goto empty;
	while (*p == '/')
		p++;
	while (*p) {
		if (o + 1 >= cap)
			break;
		if (p[0] == '/' && p[1] == '/') {
			p++;
			continue;
		}
		out[o++] = *p++;
	}
	while (o > 0 && out[o - 1] == '/')
		o--;
	if (o == 0 && cap > 1)
		out[o++] = '/';
empty:
	out[o] = '\0';
}

/* ---- device descriptors ------------------------------------------------------ */

#define DEV_FD_BASE 64
#define DEV_FD_MAX 24
#define DEV_DIR_MAX 8

struct dev_fd {
	uint8_t used;
	uint8_t kind;
	uint8_t readable;
	uint8_t writable;
	uint8_t nonblock;
	const struct dev_node *node;
	int64_t pos;			/* byte offset for seekable kinds   */
	char dirpath[64];		/* K_DIR: opened directory path     */
	/* K_TEXT: generated snapshot + write accumulator */
	uint8_t rvalid;
	uint16_t rlen, rpos;
	char rbuf[384];
	uint16_t wlen;
	char wbuf[64];
	/* per-kind state */
	int i2c_addr;			/* K_I2C                            */
	int wdt_timeout;		/* K_WATCHDOG                       */
};

struct dev_dir {
	uint32_t magic;
	uint8_t used;
	uint8_t is_task_root;		/* listing the pseudo task dir      */
	char path[96];
	int idx;			/* scan position                    */
	struct dirent ent;		/* stable storage returned by readdir */
};

#define DEV_DIR_MAGIC 0x44565344u	/* "DSVD" - distinct from VFS "FSVD" */

static struct dev_fd g_devfd[DEV_FD_MAX];
static struct dev_dir g_devdir[DEV_DIR_MAX];

/* dup2() target for fds 0/1/2 (see hontoh_dev_dup2); -1 = console. */
static int g_redirect[3] = {-1, -1, -1};

/* fb dirty-region tracking (pwrite path; direct memory writes bypass it) */
static struct { int x1, y1, x2, y2; int empty; } g_fb_dirty = { 0, 0, -1, -1, 1 };

static void fb_dirty_add(size_t start, size_t end)
{
	int row1, row2, col1, col2;

	if (end > DEV_FB_BYTES)
		end = DEV_FB_BYTES;
	if (start >= end)
		return;
	row1 = (int)(start / 480u);
	row2 = (int)((end - 1) / 480u);
	col1 = (int)((start % 480u) / 2u);
	col2 = (int)(((end - 1) % 480u) / 2u);
	if (g_fb_dirty.empty) {
		g_fb_dirty.x1 = col1;
		g_fb_dirty.y1 = row1;
		g_fb_dirty.empty = 0;
	} else {
		if (col1 < g_fb_dirty.x1)
			g_fb_dirty.x1 = col1;
		if (row1 < g_fb_dirty.y1)
			g_fb_dirty.y1 = row1;
	}
	if (col2 > g_fb_dirty.x2)
		g_fb_dirty.x2 = col2;
	if (row2 > g_fb_dirty.y2)
		g_fb_dirty.y2 = row2;
}

/* ---- pseudo random (documented: not cryptographic) ------------------------ */

static uint64_t g_rng;
static uint8_t g_rng_ready;

static uint8_t rng_byte(void)
{
	if (!g_rng_ready) {
		g_rng = x1600_ost_now_us() ^ 0x9E3779B97F4A7C15ULL;
		if (!g_rng)
			g_rng = 1;
		g_rng_ready = 1;
	}
	g_rng ^= x1600_ost_now_us() >> 3;
	g_rng = g_rng * 6364136223846793005ULL + 1442695040888963407ULL;
	return (uint8_t)(g_rng >> 33);
}

/* ---- input devices --------------------------------------------------------- */

/* struct input_event on this toolchain: 4-byte timeval + u16 + u16 + s32. */
_Static_assert(sizeof(struct input_event) == 16,
	       "input_event layout must be the o32 kernel layout");

#define EVQ_MAX 32

struct ev_item {
	uint16_t type;
	uint16_t code;
	int32_t value;
};

struct input_state {
	struct ev_item q[EVQ_MAX];
	int head, count;
	/* touch */
	int last_x, last_y, last_pressure, last_down;
	/* keys: live key state bits */
	unsigned long keys[4];		/* KEY_MAX=0x2ff -> 24 words; keep 4 used */
	uint8_t keys_ready;
};

static struct input_state g_indev[4];
static int g_touch_inited;

static int key_dev_index(const struct dev_node *n)
{
	return n->aux;			/* 0 = event0, 1 = touch, 2 = event2, 3 = earpods */
}

static int key_in_mask(int dev, uint16_t code)
{
	if (dev == 1)
		return 0;		/* touch delivers its own frames */
	if (dev == 0)
		return code == KEY_POWER || code == KEY_PREVIOUS;
	if (dev == 3)
		return code == KEY_PLAYPAUSE || code == KEY_VOLUMEUP ||
		       code == KEY_VOLUMEDOWN;
	return code == KEY_PLAYPAUSE || code == KEY_NEXTSONG ||
	       code == KEY_VOLUMEUP || code == KEY_VOLUMEDOWN;
}

static void ev_push(struct input_state *s, uint16_t type, uint16_t code,
		    int32_t value)
{
	int slot;

	if (s->count >= EVQ_MAX)
		s->head = (s->head + 1) % EVQ_MAX, s->count--;	/* drop oldest */
	slot = (s->head + s->count) % EVQ_MAX;
	s->q[slot].type = type;
	s->q[slot].code = code;
	s->q[slot].value = value;
	s->count++;
}

static int ev_pop(struct input_state *s, struct ev_item *out)
{
	if (!s->count)
		return 0;
	*out = s->q[s->head];
	s->head = (s->head + 1) % EVQ_MAX;
	s->count--;
	return 1;
}

static void key_state_push(struct input_state *s, uint32_t code, int pressed)
{
	int bit = (int)(code & 0x3f);

	if (pressed)
		s->keys[bit / 32] |= 1u << (bit % 32);
	else
		s->keys[bit / 32] &= ~(1u << (bit % 32));
	s->keys_ready = 1;
	ev_push(s, EV_KEY, (uint16_t)code, pressed ? 1 : 0);
}

/* Wired-remote buttons (Apple EarPods style) are on the headset ADC and
 * delivered through a dedicated "earpods_adc" event node (event3), the
 * name the stock sa_earpods_adc module registers, once the user turns
 * inline controls on. */
static void input_feed_earpods(void)
{
	static uint32_t last_code;
	static uint64_t next_us;
	uint64_t now;
	int k, hp = 0, lo = 0;
	uint32_t code = 0;

	if (!g_earpods_enabled)
		return;
	now = x1600_ost_now_us();
	if (now < next_us)
		return;
	next_us = now + 20000u;
	if (x1600_sound_detect(&hp, &lo) != 0)
		return;
	k = x1600_sound_earpods_key();
	if (k == -2)
		return;		/* ADC busy with another channel: retry */
	if (k == 0)
		code = KEY_PLAYPAUSE;
	else if (k == 1)
		code = KEY_VOLUMEUP;
	else if (k == 2)
		code = KEY_VOLUMEDOWN;
	if (code == last_code)
		return;
	if (last_code)
		key_state_push(&g_indev[3], last_code, 0);
	if (code)
		key_state_push(&g_indev[3], code, 1);
	last_code = code;
}

/* One hardware poll, fan-out to the two key nodes and the touch node. */
static void input_feed_keys(void)
{
	struct input_state *s0 = &g_indev[0], *s2 = &g_indev[2];
	uint32_t code;
	int pressed;

	if (x1600_key_poll(&code, &pressed) == 1 && code != 0) {
		struct input_state *s = (code == KEY_POWER || code == KEY_PREVIOUS)
					? s0 : s2;

		key_state_push(s, code, pressed);
	}
	input_feed_earpods();
}

static void input_feed_touch(void)
{
	struct input_state *s = &g_indev[1];
	struct hontoh_touch_event ev;

	if (!g_touch_inited) {
		if (x1600_touch_init() != 0)
			return;		/* panel absent: reads stay EAGAIN */
		g_touch_inited = 1;
	}
	if (x1600_touch_poll(&ev) != 1)
		return;
	s->last_x = ev.x;
	s->last_y = ev.y;
	s->last_pressure = ev.pressure;
	s->last_down = ev.down;
	/* A full frame per contact change: ABS_X, ABS_Y, ABS_PRESSURE,
	 * BTN_TOUCH, SYN_REPORT - the order touch_evdev and lv_evdev
	 * expect. */
	ev_push(s, EV_ABS, ABS_X, ev.x);
	ev_push(s, EV_ABS, ABS_Y, ev.y);
	ev_push(s, EV_ABS, ABS_PRESSURE, ev.pressure);
	ev_push(s, EV_KEY, BTN_TOUCH, ev.down ? 1 : 0);
	ev_push(s, EV_SYN, SYN_REPORT, 0);
}

static void input_fill_timeval(struct input_event *ev)
{
	uint64_t us = x1600_ost_now_us();

	/* o32 timeval: two longs. */
	ev->time.tv_sec = (long)(us / 1000000u);
	ev->time.tv_usec = (long)(us % 1000000u);
}

static ssize_t input_read(int fdidx, void *buf, size_t count, int nonblock)
{
	struct input_state *s = &g_indev[fdidx];
	struct ev_item item;
	size_t units = count / sizeof(struct input_event);
	size_t done = 0;
	struct input_event ev;

	if (units == 0) {
		errno = EINVAL;
		return -1;
	}
	for (;;) {
		if (!s->count) {
			if (fdidx == 1)
				input_feed_touch();
			else
				input_feed_keys();
		}
		if (s->count) {
			item = s->q[s->head];	/* peek: skip foreign keys? no: */
			if (fdidx == 1 || (item.type == EV_KEY &&
					   key_in_mask(fdidx, item.code))) {
				ev_pop(s, &item);
				input_fill_timeval(&ev);
				ev.type = item.type;
				ev.code = item.code;
				ev.value = item.value;
				memcpy((char *)buf + done, &ev, sizeof(ev));
				done++;
				if ((size_t)done >= units)
					break;
				continue;
			}
			/* Head belongs to the other key node: leave it queued
			 * and poll for something of ours. */
		}
		if (nonblock || (done > 0))
			break;
		tk_sleep_us(10000);	/* blocking read: wait for traffic */
	}
	if (done == 0) {
		errno = EAGAIN;
		return -1;
	}
	return (ssize_t)(done * sizeof(struct input_event));
}

/* poll()/select() shims can ask which input fds have pending traffic. */
int hontoh_dev_input_ready(int fd)
{
	int i;
	struct dev_fd *d;
	struct input_state *s;

	if (fd < DEV_FD_BASE || fd >= DEV_FD_BASE + DEV_FD_MAX)
		return 0;
	d = &g_devfd[fd - DEV_FD_BASE];
	if (!d->used || d->kind != K_INPUT)
		return 0;
	/*
	 * poll()-side pump: the hardware feeds the queues only from
	 * input_read() normally, so a poll-only reader would never see
	 * traffic.  One hardware pull per call keeps a poll() loop's
	 * readiness true within one of its slices (glue_ipc.c).
	 */
	if (d->node->aux == 1)
		input_feed_touch();
	else
		input_feed_keys();
	s = &g_indev[key_dev_index(d->node)];
	for (i = 0; i < s->count; i++) {
		const struct ev_item *it = &s->q[(s->head + i) % EVQ_MAX];
		int idx = key_dev_index(d->node);

		if (idx == 1)
			return 1;
		if (it->type == EV_KEY && key_in_mask(idx, it->code))
			return 1;
	}
	return 0;
}

/*
 * For poll()/select() shims (glue_ipc.c): 1 when fd is an input event
 * node.  Distinct from hontoh_dev_input_ready() so "empty queue on an
 * input fd" stays distinguishable from "not an input fd" - a poll loop
 * must not spin on an always-ready answer for a node whose queue is
 * merely empty.
 */
int hontoh_dev_input_node(int fd)
{
	struct dev_fd *d;

	if (fd < DEV_FD_BASE || fd >= DEV_FD_BASE + DEV_FD_MAX)
		return 0;
	d = &g_devfd[fd - DEV_FD_BASE];
	return d->used && d->kind == K_INPUT;
}

/* Block until one of the node's events is queued (1) or timeout_ms passed
 * (0).  timeout_ms < 0 waits forever. */
int hontoh_dev_input_wait(int fd, int timeout_ms)
{
	uint64_t deadline = x1600_ost_now_us() +
			    (uint64_t)(timeout_ms < 0 ? 0 : (uint32_t)timeout_ms * 1000u);

	for (;;) {
		if (hontoh_dev_input_ready(fd))
			return 1;
		if (timeout_ms >= 0 &&
		    (int64_t)(x1600_ost_now_us() - deadline) >= 0)
			return 0;
		tk_sleep_us(5000);
	}
}

/* ---- ioctl ------------------------------------------------------------------ */

static int ioctl_rtc(unsigned long req, void *arg);
static int ioctl_fb(int fd, unsigned long req, void *arg)
{
	static struct fb_var_screeninfo var;
	static struct fb_fix_screeninfo fix;
	static int inited;

	(void)fd;
	if (!inited) {
		memset(&var, 0, sizeof(var));
		var.xres = HONTOH_SCREEN_WIDTH;
		var.yres = HONTOH_SCREEN_HEIGHT;
		var.xres_virtual = HONTOH_SCREEN_WIDTH;
		var.yres_virtual = HONTOH_SCREEN_HEIGHT;
		var.xoffset = 0;
		var.yoffset = 0;
		var.bits_per_pixel = 16;
		var.red.offset = 11;
		var.red.length = 5;
		var.red.msb_right = 0;
		var.green.offset = 5;
		var.green.length = 6;
		var.green.msb_right = 0;
		var.blue.offset = 0;
		var.blue.length = 5;
		var.blue.msb_right = 0;
		var.grayscale = 0;
		var.nonstd = 0;
		var.activate = FB_ACTIVATE_NOW;
		var.height = 0;
		var.width = 0;
		var.accel_flags = 0;
		var.vmode = FB_VMODE_NONINTERLACED;

		memset(&fix, 0, sizeof(fix));
		strcpy(fix.id, "st7789");
		fix.smem_len = DEV_FB_PAGES_BYTES;
		fix.type = FB_TYPE_PACKED_PIXELS;
		fix.visual = FB_VISUAL_TRUECOLOR;
		fix.xpanstep = 0;
		fix.ypanstep = 1;
		fix.ywrapstep = 0;
		fix.line_length = HONTOH_SCREEN_WIDTH * 2u;
		fix.mmio_len = 0;
		fix.accel = FB_ACCEL_NONE;
		inited = 1;
	}

	switch (req) {
	case FBIOGET_VSCREENINFO:
		if (!arg) {
			errno = EFAULT;
			return -1;
		}
		memcpy(arg, &var, sizeof(var));
		return 0;
	case FBIOPUT_VSCREENINFO: {
		struct fb_var_screeninfo in;

		if (!arg) {
			errno = EFAULT;
			return -1;
		}
		memcpy(&in, arg, sizeof(in));
		/* The panel mode is fixed; the page geometry is recorded so
		 * FBIOPAN_DISPLAY / yoffset bookkeeping keep working. */
		in.xres = HONTOH_SCREEN_WIDTH;
		in.yres = HONTOH_SCREEN_HEIGHT;
		in.bits_per_pixel = 16;
		in.red.offset = 11;
		in.red.length = 5;
		in.green.offset = 5;
		in.green.length = 6;
		in.blue.offset = 0;
		in.blue.length = 5;
		if (in.xres_virtual == 0)
			in.xres_virtual = HONTOH_SCREEN_WIDTH;
		if (in.yres_virtual == 0)
			in.yres_virtual = HONTOH_SCREEN_HEIGHT;
		if (in.yres_virtual < (uint32_t)HONTOH_SCREEN_HEIGHT)
			in.yres_virtual = HONTOH_SCREEN_HEIGHT;
		if (in.yres_virtual > (uint32_t)HONTOH_SCREEN_HEIGHT * DEV_FB_PAGES)
			in.yres_virtual = (uint32_t)HONTOH_SCREEN_HEIGHT * DEV_FB_PAGES;
		if (in.yoffset >= (uint32_t)in.yres_virtual)
			in.yoffset = 0;
		var = in;
		memcpy(arg, &var, sizeof(var));
		return 0;
	}
	case FBIOGET_FSCREENINFO:
		if (!arg) {
			errno = EFAULT;
			return -1;
		}
		fix.smem_start = (unsigned long)g_fb_pages;
		memcpy(arg, &fix, sizeof(fix));
		return 0;
	case FBIOPAN_DISPLAY: {
		struct hontoh_rect r;

		if (!arg) {
			errno = EFAULT;
			return -1;
		}
		memcpy(&var, arg, sizeof(var));
		if (var.yoffset >= (uint32_t)var.yres_virtual)
			var.yoffset = 0;
		display_ensure();
		{
			unsigned page = (var.yoffset / HONTOH_SCREEN_HEIGHT) % DEV_FB_PAGES;
			const uint16_t *src = (const uint16_t *)(g_fb_pages + page * DEV_FB_BYTES);

			/* Full-page stream: LVGL direct mode renders into the
			 * off-screen page and asks for a pan when the frame is
			 * complete. */
			(void)r;
			x1600_display_flush_src(src, NULL);
		}
		g_fb_dirty.empty = 1;
		g_fb_dirty.x2 = -1;
		g_fb_dirty.y2 = -1;
		memcpy(arg, &var, sizeof(var));
		return 0;
	}
	case FBIO_WAITFORVSYNC: {
		/* No panel vsync: flush what is pending and answer at once.
		 * power.c treats an implausibly fast answer as "no vsync"
		 * and falls back to its fixed wake delay. */
		display_ensure();
		if (!g_fb_dirty.empty) {
			struct hontoh_rect r;

			unsigned page = (var.yoffset / HONTOH_SCREEN_HEIGHT) % DEV_FB_PAGES;
			r.x = (uint16_t)g_fb_dirty.x1;
			r.y = (uint16_t)g_fb_dirty.y1;
			r.w = (uint16_t)(g_fb_dirty.x2 - g_fb_dirty.x1 + 1);
			r.h = (uint16_t)(g_fb_dirty.y2 - g_fb_dirty.y1 + 1);
			x1600_display_flush_src((const uint16_t *)(g_fb_pages + page * DEV_FB_BYTES), &r);
			g_fb_dirty.empty = 1;
			g_fb_dirty.x2 = -1;
			g_fb_dirty.y2 = -1;
		}
		if (arg)
			*(uint32_t *)arg = 0;
		return 0;
	}
	case FBIOBLANK: {
		/* FBIOBLANK carries the level as the ioctl argument itself
		 * (ioctl(fd, FBIOBLANK, FB_BLANK_UNBLANK)), not a pointer. */
		unsigned long level = (unsigned long)(intptr_t)arg;

		fb_blank_apply((long)(int)(level & 0xffffffffUL));
		return 0;
	}
	default:
		errno = ENOTTY;
		return -1;
	}
}

static void put_name(void *arg, size_t cap, const char *name)
{
	size_t n = strlen(name) + 1;

	if (n > cap)
		n = cap;
	memcpy(arg, name, n);
}

static int ioctl_input(const struct dev_node *node, unsigned long req, void *arg)
{
	int dev = key_dev_index(node);
	struct input_state *s = &g_indev[dev];
	unsigned long nr = req & 0xff;
	unsigned long type = (req >> 8) & 0xff;
	unsigned long size = (req >> 16) & 0x1fff;

	if (type != 'E') {
		errno = ENOTTY;
		return -1;
	}

	switch (nr) {
	case 0x01: {		/* EVIOCGVERSION */
		if (size < (int)sizeof(int)) {
			errno = EINVAL;
			return -1;
		}
		*(int *)arg = 0x00010001;
		return 0;
	}
	case 0x02: {		/* EVIOCGID */
		struct input_id *id = arg;

		if (size < sizeof(*id)) {
			errno = EINVAL;
			return -1;
		}
		id->bustype = 0x19;	/* BUS_HOST */
		id->vendor = 0;
		id->product = dev;
		id->version = 1;
		return 0;
	}
	case 0x06:		/* EVIOCGNAME(len) */
		put_name(arg, size, node->aux == 1 ? "cst8xx" :
			 node->aux == 0 ? "md-gpio-keys" :
			 node->aux == 3 ? "earpods_adc" : "jz adc keyboard");
		return 0;
	case 0x07:		/* EVIOCGPHYS(len) */
		put_name(arg, size, dev == 1 ? "i2c-1/child" :
			  dev == 0 ? "gpio-keys" :
			  dev == 3 ? "sadc2" : "sadc0");
		return 0;
	case 0x09: {		/* EVIOCGPROP(len) */
		memset(arg, 0, size);
		if (dev == 1 && size > 0)
			((unsigned long *)arg)[0] |= 1UL << INPUT_PROP_DIRECT;
		return 0;
	}
	case 0x18: {		/* EVIOCGKEY(len) */
		unsigned long *bits = arg;
		size_t words = size / sizeof(unsigned long);
		int i;

		if (words == 0) {
			errno = EINVAL;
			return -1;
		}
		/* Refresh the live state from the hardware once. */
		if (dev == 1) {
			input_feed_touch();
			if (words > 0) {
				memset(bits, 0, words * sizeof(*bits));
				if (s->last_down)
					bits[BTN_TOUCH / (8 * sizeof(*bits))] |=
						1UL << (BTN_TOUCH % (8 * sizeof(*bits)));
			}
			return 0;
		}
		input_feed_keys();
		memset(bits, 0, words * sizeof(*bits));
		for (i = 0; i < (int)words * (int)sizeof(*bits) * 8; i++) {
			uint16_t code = (uint16_t)i;

			if (!key_in_mask(dev, code))
				continue;
			if ((s->keys[code / 32] >> (code % 32)) & 1u)
				bits[code / (8 * sizeof(*bits))] |=
					1UL << (code % (8 * sizeof(*bits)));
		}
		return 0;
	}
	default:
		if (nr >= 0x20 && nr <= 0x20 + EV_MAX) {	/* EVIOCGBIT(ev) */
			unsigned long evq = nr - 0x20;
			unsigned long *bits = arg;
			size_t words = size / sizeof(unsigned long);
			int i;

			if (words == 0) {
				errno = EINVAL;
				return -1;
			}
			memset(bits, 0, words * sizeof(*bits));
			if (evq == EV_SYN) {
				bits[0] |= 1UL << EV_SYN;
				if (dev == 1)
					bits[0] |= (1UL << EV_KEY) | (1UL << EV_ABS);
				else
					bits[0] |= 1UL << EV_KEY;
				return 0;
			}
			if (evq == EV_KEY) {
				if (dev == 1) {
					bits[BTN_TOUCH / (8 * sizeof(*bits))] |=
						1UL << (BTN_TOUCH % (8 * sizeof(*bits)));
				} else {
					static const uint16_t keys0[] = {
						KEY_POWER, KEY_PREVIOUS
					};
					static const uint16_t keys2[] = {
						KEY_PLAYPAUSE, KEY_NEXTSONG,
						KEY_VOLUMEUP, KEY_VOLUMEDOWN
					};
					static const uint16_t keys3[] = {
						KEY_PLAYPAUSE, KEY_VOLUMEUP,
						KEY_VOLUMEDOWN
					};
					const uint16_t *keys = dev == 0 ? keys0 :
						dev == 3 ? keys3 : keys2;
					size_t n = dev == 0 ?
						sizeof(keys0) / sizeof(keys0[0]) :
						dev == 3 ?
						sizeof(keys3) / sizeof(keys3[0]) :
						sizeof(keys2) / sizeof(keys2[0]);

					for (i = 0; i < (int)n; i++)
						bits[keys[i] / (8 * sizeof(*bits))] |=
							1UL << (keys[i] % (8 * sizeof(*bits)));
				}
				return 0;
			}
			if (evq == EV_ABS && dev == 1) {
				static const uint16_t abs_axes[] = {
					ABS_X, ABS_Y, ABS_PRESSURE
				};

				for (i = 0; i < 3; i++)
					bits[abs_axes[i] / (8 * sizeof(*bits))] |=
						1UL << (abs_axes[i] % (8 * sizeof(*bits)));
				return 0;
			}
			return 0;	/* empty bitmap: capability absent */
		}
		if (nr >= 0x40 && nr < 0x40 + ABS_MAX + 1) {	/* EVIOCGABS(abs) */
			struct input_absinfo *ai = arg;
			uint16_t absq = (uint16_t)(nr - 0x40);

			if (size < sizeof(*ai) || dev != 1) {
				errno = EINVAL;
				return -1;
			}
			/* Refresh so a probe right after open sees the live
			 * position (touch_evdev's sync_device_state). */
			input_feed_touch();
			switch (absq) {
			case ABS_X:
				ai->value = s->last_x;
				ai->minimum = 0;
				ai->maximum = HONTOH_SCREEN_WIDTH - 1;
				break;
			case ABS_Y:
				ai->value = s->last_y;
				ai->minimum = 0;
				ai->maximum = HONTOH_SCREEN_HEIGHT - 1;
				break;
			case ABS_PRESSURE:
				ai->value = s->last_pressure;
				ai->minimum = 0;
				ai->maximum = 255;
				break;
			default:
				errno = EINVAL;
				return -1;
			}
			ai->fuzz = 0;
			ai->flat = 0;
			ai->resolution = 0;
			return 0;
		}
		if (nr == 0xa0)		/* EVIOCSCLOCKID: accepted */
			return 0;
		errno = ENOTTY;
		return -1;
	}
}

static int ioctl_i2c(const struct dev_node *node, struct dev_fd *d,
		     unsigned long req, void *arg)
{
	(void)node;
	if (!g_i2c_ready) {
		x1600_i2c_init(X1600_I2C_BUS0, 400000u);
		g_i2c_ready = 1;
	}
	switch (req) {
	case I2C_SLAVE:
	case I2C_SLAVE_FORCE:
		d->i2c_addr = (int)(intptr_t)arg & 0x7f;
		return 0;
	case I2C_TENBIT:
	case I2C_RETRIES:
	case I2C_TIMEOUT:
		return 0;
	case I2C_SMBUS: {
		struct i2c_smbus_ioctl_data *args = arg;
		uint8_t addr = (uint8_t)d->i2c_addr;
		uint8_t byte;

		if (!args || !args->data) {
			errno = EFAULT;
			return -1;
		}
		switch (args->size) {
		case I2C_SMBUS_BYTE:
			if (args->read_write == I2C_SMBUS_WRITE) {
				byte = (uint8_t)(intptr_t)args->data;
				if (x1600_i2c_write(X1600_I2C_BUS0, addr,
						    &args->command, 1) != 0) {
					errno = EIO;
					return -1;
				}
				return 0;
			}
			if (x1600_i2c_transfer(X1600_I2C_BUS0, addr,
					       &args->command, 1, &byte, 1) != 0) {
				errno = EIO;
				return -1;
			}
			*(uint8_t *)args->data = byte;
			return 0;
		case I2C_SMBUS_BYTE_DATA:
			if (args->read_write == I2C_SMBUS_WRITE) {
				uint8_t out[2];

				out[0] = args->command;
				out[1] = args->data->byte;
				if (x1600_i2c_write(X1600_I2C_BUS0, addr,
						    out, 2) != 0) {
					errno = EIO;
					return -1;
				}
				return 0;
			}
			if (x1600_i2c_transfer(X1600_I2C_BUS0, addr,
					       &args->command, 1,
					       &args->data->byte, 1) != 0) {
				errno = EIO;
				return -1;
			}
			return 0;
		default:
			errno = EINVAL;
			return -1;
		}
	}
	default:
		errno = ENOTTY;
		return -1;
	}
}

static int ioctl_watchdog(struct dev_fd *d, unsigned long req, void *arg)
{
	switch (req) {
	case WDIOC_GETSUPPORT: {
		struct watchdog_info *wi = arg;

		memset(wi, 0, sizeof(*wi));
		memcpy(wi->identity, "hontoh wdt", sizeof(wi->identity));
		wi->options = WDIOF_SETTIMEOUT | WDIOF_KEEPALIVEPING;
		return 0;
	}
	case WDIOC_GETSTATUS:
	case WDIOC_GETBOOTSTATUS:
		*(int *)arg = 0;
		return 0;
	case WDIOC_SETOPTIONS:
		return 0;
	case WDIOC_KEEPALIVE:
		return 0;
	case WDIOC_SETTIMEOUT:
		d->wdt_timeout = *(int *)arg;
		*(int *)arg = d->wdt_timeout;
		return 0;
	case WDIOC_GETTIMEOUT:
		*(int *)arg = d->wdt_timeout ? d->wdt_timeout : 15;
		return 0;
	default:
		errno = ENOTTY;
		return -1;
	}
}

static int ioctl_mmc(int fd, unsigned long req, void *arg)
{
	struct hontoh_sdcard_info info;
	uint64_t bytes;

	(void)fd;
	if (x1600_sd_get_info(0, &info) != 0 || !info.present) {
		errno = ENODEV;
		return -1;
	}
	bytes = (uint64_t)info.capacity_blocks * 512u;
	if (req == 0x80081272u) {	/* BLKGETSIZE64 */
		memcpy(arg, &bytes, sizeof(bytes));
		return 0;
	}
	if (req == 0x00001268u) {	/* BLKSSZGET */
		*(int *)arg = 512;
		return 0;
	}
	errno = ENOTTY;
	return -1;
}

int ioctl(int fd, unsigned long req, ...)
{
	va_list ap;
	void *arg;
	struct dev_fd *d;

	if (fd < 0) {
		errno = EBADF;
		return -1;
	}
	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);

	/* The console: only termios-style requests make sense. */
	if (fd < 3) {
		switch (req) {
		case TCGETS:
		case TCSETS:
		case TCSETSW:
		case TCSETSF:
		case TIOCGWINSZ:
			return 0;
		default:
			errno = ENOTTY;
			return -1;
		}
	}

	if (fd < DEV_FD_BASE || fd >= DEV_FD_BASE + DEV_FD_MAX) {
		errno = ENOTTY;	/* regular files take no ioctls here */
		return -1;
	}
	d = &g_devfd[fd - DEV_FD_BASE];
	if (!d->used) {
		errno = EBADF;
		return -1;
	}

	switch (d->kind) {
	case K_FB:
		return ioctl_fb(fd, req, arg);
	case K_INPUT:
		return ioctl_input(d->node, req, arg);
	case K_I2C:
		return ioctl_i2c(d->node, d, req, arg);
	case K_WATCHDOG:
		return ioctl_watchdog(d, req, arg);
	case K_RTC:
		return ioctl_rtc(req, arg);
	case K_MMC:
		return ioctl_mmc(fd, req, arg);
	case K_CONSOLE:
		switch (req) {
		case TCGETS:
		case TCSETS:
		case TCSETSW:
		case TCSETSF:
		case TIOCGWINSZ:
			return 0;
		default:
			errno = ENOTTY;
			return -1;
		}
	default:
		errno = ENOTTY;
		return -1;
	}
}

static int ioctl_rtc(unsigned long req, void *arg)
{
	struct rtc_time rt;
	struct tm tm;
	time_t t;

	if (!arg)
		return -1;
	switch (req) {
	case RTC_RD_TIME: {
		uint32_t epoch;
		if (hontoh_rtc_read(&epoch) != 0) {
			errno = ENODATA;
			return -1;
		}
		t = (time_t)epoch;
		gmtime_r(&t, &tm);
		memset(&rt, 0, sizeof(rt));
		rt.tm_sec = tm.tm_sec;
		rt.tm_min = tm.tm_min;
		rt.tm_hour = tm.tm_hour;
		rt.tm_mday = tm.tm_mday;
		rt.tm_mon = tm.tm_mon;
		rt.tm_year = tm.tm_year;
		rt.tm_wday = tm.tm_wday;
		rt.tm_yday = tm.tm_yday;
		memcpy(arg, &rt, sizeof(rt));
		return 0;
	}
	case RTC_SET_TIME: {
		struct timeval tv;
		memcpy(&rt, arg, sizeof(rt));
		memset(&tm, 0, sizeof(tm));
		tm.tm_sec = rt.tm_sec;
		tm.tm_min = rt.tm_min;
		tm.tm_hour = rt.tm_hour;
		tm.tm_mday = rt.tm_mday;
		tm.tm_mon = rt.tm_mon;
		tm.tm_year = rt.tm_year;
		t = mktime(&tm);
		if (t <= 0) {
			errno = EINVAL;
			return -1;
		}
		tv.tv_sec = t;
		tv.tv_usec = 0;
		if (settimeofday(&tv, NULL) != 0)
			return -1;
		return 0;
	}
	case RTC_ALM_READ:
		memset(arg, 0, sizeof(struct rtc_time));
		return 0;
	case RTC_ALM_SET:
	case RTC_WKALM_SET:
	case RTC_AIE_ON:
	case RTC_AIE_OFF:
		return 0;
	default:
		errno = ENOTTY;
		return -1;
	}
}

/* ---- fcntl ------------------------------------------------------------------ */

int fcntl(int fd, int cmd, ...)
{
	va_list ap;
	long argl = 0;
	struct dev_fd *d;

	if (fd < 0) {
		errno = EBADF;
		return -1;
	}
	va_start(ap, cmd);
	if (cmd == F_SETFL || cmd == F_DUPFD || cmd == F_SETFD)
		argl = va_arg(ap, long);
	va_end(ap);

	/* IPC fds (pipes/eventfd, 4096..): O_NONBLOCK handling lives in
	 * glue_ipc.c's own table. */
	{
		long ipc_out;

		if (hontoh_ipc_fcntl(fd, cmd, argl, &ipc_out) == 1)
			return (int)ipc_out;
	}

	switch (cmd) {
	case F_GETFD:
		return 0;
	case F_SETFD:
		return 0;
	case F_SETFL:
		/* Only O_NONBLOCK changes behaviour; record it for device fds. */
		if (fd >= DEV_FD_BASE && fd < DEV_FD_BASE + DEV_FD_MAX) {
			d = &g_devfd[fd - DEV_FD_BASE];
			if (d->used)
				d->nonblock = (argl & O_NONBLOCK) ? 1 : 0;
		}
		return 0;
	case F_GETFL:
		if (fd >= DEV_FD_BASE && fd < DEV_FD_BASE + DEV_FD_MAX) {
			d = &g_devfd[fd - DEV_FD_BASE];
			if (d->used && d->nonblock)
				return O_RDWR | O_NONBLOCK;
		}
		/* Regular files: the access mode is not tracked per fd; a
		 * read-only answer is the safe one (fstat says the rest). */
		return O_RDONLY;
	case F_DUPFD:
	case F_DUPFD_CLOEXEC:
		errno = ENOSYS;	/* no fd table duplication in this VFS */
		return -1;
	case F_GETLK: {
		struct flock *lk = NULL;

		va_start(ap, cmd);
		lk = va_arg(ap, struct flock *);
		va_end(ap);
		if (lk)
			lk->l_type = F_UNLCK;	/* nothing is ever locked */
		return 0;
	}
	case F_SETLK:
	case F_SETLKW:
		return 0;		/* single process: locks always free */
	default:
		errno = EINVAL;
		return -1;
	}
}

/* ---- mmap hook (for glue_stat.c to consult) ---------------------------------- */

/*
 * File-backed mappings this platform can honour.  glue_stat.c's mmap()
 * currently refuses every fd-backed mapping, so this hook is unused until
 * that one-line consult is added there; kept exported so the fix is a
 * three-line change, not a redesign.
 */
void *hontoh_dev_mmap(int fd, size_t length, uint32_t offset)
{
	struct dev_fd *d;

	if (fd < DEV_FD_BASE || fd >= DEV_FD_BASE + DEV_FD_MAX)
		return MAP_FAILED;
	d = &g_devfd[fd - DEV_FD_BASE];
	if (!d->used)
		return MAP_FAILED;
	if (d->kind == K_MEM) {
		/* Physical memory window: the X1600 MMIO map is reachable
		 * uncached through kseg1 (0xA0000000 | phys). */
		if (length == 0 || offset >= 0x20000000u ||
		    (offset & 0xFFFu) != 0) {
			errno = EINVAL;
			return MAP_FAILED;
		}
		return (void *)(uintptr_t)(0xA0000000u | offset);
	}
	if (d->kind != K_FB || offset != 0)
		return MAP_FAILED;
	if (length == 0 || length > DEV_FB_PAGES_BYTES) {
		errno = ENODEV;
		return MAP_FAILED;
	}
	display_ensure();
	return (void *)g_fb_pages;
}

int hontoh_dev_munmap(void *addr, size_t length)
{
	uintptr_t a = (uintptr_t)addr;

	(void)length;
	if (addr == (void *)g_fb_pages || addr == (void *)x1600_display_fb())
		return 0;
	/* /dev/mem kseg1 window: no page tables, nothing to release. */
	if (a >= 0xA0000000u && a < 0xC0000000u)
		return 0;
	errno = EINVAL;
	return -1;
}

/* ---- read / write / lseek / close over the node table ------------------------- */

static struct dev_fd *dev_fd_of(int fd)
{
	if (fd < DEV_FD_BASE || fd >= DEV_FD_BASE + DEV_FD_MAX)
		return NULL;
	if (!g_devfd[fd - DEV_FD_BASE].used)
		return NULL;
	return &g_devfd[fd - DEV_FD_BASE];
}

static int dev_alloc_fd(void)
{
	int i;

	for (i = 0; i < DEV_FD_MAX; i++) {
		if (!g_devfd[i].used) {
			memset(&g_devfd[i], 0, sizeof(g_devfd[i]));
			g_devfd[i].used = 1;
			return DEV_FD_BASE + i;
		}
	}
	errno = EMFILE;
	return -1;
}

static const struct dev_node *dev_find(const char *norm, size_t *pathlen)
{
	size_t i;

	for (i = 0; i < sizeof(g_nodes) / sizeof(g_nodes[0]); i++) {
		if (strcmp(g_nodes[i].path, norm) == 0) {
			if (pathlen)
				*pathlen = strlen(norm);
			return &g_nodes[i];
		}
	}
	return NULL;
}

static int dev_is_dir_path(const char *norm)
{
	size_t i, n = strlen(norm);

	for (i = 0; i < sizeof(g_dir_children) / sizeof(g_dir_children[0]); i += 2) {
		if (strcmp(g_dir_children[i], norm) == 0)
			return 1;
	}
	if (strcmp(norm, DEV_TASK_DIR) == 0)
		return 1;
	/* A directory is also implied by any table entry beneath it. */
	for (i = 0; i < sizeof(g_nodes) / sizeof(g_nodes[0]); i++) {
		const char *p = g_nodes[i].path;

		if (strncmp(p, norm, n) == 0 && p[n] == '/')
			return 1;
	}
	return 0;
}

/* console: descriptors 0/1/2 and the console nodes */
static ssize_t console_read(void *buf, size_t count, int nonblock)
{
	uint8_t *p = buf;
	size_t done = 0;

	if (count == 0)
		return 0;
	for (;;) {
		int c = x1600_uart_getc();

		if (c >= 0) {
			p[done++] = (uint8_t)c;
			break;
		}
		if (nonblock) {
			errno = EAGAIN;
			return -1;
		}
		tk_sleep_us(5000);
	}
	while (done < count) {
		int c = x1600_uart_getc();

		if (c < 0)
			break;
		p[done++] = (uint8_t)c;
	}
	return (ssize_t)done;
}

static ssize_t console_write(const void *buf, size_t count)
{
	const char *p = buf;
	size_t i;

	for (i = 0; i < count; i++)
		x1600_uart_putc(p[i]);
	return (ssize_t)count;
}

static ssize_t dev_text_read(struct dev_fd *d, void *buf, size_t count)
{
	if (!d->rvalid) {
		const struct dev_node *n = d->node;
		char *got = NULL;
		char tmp[384];

		if (n->text) {
			snprintf(d->rbuf, sizeof(d->rbuf), "%s", n->text);
			d->rlen = (uint16_t)strlen(d->rbuf);
			d->rvalid = 1;
		} else if (n->gen) {
			got = n->gen(tmp, sizeof(tmp));
			if (!got) {
				errno = EIO;
				return -1;
			}
			snprintf(d->rbuf, sizeof(d->rbuf), "%s", tmp);
			d->rlen = (uint16_t)strlen(d->rbuf);
			d->rvalid = 1;
		} else {
			d->rlen = 0;
			d->rvalid = 1;
		}
	}
	if (d->rpos >= d->rlen)
		return 0;	/* EOF: sysfs files read once, like Linux */
	if (count > (size_t)(d->rlen - d->rpos))
		count = d->rlen - d->rpos;
	memcpy(buf, d->rbuf + d->rpos, count);
	d->rpos = (uint16_t)(d->rpos + count);
	return (ssize_t)count;
}

static void dev_text_flush(struct dev_fd *d)
{
	if (d->wlen && d->node->apply) {
		char tmp[64];
		size_t n = d->wlen < sizeof(tmp) - 1 ? d->wlen : sizeof(tmp) - 1;

		memcpy(tmp, d->wbuf, n);
		tmp[n] = '\0';
		d->node->apply(tmp, n);
	}
	d->wlen = 0;
}

static ssize_t dev_mmc_read(struct dev_fd *d, void *buf, size_t count)
{
	struct hontoh_sdcard_info info;
	uint8_t *dst = buf;
	size_t done = 0;
	static uint8_t sector[512];

	if (x1600_sd_get_info(0, &info) != 0 || !info.present) {
		errno = ENODEV;
		return -1;
	}
	if (count == 0)
		return 0;
	while (done < count) {
		uint64_t off = (uint64_t)d->pos + done;
		uint32_t lba = (uint32_t)(off / 512u);
		uint32_t sec_off = (uint32_t)(off % 512u);
		size_t chunk = 512u - sec_off;
		size_t want = count - done;

		if (lba >= info.capacity_blocks)
			break;
		if (chunk > want)
			chunk = want;
		if (sec_off == 0 && chunk == 512u) {
			if (x1600_sd_read_blocks(0, lba, 1, dst + done) != 0) {
				if (done)
					break;
				errno = EIO;
				return -1;
			}
		} else {
			if (x1600_sd_read_blocks(0, lba, 1, sector) != 0) {
				if (done)
					break;
				errno = EIO;
				return -1;
			}
			memcpy(dst + done, sector + sec_off, chunk);
		}
		done += chunk;
	}
	if (done == 0 && count > 0) {
		errno = EIO;
		return -1;
	}
	d->pos += (int64_t)done;
	return (ssize_t)done;
}

static ssize_t dev_read_inner(int fd, void *buf, size_t count)
{
	struct dev_fd *d = dev_fd_of(fd);

	if (!d) {
		errno = EBADF;
		return -1;
	}
	if (!d->readable) {
		errno = EBADF;
		return -1;
	}
	switch (d->kind) {
	case K_DIR:
		errno = EISDIR;
		return -1;
	case K_FB: {
		uint8_t *fb = g_fb_pages;
		size_t n = count;

		if (d->pos >= (int64_t)DEV_FB_PAGES_BYTES)
			return 0;
		if ((uint64_t)d->pos + n > DEV_FB_PAGES_BYTES)
			n = DEV_FB_PAGES_BYTES - (size_t)d->pos;
		memcpy(buf, fb + d->pos, n);
		d->pos += (int64_t)n;
		return (ssize_t)n;
	}
	case K_MMC:
		return dev_mmc_read(d, buf, count);
	case K_CONSOLE:
		return console_read(buf, count, d->nonblock);
	case K_NULL:
		return 0;
	case K_ZERO:
		memset(buf, 0, count);
		return (ssize_t)count;
	case K_URANDOM: {
		uint8_t *p = buf;
		size_t i;

		for (i = 0; i < count; i++)
			p[i] = rng_byte();
		return (ssize_t)count;
	}
	case K_INPUT:
		return input_read(d->node->aux, buf, count, d->nonblock);
	case K_TEXT:
		return dev_text_read(d, buf, count);
	default:
		errno = EINVAL;
		return -1;
	}
}

static ssize_t dev_write_inner(int fd, const void *buf, size_t count)
{
	struct dev_fd *d = dev_fd_of(fd);

	if (!d) {
		errno = EBADF;
		return -1;
	}
	if (!d->writable) {
		errno = EBADF;
		return -1;
	}
	switch (d->kind) {
	case K_FB: {
		uint8_t *fb = g_fb_pages;
		size_t n = count;

		if (d->pos >= (int64_t)DEV_FB_PAGES_BYTES)
			return 0;
		if ((uint64_t)d->pos + n > DEV_FB_PAGES_BYTES)
			n = DEV_FB_PAGES_BYTES - (size_t)d->pos;
		memcpy(fb + d->pos, buf, n);
		if (d->pos < (int64_t)DEV_FB_BYTES)
			fb_dirty_add((size_t)d->pos,
				     (size_t)d->pos + n < DEV_FB_BYTES ? (size_t)d->pos + n : DEV_FB_BYTES);
		d->pos += (int64_t)n;
		return (ssize_t)n;
	}
	case K_CONSOLE:
		return console_write(buf, count);
	case K_NULL:
		return (ssize_t)count;
	case K_URANDOM:
	case K_ZERO:
		return (ssize_t)count;	/* write to a data sink is a discard */
	case K_I2C: {
		int addr = d->i2c_addr ? d->i2c_addr : -1;

		if (addr < 0) {
			errno = EINVAL;	/* no I2C_SLAVE yet */
			return -1;
		}
		if (!g_i2c_ready) {
			x1600_i2c_init(X1600_I2C_BUS0, 400000u);
			g_i2c_ready = 1;
		}
		if (x1600_i2c_write(X1600_I2C_BUS0, (uint8_t)addr,
				    (const uint8_t *)buf, count) != 0) {
			errno = EIO;
			return -1;
		}
		return (ssize_t)count;
	}
	case K_WATCHDOG:
		return (ssize_t)count;	/* feeding the (not yet wired) wdt */
	case K_TEXT:
		if (!d->node->apply) {
			errno = EACCES;
			return -1;
		}
		if (d->wlen + count > sizeof(d->wbuf))
			count = sizeof(d->wbuf) - d->wlen;
		memcpy(d->wbuf + d->wlen, buf, count);
		d->wlen = (uint16_t)(d->wlen + count);
		/* Apply immediately on a complete write; also flushed at
		 * fsync/close for buffered writers. */
		if (d->wlen > 0 && (d->wbuf[d->wlen - 1] == '\n' ||
				    d->wlen == sizeof(d->wbuf)))
			dev_text_flush(d);
		return (ssize_t)count;
	case K_INPUT:
	case K_DIR:
	default:
		errno = EBADF;
		return -1;
	}
}

/* ---- VFS hooks ---------------------------------------------------------------- */

int hontoh_dev_open(const char *path, int flags, int mode, int *out_fd)
{
	char norm[96];
	char canon[96];
	const struct dev_node *n;
	struct dev_fd *d;
	int fd, accmode;

	(void)mode;
	if (!path || path[0] != '/')
		return 0;	/* not a device path: fall through */
	dev_norm(norm, sizeof(norm), path);
	dev_canonicalize(canon, sizeof(canon), norm);

	accmode = flags & O_ACCMODE;

	if (dev_is_dir_path(canon)) {
		if (accmode != O_RDONLY) {
			errno = EISDIR;
			*out_fd = -1;
			return 1;
		}
		fd = dev_alloc_fd();
		if (fd < 0) {
			*out_fd = -1;
			return 1;
		}
		d = &g_devfd[fd - DEV_FD_BASE];
		d->kind = K_DIR;
		d->readable = 1;
		d->node = NULL;
		snprintf(d->dirpath, sizeof(d->dirpath), "%s", canon);
		*out_fd = fd;
		return 1;
	}

	n = dev_find(canon, NULL);
	if (!n)
		return 0;	/* ENOENT comes from the caller's next step */

	/* /dev/ttyS* deliberately absent (no second UART wired). */
	if (strncmp(canon, "/dev/ttyS", 9) == 0)
		return 0;

	fd = dev_alloc_fd();
	if (fd < 0) {
		*out_fd = -1;
		return 1;
	}
	d = &g_devfd[fd - DEV_FD_BASE];
	d->kind = n->kind;
	d->node = n;
	d->nonblock = (flags & O_NONBLOCK) ? 1 : 0;
	d->pos = 0;
	switch (n->kind) {
	case K_FB:
		d->readable = (accmode != O_WRONLY);
		d->writable = (accmode != O_RDONLY);
		display_ensure();
		break;
	case K_MMC:
		if (accmode != O_RDONLY) {
			g_devfd[fd - DEV_FD_BASE].used = 0;
			errno = EROFS;	/* the raw card is read-only here */
			*out_fd = -1;
			return 1;
		}
		if (x1600_sd_card_present(0) == 0) {
			g_devfd[fd - DEV_FD_BASE].used = 0;
			errno = ENOENT;	/* no card inserted */
			*out_fd = -1;
			return 1;
		}
		d->readable = 1;
		break;
	case K_I2C:
		d->readable = (accmode != O_WRONLY);
		d->writable = (accmode != O_RDONLY);
		if (!g_i2c_ready) {
			x1600_i2c_init(X1600_I2C_BUS0, 400000u);
			g_i2c_ready = 1;
		}
		break;
	case K_CONSOLE:
		d->readable = 1;
		d->writable = 1;
		break;
	case K_TEXT:
		d->readable = (accmode != O_WRONLY);
		d->writable = n->writable && accmode != O_RDONLY;
		break;
	default:
		d->readable = (accmode != O_WRONLY);
		d->writable = (accmode != O_RDONLY);
		break;
	}
	*out_fd = fd;
	return 1;
}

int hontoh_dev_close(int fd, int *rc)
{
	struct dev_fd *d;

	/* IPC fds (pipes/eventfd, 4096..) ride this hook too. */
	{
		int rc2;

		if (hontoh_ipc_close(fd, &rc2) == 1) {
			*rc = rc2;
			return 1;
		}
	}
	d = dev_fd_of(fd);

	if (!d) {
		if (fd >= 0 && fd < 3) {
			*rc = 0;	/* console descriptors: nothing to free */
			return 1;
		}
		return 0;
	}
	dev_text_flush(d);
	memset(d, 0, sizeof(*d));
	*rc = 0;
	return 1;
}

int hontoh_dev_read(int fd, void *buf, size_t count, ssize_t *out)
{
	struct dev_fd *d;

	/* IPC fds (pipes/eventfd, 4096..) ride this hook too. */
	{
		ssize_t r;

		if (hontoh_ipc_read(fd, buf, count, &r) == 1) {
			*out = r;
			return 1;
		}
	}
	d = dev_fd_of(fd);

	if (!d) {
		if (fd >= 0 && fd < 3) {
			/* stdin/stdout/stderr as the UART console: the three
			 * descriptors are one read/write device, as when the
			 * console is dup()ed onto them. */
			*out = console_read(buf, count, 1);
			return 1;
		}
		return 0;
	}
	*out = dev_read_inner(fd, buf, count);
	return 1;
}

int hontoh_dev_write(int fd, const void *buf, size_t count, ssize_t *out)
{
	struct dev_fd *d;

	/* IPC fds (pipes/eventfd, 4096..) ride this hook too. */
	{
		ssize_t r;

		if (hontoh_ipc_write(fd, buf, count, &r) == 1) {
			*out = r;
			return 1;
		}
	}
	/* stdout/stderr may have been redirected by dup2(fd, 1|2). */
	if (fd >= 0 && fd < 3 && g_redirect[fd] >= 0) {
		ssize_t r = write(g_redirect[fd], buf, count);

		*out = r;
		return 1;
	}
	d = dev_fd_of(fd);

	if (!d) {
		if (fd >= 0 && fd < 3) {
			*out = console_write(buf, count);
			return 1;
		}
		return 0;
	}
	*out = dev_write_inner(fd, buf, count);
	return 1;
}

/* dup2() support for the standard descriptors: logging redirects stdout and
 * stderr onto a log file by dup2(file_fd, 1/2).  Only newfd 0..2 and an
 * existing oldfd are supported; the target stays owned by its original fd
 * (the caller replaces the redirect before closing it, as logging.c does). */
int hontoh_dev_dup2(int oldfd, int newfd)
{
	struct stat st;

	if (newfd < 0 || newfd > 2) {
		errno = ENOSYS;
		return -1;
	}
	if (oldfd == newfd)
		return newfd;
	if (oldfd < 0 || fstat(oldfd, &st) != 0) {
		errno = EBADF;
		return -1;
	}
	g_redirect[newfd] = oldfd;
	return newfd;
}

int hontoh_dev_lseek(int fd, off_t offset, int whence, off_t *out)
{
	struct dev_fd *d;
	int64_t base, target;

	/* IPC fds (pipes/eventfd, 4096..) ride this hook too (ESPIPE). */
	{
		off_t r;

		if (hontoh_ipc_lseek(fd, offset, whence, &r) == 1) {
			*out = r;
			return 1;
		}
	}
	d = dev_fd_of(fd);
	if (!d)
		return 0;
	switch (d->kind) {
	case K_FB:
	case K_MMC:
		base = d->pos;
		if (d->kind == K_MMC) {
			struct hontoh_sdcard_info info;

			if (whence == SEEK_END &&
			    x1600_sd_get_info(0, &info) == 0 && info.present)
				base = (int64_t)info.capacity_blocks * 512;
		} else if (whence == SEEK_END) {
			base = DEV_FB_PAGES_BYTES;
		}
		switch (whence) {
		case SEEK_SET: base = 0; break;
		case SEEK_CUR: break;
		case SEEK_END: break;
		default:
			errno = EINVAL;
			*out = -1;
			return 1;
		}
		target = base + (int64_t)offset;
		if (target < 0 || target > (int64_t)0x7fffffff) {
			errno = EINVAL;
			*out = -1;
			return 1;
		}
		d->pos = target;
		*out = (off_t)d->pos;
		return 1;
	case K_TEXT:
		/* sysfs/procfs accept seeks; content is re-read per open. */
		*out = offset < 0 ? (off_t)-1 : offset;
		if (offset < 0) {
			errno = EINVAL;
			return 1;
		}
		d->rvalid = 0;	/* seek invalidates the snapshot */
		d->rpos = 0;
		return 1;
	default:
		errno = ESPIPE;
		*out = -1;
		return 1;
	}
}

int hontoh_dev_fsync(int fd, int *rc)
{
	struct dev_fd *d = dev_fd_of(fd);

	if (!d)
		return 0;
	dev_text_flush(d);
	*rc = 0;
	return 1;
}

int hontoh_dev_fstat(int fd, struct stat *st)
{
	struct dev_fd *d;
	const struct dev_node *n;

	/* IPC fds (pipes/eventfd, 4096..) ride this hook too (S_IFIFO). */
	if (hontoh_ipc_fstat(fd, st) == 1)
		return 1;
	d = dev_fd_of(fd);
	if (!d) {
		if (fd >= 0 && fd < 3) {
			memset(st, 0, sizeof(*st));
			st->st_mode = S_IFCHR | 0600;
			st->st_rdev = makedev(4, 64);
			st->st_blksize = 512;
			return 1;
		}
		return 0;
	}
	n = d->node;
	memset(st, 0, sizeof(*st));
	st->st_blksize = 512;
	st->st_uid = 0;
	st->st_gid = 0;
	if (d->kind == K_DIR) {
		st->st_mode = S_IFDIR | 0755;
		st->st_nlink = 2;
		return 1;
	}
	if (n) {
		st->st_rdev = n->rdev;
		switch (d->kind) {
		case K_FB:
			st->st_mode = S_IFCHR | 0600;
			st->st_size = DEV_FB_PAGES_BYTES;
			break;
		case K_MMC: {
			struct hontoh_sdcard_info info;

			st->st_mode = S_IFBLK | 0440;
			if (x1600_sd_get_info(0, &info) == 0 && info.present)
				st->st_size = (off_t)info.capacity_blocks * 512;
			break;
		}
		case K_TEXT:
			st->st_mode = S_IFREG | (n->writable ? 0644 : 0444);
			st->st_size = 0;	/* procfs/sysfs convention */
			break;
		default:
			st->st_mode = S_IFCHR | (d->writable ? 0666 : 0444);
			break;
		}
	}
	return 1;
}

int hontoh_dev_stat(const char *path, struct stat *st)
{
	char norm[96];
	char canon[96];
	const struct dev_node *n;

	if (!path || path[0] != '/' || !st)
		return 0;
	dev_norm(norm, sizeof(norm), path);
	dev_canonicalize(canon, sizeof(canon), norm);

	memset(st, 0, sizeof(*st));
	st->st_blksize = 512;
	st->st_uid = 0;
	st->st_gid = 0;
	if (dev_is_dir_path(canon)) {
		st->st_mode = S_IFDIR | 0755;
		st->st_nlink = 2;
		return 1;
	}
	if (strncmp(canon, "/dev/ttyS", 9) == 0)
		return 0;
	n = dev_find(canon, NULL);
	if (!n)
		return 0;
	st->st_nlink = 1;
	st->st_rdev = n->rdev;
	switch (n->kind) {
	case K_FB:
		st->st_mode = S_IFCHR | 0600;
		st->st_size = DEV_FB_PAGES_BYTES;
		break;
	case K_MMC: {
		struct hontoh_sdcard_info info;

		if (x1600_sd_card_present(0) == 0)
			return 0;	/* node exists only while a card is in the slot */
		st->st_mode = S_IFBLK | 0440;
		if (x1600_sd_get_info(0, &info) == 0 && info.present)
			st->st_size = (off_t)info.capacity_blocks * 512;
		break;
	}
	case K_TEXT:
		st->st_mode = S_IFREG | (n->writable ? 0644 : 0444);
		st->st_size = 0;
		break;
	default:
		st->st_mode = S_IFCHR | (n->writable ? 0666 : 0444);
		break;
	}
	return 1;
}

int hontoh_dev_access(const char *path, int amode)
{
	char norm[96];
	char canon[96];
	const struct dev_node *n;

	if (!path || path[0] != '/')
		return 0;
	dev_norm(norm, sizeof(norm), path);
	dev_canonicalize(canon, sizeof(canon), norm);
	if (dev_is_dir_path(canon))
		return 1;
	if (strncmp(canon, "/dev/ttyS", 9) == 0)
		return 0;
	n = dev_find(canon, NULL);
	if (!n)
		return 0;
	if (n->kind == K_MMC && x1600_sd_card_present(0) == 0)
		return 0;
	if ((amode & W_OK) && !n->writable) {
		errno = EACCES;
		return -1;
	}
	return 1;
}

/* ---- directory streams --------------------------------------------------------- */

static const char *dir_children_of(const char *dirpath)
{
	size_t i;

	for (i = 0; i < sizeof(g_dir_children) / sizeof(g_dir_children[0]); i += 2) {
		if (strcmp(g_dir_children[i], dirpath) == 0)
			return g_dir_children[i + 1];
	}
	return NULL;
}

int hontoh_dev_opendir(const char *path, void **out)
{
	char norm[96];
	char canon[96];
	struct dev_dir *dd;
	int i;

	if (!path || path[0] != '/')
		return 0;
	dev_norm(norm, sizeof(norm), path);
	dev_canonicalize(canon, sizeof(canon), norm);
	if (!dev_is_dir_path(canon))
		return 0;

	for (i = 0; i < DEV_DIR_MAX; i++) {
		if (!g_devdir[i].used)
			break;
	}
	if (i == DEV_DIR_MAX) {
		errno = EMFILE;
		*out = NULL;
		return 1;
	}
	dd = &g_devdir[i];
	memset(dd, 0, sizeof(*dd));
	dd->magic = DEV_DIR_MAGIC;
	dd->used = 1;
	dd->is_task_root = (strcmp(canon, DEV_TASK_DIR) == 0 &&
			    strcmp(norm, "/proc/self/task") == 0);
	snprintf(dd->path, sizeof(dd->path), "%s", canon);
	*out = (DIR *)dd;
	return 1;
}

/* Next child name: from the fixed list, then table entries registered only
 * implicitly, then the dynamic task entry. */
static const char *dev_dir_next(struct dev_dir *dd, char *name, size_t cap)
{
	const char *kids = dir_children_of(dd->path);

	if (dd->is_task_root) {
		if (dd->idx++ == 0) {
			snprintf(name, cap, "%d", (int)tk_get_tid());
			return name;
		}
		return NULL;
	}
	if (kids) {
		const char *p = kids;
		int k = 0;

		while (*p) {
			if (k++ == dd->idx) {
				size_t n = strlen(p);

				if (n >= cap)
					n = cap - 1;
				memcpy(name, p, n);
				name[n] = '\0';
				dd->idx++;
				return name;
			}
			p += strlen(p) + 1;
		}
		return NULL;
	}
	/* Fall back to scanning the node table for direct children. */
	{
		size_t i, dlen = strlen(dd->path);
		int seen = 0;

		for (i = 0; i < sizeof(g_nodes) / sizeof(g_nodes[0]); i++) {
			const char *p = g_nodes[i].path;
			const char *rest;

			if (strncmp(p, dd->path, dlen) != 0 || p[dlen] != '/')
				continue;
			rest = p + dlen + 1;
			if (strchr(rest, '/'))
				continue;	/* deeper level */
			if (seen++ < dd->idx)
				continue;
			snprintf(name, cap, "%s", rest);
			dd->idx = seen;
			return name;
		}
	}
	return NULL;
}

int hontoh_dev_readdir(void *dir, struct dirent **out)
{
	struct dev_dir *dd = (struct dev_dir *)dir;
	char name[64];
	char child[128];

	if (!dd || dd->magic != DEV_DIR_MAGIC || !dd->used) {
		if (dd && dd->magic != DEV_DIR_MAGIC)
			return 0;	/* not ours: let the VFS try */
		errno = EBADF;
		*out = NULL;
		return 1;
	}
	if (!dev_dir_next(dd, name, sizeof(name))) {
		*out = NULL;		/* end of directory, errno preserved */
		return 1;
	}
	*out = &dd->ent;
	memset(*out, 0, sizeof(**out));
	snprintf((*out)->d_name, sizeof((*out)->d_name), "%s", name);
	(*out)->d_ino = 1;
	(*out)->d_off = dd->idx;
	(*out)->d_reclen = (unsigned short)sizeof(struct dirent);
	{
		char canon[sizeof(child)];

		snprintf(child, sizeof(child), "%s/%s", dd->path, name);
		dev_canonicalize(canon, sizeof(canon), child);
		(*out)->d_type = dev_is_dir_path(canon) ? DT_DIR : DT_UNKNOWN;
	}
	return 1;
}

int hontoh_dev_closedir(void *dir, int *rc)
{
	struct dev_dir *dd = (struct dev_dir *)dir;

	if (!dd || dd->magic != DEV_DIR_MAGIC)
		return 0;
	if (!dd->used) {
		errno = EBADF;
		*rc = -1;
		return 1;
	}
	dd->used = 0;
	dd->magic = 0;
	*rc = 0;
	return 1;
}

int hontoh_dev_rewinddir(void *dir)
{
	struct dev_dir *dd = (struct dev_dir *)dir;

	if (!dd || dd->magic != DEV_DIR_MAGIC || !dd->used)
		return 0;
	dd->idx = 0;
	return 1;
}

int hontoh_dev_dirfd(void *dir, int *out)
{
	struct dev_dir *dd = (struct dev_dir *)dir;

	if (!dd || dd->magic != DEV_DIR_MAGIC)
		return 0;
	(void)dd;
	errno = ENOTSUP;	/* synthesized streams have no descriptor */
	*out = -1;
	return 1;
}

int hontoh_dev_fdopendir(int fd, void **out)
{
	if (dev_fd_of(fd) || (fd >= 0 && fd < 3)) {
		errno = ENOTDIR;	/* devices are not directories */
		*out = NULL;
		return 1;
	}
	return 0;
}
