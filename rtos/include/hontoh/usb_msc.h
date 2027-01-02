#ifndef HONTOH_USB_MSC_H
#define HONTOH_USB_MSC_H

/*
 * Hontoh RTOS - USB Mass Storage (BOT) gadget class (rtos/src/drivers/
 * usb_msc.c over rtos/src/platform/x1600/usb_dwc2.c).
 *
 * Exports the TF card (or a caller-supplied backing store) as a USB mass
 * storage device - the native replacement for the stock firmware's
 * configfs mass-storage gadget (sonix-player/src/system/device/usb.c,
 * VID 0x32BB / PID 0x0101, "HiBy" / "TempoTec V1").
 *
 * SD-card sharing, important: the default backend reads/writes TF slot 0
 * through x1600_sd_read_blocks()/x1600_sd_write_blocks() under its own
 * µITRON mutex, but it does NOT (and cannot) stop the local filesystem.
 * Exactly like the stock firmware - which unmounts the card before
 * exporting it (usbexport.c) - the player must pause all local SD users
 * (playback from the card, library scans, writes) before
 * hontoh_usb_msc_start() and keep them paused until stop.  Driver-level
 * races are impossible (the VFS and this backend each hold a mutex), but
 * two owners of one FAT volume corrupt its metadata logically.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Backing storage.  All callbacks run in the USB task context (never in
 * an interrupt).  Sector size is fixed at 512 bytes.  read/write return 0
 * on success, negative on I/O error (the class then fails the command
 * with a MEDIUM ERROR sense).  capacity returns 0 and fills `blocks` with
 * the 512-byte sector count, or a negative error when no medium is
 * present (commands then fail with NOT READY / ASC 0x3A).
 */
struct hontoh_usb_msc_backend {
	void *ctx;
	int (*read)(void *ctx, uint32_t lba, uint32_t count, void *buf);
	int (*write)(void *ctx, uint32_t lba, uint32_t count, const void *buf);
	int (*capacity)(void *ctx, uint32_t *blocks);
};

/*
 * Bring the USB controller up (if needed), register the mass-storage
 * class and soft-connect.  Callers must have paused local SD users first
 * (see above).  Returns 0 or a negative error.  Idempotent while running.
 */
int hontoh_usb_msc_start(void);

/* Soft-disconnect and unregister the class.  Callers may resume local SD
 * users once this returns (and the card, if it was ejected by the host,
 * was verified by the host itself). */
int hontoh_usb_msc_stop(void);

/* 1 while a host has configured the gadget (mass storage in use). */
int hontoh_usb_msc_active(void);

/* 1 after the host ejected the medium (START STOP UNIT, LoEj=1 Start=0).
 * The player can watch this to decide when local users may resume. */
int hontoh_usb_msc_ejected(void);

/*
 * Replace the backing storage (e.g. a RAM disk, the NAND assetfs image,
 * a partition range).  Pass NULL to restore the TF-slot-0 default.  Only
 * allowed while the gadget is not active; returns -1 (and changes
 * nothing) otherwise.
 */
int hontoh_usb_msc_set_backend(const struct hontoh_usb_msc_backend *be);

#ifdef __cplusplus
}
#endif

#endif /* HONTOH_USB_MSC_H */
