#ifndef HONTOH_WIFI_H
#define HONTOH_WIFI_H

#include <stddef.h>
#include <stdint.h>

#include "hontoh/netif.h"

/*
 * Hontoh RTOS - Wi-Fi/BT radio bring-up (hontoh/wifi.h).
 *
 * Board facts (stock module_driver/cywdhd.v1, compas bcm_wlbt_power.c,
 * aic8800_bsp.v1):
 *   - The radio is a soldered SDIO combo on MSC0 (rtos/src/platform/x1600/
 *     sdio.c).  Stock V1 (X1600E) = Broadcom BCM43430A1 (cywdhd); the
 *     X1600EN variant can carry an AIC8800D40.  This layer auto-detects.
 *   - wlan_reg_on    = PA19 (WL_REG_ON, active high)
 *   - wlan_wake_host = PB24 (WL_HOST_WAKE, in, active high; OOB IRQ later)
 *   - bt_reg_on      = PA18 (BT_REG_ON, active high)
 *   - host_wake_bt   = PA12 (BT_WAKE, held high while BT is powered)
 *   - 32 kHz LPO     = PC26 device function 0 (clk32k_out_o)
 *
 * Power sequencing is the stock one (bcm_wlbt_power.c):
 *   Wi-Fi on : LPO enable, WL_REG_ON low 100 ms then high, SDIO probe.
 *   Wi-Fi off: WL_REG_ON low, LPO disable.
 *   BT on    : LPO enable, BT_REG_ON high, 300 ms settle.
 *   BT off   : LPO disable, BT_REG_ON low, 100 ms.
 *
 * The full WLAN data path (firmware download, SDPCM/BusTxn protocol, WPA)
 * is NOT ported yet: hontoh_wifi_start() answers -95 (ENOSYS) and the
 * netif tx/link ops report -1 / no-carrier honestly.  See
 * rtos/docs/WIFI_BT.md for the ported/unported split.
 */

#define HONTOH_WIFI_KIND_NONE	0
#define HONTOH_WIFI_KIND_BCM	1	/* Broadcom/cywbdhd (stock V1)   */
#define HONTOH_WIFI_KIND_AIC	2	/* AIC8800D40 (X1600EN variant)  */

/* Bring-up: LPO + WL_REG_ON + SDIO probe + chip identification.
 * Returns 0 when a radio answered, -1 when nothing was detected. */
int hontoh_wifi_init(void);

/* 1 after a successful hontoh_wifi_init() (or a chip that stayed). */
int hontoh_wifi_present(void);

/* HONTOH_WIFI_KIND_* of the detected chip. */
int hontoh_wifi_kind(void);

/* Human-readable chip/module name ("BCM43430A1/AP6212A", "AIC8800D40",
 * "none").  Never NULL. */
const char *hontoh_wifi_name(void);

/* Detected SDIO identity (vendor/device from the common CIS MANFID). */
uint16_t hontoh_wifi_vendor(void);
uint16_t hontoh_wifi_device(void);

/* Wi-Fi-side power (WL_REG_ON + LPO; keeps the SDIO probe state). */
int hontoh_wifi_power(int on);

/* Bluetooth-side power (BT_REG_ON + LPO + HOST_WAKE_BT hold). */
int hontoh_wifi_bt_power(int on);

/* ---- firmware assets ------------------------------------------------------ */

struct hontoh_wifi_firmware {
	const char *path;	/* assetfs/vfs path of the fw blob       */
	uint32_t size;		/* bytes, 0 when the file is not staged */
};

/* The firmware set the detected chip needs (NULL before a probe).
 * Paths follow the /usr/resource/firmware/wifi/... HONTOHAS1 layout in
 * rtos/docs/WIFI_BT.md; size is the packaged blob size (0 when the
 * archive does not carry the file yet). */
const struct hontoh_wifi_firmware *hontoh_wifi_fw_info(void);

/* BCM extras: the module-specific nvram table and the BT patchram HCD
 * (BCM only; NULL otherwise). */
const struct hontoh_wifi_firmware *hontoh_wifi_fw_nvram(void);
const struct hontoh_wifi_firmware *hontoh_wifi_fw_bt(void);

/* Reader hook for the firmware loader (filled by the fs layer; returns
 * the byte count read or <0).  The blob is read in chunks, not mapped. */
typedef int (*hontoh_wifi_fw_reader_fn)(const char *path, uint32_t off,
					void *buf, uint32_t len);
void hontoh_wifi_fw_set_reader(hontoh_wifi_fw_reader_fn reader);

/* ---- netif interface (skeleton until the WLAN driver is ported) ------------ */

/* tx/link ops instance: tx answers -1 (no data path), link answers 0
 * (no carrier) - honest until the full driver lands. */
const struct hontoh_netif_ops *hontoh_wifi_netif(void);

/* Attaches the Wi-Fi netif to lwIP ("wl0"); -95 (ENOSYS) until the
 * WLAN driver is ported - never a fake success. */
int hontoh_wifi_netif_attach(void);

/* ---- lifecycle -------------------------------------------------------------- */

/* Full start: init() + firmware load + WLAN data path.  Answers -95
 * (ENOSYS) with the probe state left intact. */
int hontoh_wifi_start(void);

/* Power the radio off and forget the probe state. */
int hontoh_wifi_stop(void);

#endif /* HONTOH_WIFI_H */
