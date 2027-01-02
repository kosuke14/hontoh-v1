/*
 * Wi-Fi/BT radio bring-up for the X1600E (TempoTec V1) - hontoh/wifi.h.
 *
 * What this file does:
 *   1. Power sequencing of the soldered SDIO combo (BCM43430A1 on stock
 *      V1 / AIC8800D40 on X1600EN boards) using the stock pin map and the
 *      bcm_wlbt_power.c timing (LPO on PC26, WL_REG_ON PA19 pulse,
 *      BT_REG_ON PA18, HOST_WAKE_BT PA12 hold, WL_HOST_WAKE PB24 input).
 *   2. SDIO probe + chip identification through
 *      rtos/src/platform/x1600/sdio.c (CMD5/3/7, CCCR/FBR/CIS parse).
 *   3. A hontoh_netif_ops skeleton whose tx/link answer honestly (-1 /
 *      no carrier) until the full WLAN data path is ported.
 *
 * What it does NOT do yet (documented in rtos/docs/WIFI_BT.md):
 *   - firmware download (BCM dhd_sdio RAM download / AIC8800 fmacfw),
 *   - the SDPCM/BusTxn bus protocol and its rx/tx rings,
 *   - WPA (4-way handshake) and scan/assoc ioctls,
 *   - the BT HCI UART transport.
 *
 * Every failure is reported on the UART console and returned; nothing is
 * faked.  Sources: stock module_driver/{cywdhd.v1,aic8800_bsp.v1,
 * v1_wireless_select.sh}, compas kit/modules/bcm_wlbt_power/bcm_wlbt_power.c
 * and kit/modules/soc_utils/soc_utils.c (clk32k_out_o on PC26).
 */

#include <stdint.h>
#include <stddef.h>

#include "hontoh/platform.h"
#include "hontoh/sdio.h"
#include "hontoh/wifi.h"
#include "../platform/x1600/x1600_regs.h"	/* X1600_GPIO_* pin numbers */

/* ---- board pins (cywdhd.v1 / aic8800_bsp.v1) ------------------------------ */

#define WIFI_GPIO_WL_REG_ON	X1600_GPIO_PA(19)
#define WIFI_GPIO_WL_HOST_WAKE	X1600_GPIO_PB(24)
#define WIFI_GPIO_BT_REG_ON	X1600_GPIO_PA(18)
#define WIFI_GPIO_HOST_WAKE_BT	X1600_GPIO_PA(12)
#define WIFI_GPIO_LPO_32K	X1600_GPIO_PC(26)

/* bcm_wlbt_power.c timings. */
#define WIFI_REG_ON_LOW_MS	100u	/* WL_REG_ON low before high */
#define WIFI_REG_ON_SETTLE_MS	10u	/* after high, before SDIO   */
#define WIFI_BT_SETTLE_MS	300u	/* BT_REG_ON high settle     */
#define WIFI_BT_OFF_MS		100u	/* BT_REG_ON low hold        */
#define WIFI_SDIO_PROBE_MS	2000u	/* max wait for the card     */

/* 32 kHz LPO (soc_utils.c: PC26 device function 0 = clk32k_out_o). */
static void wifi_lpo(int on)
{
	x1600_gpio_set_func(WIFI_GPIO_LPO_32K,
			    on ? X1600_GPIO_FUNC_0 : X1600_GPIO_INPUT,
			    X1600_GPIO_PULL_NONE);
}

static void wifi_delay_ms(uint32_t ms)
{
	uint64_t dl = x1600_ost_now_us() + (uint64_t)ms * 1000u;

	while (x1600_ost_now_us() < dl)
		;
}

static void wifi_pins_setup(void)
{
	/* Control pins: WL_REG_ON/HOST_WAKE_BT/BT_REG_ON output low first
	 * (no high pulse while switching direction). */
	x1600_gpio_set_func(WIFI_GPIO_WL_REG_ON, X1600_GPIO_OUTPUT0,
			    X1600_GPIO_PULL_NONE);
	x1600_gpio_set_value(WIFI_GPIO_WL_REG_ON, 0);
	x1600_gpio_set_func(WIFI_GPIO_BT_REG_ON, X1600_GPIO_OUTPUT0,
			    X1600_GPIO_PULL_NONE);
	x1600_gpio_set_value(WIFI_GPIO_BT_REG_ON, 0);
	x1600_gpio_set_func(WIFI_GPIO_HOST_WAKE_BT, X1600_GPIO_OUTPUT0,
			    X1600_GPIO_PULL_NONE);
	x1600_gpio_set_value(WIFI_GPIO_HOST_WAKE_BT, 1); /* keep BT awake */
	x1600_gpio_set_func(WIFI_GPIO_WL_HOST_WAKE, X1600_GPIO_INPUT,
			    X1600_GPIO_PULL_NONE);
}

/* ---- state ------------------------------------------------------------------ */

static uint8_t wifi_inited;
static uint8_t wifi_present;
static uint8_t wifi_kind = HONTOH_WIFI_KIND_NONE;
static char wifi_name_buf[32];

static hontoh_wifi_fw_reader_fn wifi_fw_reader;

/* ---- chip identification ------------------------------------------------------ */

/* Append "xxxx" (hex device id) + NUL at buf, which holds >= 16 bytes. */
static void wifi_name_dev(char *buf, uint32_t off, uint16_t device)
{
	static const char hex[] = "0123456789abcdef";
	uint32_t n;

	for (n = 0u; n < 4u; n++)
		buf[off + n] = hex[(device >> (12u - 4u * n)) & 0xFu];
	buf[off + 4u] = '\0';
}

static void wifi_identify(const struct hontoh_sdio_card *cd)
{
	/* Name carries the family plus the detected SDIO device id; the
	 * exact module variant (AP6212A vs AzureWave) is the module_vendor
	 * byte printed by wifi_report(). */
	switch (cd->vendor) {
	case (uint16_t)SDIO_VENDOR_BROADCOM:
		wifi_kind = HONTOH_WIFI_KIND_BCM;
		wifi_name_buf[0] = 'B';
		wifi_name_buf[1] = 'C';
		wifi_name_buf[2] = 'M';
		wifi_name_buf[3] = '/';
		/* 0xA9A6 = BCM43430A1 (AP6212A/AW-NB372SM class). */
		if (cd->device == 0xA9A6u) {
			wifi_name_buf[4] = '4';
			wifi_name_buf[5] = '3';
			wifi_name_buf[6] = '4';
			wifi_name_buf[7] = '3';
			wifi_name_buf[8] = '0';
			wifi_name_buf[9] = 'A';
			wifi_name_buf[10] = '1';
			wifi_name_buf[11] = '\0';
		} else {
			wifi_name_dev(wifi_name_buf, 4u, cd->device);
		}
		break;
	case (uint16_t)SDIO_VENDOR_AIC:
	case (uint16_t)SDIO_VENDOR_AIC_ALT:
		wifi_kind = HONTOH_WIFI_KIND_AIC;
		wifi_name_buf[0] = 'A';
		wifi_name_buf[1] = 'I';
		wifi_name_buf[2] = 'C';
		wifi_name_buf[3] = '/';
		wifi_name_dev(wifi_name_buf, 4u, cd->device);
		break;
	default:
		wifi_kind = HONTOH_WIFI_KIND_NONE;
		wifi_name_buf[0] = 'S';
		wifi_name_buf[1] = 'D';
		wifi_name_buf[2] = 'I';
		wifi_name_buf[3] = 'O';
		wifi_name_buf[4] = '/';
		wifi_name_dev(wifi_name_buf, 5u, cd->device);
		break;
	}
}

static void wifi_report(const struct hontoh_sdio_card *cd)
{
	static const char hex[] = "0123456789abcdef";
	char line[96];
	uint32_t i = 0u;
	uint32_t v = cd->vendor, d = cd->device;
	uint32_t n;

	/* "wifi: SDIO 02d0:a9a6 fn=N cccr=3.0 module=00 (name)" */
	line[i++] = 'w';
	line[i++] = 'i';
	line[i++] = 'f';
	line[i++] = 'i';
	line[i++] = ':';
	line[i++] = ' ';
	line[i++] = 'S';
	line[i++] = 'D';
	line[i++] = 'I';
	line[i++] = 'O';
	line[i++] = ' ';
	for (n = 0u; n < 4u; n++)
		line[i++] = hex[(v >> (12u - 4u * n)) & 0xFu];
	line[i++] = ':';
	for (n = 0u; n < 4u; n++)
		line[i++] = hex[(d >> (12u - 4u * n)) & 0xFu];
	line[i++] = ' ';
	line[i++] = 'f';
	line[i++] = 'n';
	line[i++] = '0' + (char)cd->fn_count;
	line[i++] = ' ';
	line[i++] = 'c';
	line[i++] = 'c';
	line[i++] = 'c';
	line[i++] = 'r';
	line[i++] = '0' + (char)(cd->cccr_rev & 0x0Fu);
	if (cd->module_vendor != 0u) {
		line[i++] = ' ';
		line[i++] = 'v';
		line[i++] = 'e';
		line[i++] = 'n';
		line[i++] = 'd';
		line[i++] = 'o';
		line[i++] = 'r';
		line[i++] = '=';
		line[i++] = hex[(cd->module_vendor >> 4) & 0xFu];
		line[i++] = hex[cd->module_vendor & 0xFu];
	}
	line[i++] = ' ';
	for (n = 0u; wifi_name_buf[n] != '\0' && i < sizeof(line) - 2u; n++)
		line[i++] = wifi_name_buf[n];
	line[i++] = '\n';
	line[i] = '\0';
	x1600_uart_puts(line);
}

/* ---- firmware assets ------------------------------------------------------------ */

/*
 * HONTOHAS1 firmware layout (rtos/docs/WIFI_BT.md).  Sizes are the stock
 * blob sizes; the rootfs packer stages them only when asked for
 * (RTOS_WIFI_FW=1 in scripts/mk_rtos_rootfs.sh) so the archive does not
 * silently grow before the data path exists.
 */
static const struct hontoh_wifi_firmware wifi_fw_bcm = {
	"/usr/resource/firmware/wifi/bcm/cyw43438-7.46.58.35.bin",
	412471u,	/* stock wifi_bcm/cyw43438-7.46.58.35.bin */
};

static const struct hontoh_wifi_firmware wifi_fw_bcm_nvram = {
	"/usr/resource/firmware/wifi/bcm/nvram_ap6212a.txt",
	1016u,		/* module-dependent; azw372 for AzureWave */
};

static const struct hontoh_wifi_firmware wifi_fw_bcm_bt = {
	"/usr/resource/firmware/wifi/bcm/BCM4343A1_001.002.009.0122.0538.hcd",
	35421u,		/* stock bt_bcm HCD (UART patchram) */
};

static const struct hontoh_wifi_firmware wifi_fw_aic = {
	"/usr/resource/firmware/wifi/aic/fmacfw_8800d80_u02.bin",
	337488u,	/* stock aic8800d40_sdio_fw FMAC firmware */
};

void hontoh_wifi_fw_set_reader(hontoh_wifi_fw_reader_fn reader)
{
	wifi_fw_reader = reader;
}

const struct hontoh_wifi_firmware *hontoh_wifi_fw_info(void)
{
	switch (wifi_kind) {
	case HONTOH_WIFI_KIND_BCM:
		return &wifi_fw_bcm;
	case HONTOH_WIFI_KIND_AIC:
		return &wifi_fw_aic;
	default:
		return 0;
	}
}

const struct hontoh_wifi_firmware *hontoh_wifi_fw_nvram(void)
{
	return wifi_kind == HONTOH_WIFI_KIND_BCM ? &wifi_fw_bcm_nvram : 0;
}

const struct hontoh_wifi_firmware *hontoh_wifi_fw_bt(void)
{
	return wifi_kind == HONTOH_WIFI_KIND_BCM ? &wifi_fw_bcm_bt : 0;
}

/* ---- netif skeleton --------------------------------------------------------------- */

/*
 * Honest placeholder ops: lwIP gets no carrier and no frames from us
 * until the WLAN driver is ported.  tx returns -1 so a stack that is
 * attached by mistake fails loudly instead of blackholing frames.
 */
static int wifi_netif_tx(void *ctx, const uint8_t *frame, size_t len)
{
	(void)ctx;
	(void)frame;
	(void)len;
	return -1;	/* no WLAN data path yet (ENOSYS class) */
}

static int wifi_netif_link(void *ctx)
{
	(void)ctx;
	return 0;	/* no carrier until the firmware + driver live */
}

static uint8_t wifi_netif_ctx;
static const struct hontoh_netif_ops wifi_netif_ops = {
	wifi_netif_tx,
	wifi_netif_link,
	&wifi_netif_ctx,
	{0u, 0u, 0u, 0u, 0u, 0u},	/* MAC unknown until the driver
					 * reads it from nvram/efuse */
};

const struct hontoh_netif_ops *hontoh_wifi_netif(void)
{
	return &wifi_netif_ops;
}

int hontoh_wifi_netif_attach(void)
{
	/* Deliberate ENOSYS: attaching a netif that cannot tx/rx would fake
	 * connectivity to the whole socket layer. */
	return -95;
}

/* ---- lifecycle ---------------------------------------------------------------------- */

int hontoh_wifi_power(int on)
{
	if (on) {
		wifi_lpo(1);
		/* WL_REG_ON: 100 ms low pulse, then high (bcm_wlbt_power
		 * wl_reg_on_pulse()). */
		x1600_gpio_set_value(WIFI_GPIO_WL_REG_ON, 0);
		wifi_delay_ms(WIFI_REG_ON_LOW_MS);
		x1600_gpio_set_value(WIFI_GPIO_WL_REG_ON, 1);
		wifi_delay_ms(WIFI_REG_ON_SETTLE_MS);
		return 0;
	}

	x1600_gpio_set_value(WIFI_GPIO_WL_REG_ON, 0);
	wifi_lpo(0);
	return 0;
}

int hontoh_wifi_bt_power(int on)
{
	if (on) {
		wifi_lpo(1);
		x1600_gpio_set_value(WIFI_GPIO_BT_REG_ON, 1);
		wifi_delay_ms(WIFI_BT_SETTLE_MS);
		return 0;
	}

	wifi_lpo(0);
	x1600_gpio_set_value(WIFI_GPIO_BT_REG_ON, 0);
	wifi_delay_ms(WIFI_BT_OFF_MS);
	return 0;
}

int hontoh_wifi_init(void)
{
	struct hontoh_sdio_card card;
	uint64_t dl;
	int ret = -1;

	if (wifi_inited && wifi_present)
		return 0;

	wifi_pins_setup();
	(void)hontoh_wifi_power(1);
	if (x1600_sdio_host_init() != 0) {
		x1600_uart_puts("wifi: msc0 host init failed\n");
		goto fail;
	}

	/* The chip needs a moment after WL_REG_ON; poll the probe bounded
	 * instead of one blind attempt (v1_wireless_select waits 5 s). */
	dl = x1600_ost_now_us() + (uint64_t)WIFI_SDIO_PROBE_MS * 1000u;
	for (;;) {
		ret = x1600_sdio_probe(&card);
		if (ret == 0 && card.present)
			break;
		if (x1600_ost_now_us() >= dl)
			break;
		/* Retry from a clean controller state. */
		(void)x1600_sdio_host_reset();
		wifi_delay_ms(50u);
	}

	if (ret != 0 || !card.present) {
		x1600_uart_puts("wifi: no SDIO radio detected on msc0\n");
		goto fail;
	}

	wifi_identify(&card);
	wifi_report(&card);
	wifi_inited = 1u;
	wifi_present = 1u;
	return 0;

fail:
	wifi_inited = 0u;
	wifi_present = 0u;
	wifi_kind = HONTOH_WIFI_KIND_NONE;
	(void)hontoh_wifi_power(0);
	x1600_sdio_host_release();
	return -1;
}

int hontoh_wifi_present(void)
{
	return wifi_present ? 1 : 0;
}

int hontoh_wifi_kind(void)
{
	return wifi_kind;
}

const char *hontoh_wifi_name(void)
{
	return wifi_kind == HONTOH_WIFI_KIND_NONE ? "none" : wifi_name_buf;
}

uint16_t hontoh_wifi_vendor(void)
{
	const struct hontoh_sdio_card *cd = x1600_sdio_card();

	return (wifi_present && cd->present) ? cd->vendor : 0u;
}

uint16_t hontoh_wifi_device(void)
{
	const struct hontoh_sdio_card *cd = x1600_sdio_card();

	return (wifi_present && cd->present) ? cd->device : 0u;
}

int hontoh_wifi_start(void)
{
	if (!wifi_present && hontoh_wifi_init() != 0)
		return -1;

	/* Firmware download (BCM dhd_sdio RAM download via the SB window on
	 * function 1, or AIC8800 fmacfw) plus the SDPCM data path are not
	 * ported yet - see rtos/docs/WIFI_BT.md.  Nothing is attached to
	 * lwIP from here, so the stack keeps its offline semantics. */
	(void)wifi_fw_reader;
	return -95;
}

int hontoh_wifi_stop(void)
{
	(void)hontoh_wifi_bt_power(0);
	(void)hontoh_wifi_power(0);
	x1600_sdio_host_release();
	wifi_inited = 0u;
	wifi_present = 0u;
	wifi_kind = HONTOH_WIFI_KIND_NONE;
	return 0;
}
