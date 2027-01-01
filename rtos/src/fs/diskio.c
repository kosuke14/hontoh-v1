/*
 * Hontoh RTOS - FatFs low-level disk I/O (diskio) + OS-dependent glue.
 *
 * Physical drive mapping (see rtos/include/hontoh/sd.h):
 *   pdrv 0 -> X1600_SD_TF   (MSC1, microSD card)
 *   pdrv 1 -> X1600_SD_WIFI (MSC0, AIC8800/Broadcom SDIO - not usable as a
 *             block device yet; reported as STA_NOINIT so FatFs never mounts
 *             logical drive "1:").
 *
 * No Linux/POSIX dependency: all I/O goes through the x1600_sd_* driver and
 * the freestanding heap (rtos/src/runtime/heap.c).  Interrupts are never
 * disabled across SD I/O - the driver is called from task context only and
 * serialised by the VFS mutex in rtos/src/fs/vfs.c.
 */

#include <stdint.h>
#include <stddef.h>
#include "ff.h"
#include "diskio.h"
#include "hontoh/sd.h"

/* Freestanding runtime heap (rtos/src/runtime/heap.c); declared locally as
 * in rtos/src/runtime/stdlib2.c - <stdlib.h> is not included on purpose. */
extern void *malloc(size_t size);
extern void free(void *ptr);

/* ---- Physical drive -> slot mapping ------------------------------------ */

static const int drive_slot[2] = { X1600_SD_TF, X1600_SD_WIFI };

/* Cached status per physical drive (STA_* bits).  Card presence is only
 * re-probed in disk_initialize(); removal is later reported as a disk error
 * through the read/write path. */
static DSTATUS drive_status[2] = { STA_NOINIT | STA_NODISK,
				   STA_NOINIT | STA_NODISK };

/* Scratch sector for unaligned buffer handling (single sector at a time).
 * Safe: every call into FatFs holds the VFS mutex, so there is never more
 * than one in-flight disk access. */
static uint32_t align_buf[512 / sizeof(uint32_t)];

/* Return the SD slot for a physical drive number, or -1 if unsupported. */
static int drv_slot(BYTE pdrv)
{
	if (pdrv >= (BYTE)(sizeof(drive_slot) / sizeof(drive_slot[0])))
		return -1;
	return drive_slot[pdrv];
}

/* ---- Disk status / initialisation --------------------------------------- */

DSTATUS disk_status(BYTE pdrv)
{
	if (pdrv >= (BYTE)(sizeof(drive_status) / sizeof(drive_status[0])))
		return STA_NOINIT | STA_NODISK;
	return drive_status[pdrv];
}

DSTATUS disk_initialize(BYTE pdrv)
{
	int slot = drv_slot(pdrv);
	struct hontoh_sdcard_info info;

	if (slot < 0) {
		/* Unsupported physical drive (e.g. WIFI SDIO for now). */
		drive_status[pdrv] = STA_NOINIT | STA_NODISK;
		return drive_status[pdrv];
	}

	if (!x1600_sd_card_present(slot)) {
		drive_status[pdrv] = STA_NOINIT | STA_NODISK;
		return drive_status[pdrv];
	}

	drive_status[pdrv] = STA_NOINIT;
	if (x1600_sd_init(slot) != 0)
		return drive_status[pdrv];	/* init failed: stays STA_NOINIT */
	if (x1600_sd_get_info(slot, &info) != 0 || info.capacity_blocks == 0)
		return drive_status[pdrv];

	drive_status[pdrv] = 0;		/* ready */
	return 0;
}

/* ---- Data transfer ------------------------------------------------------ */

/* SD/DMA needs word-aligned buffers; pass through aligned requests and
 * bounce unaligned ones one sector at a time through the scratch buffer. */

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
	int slot = drv_slot(pdrv);
	LBA_t i;

	if (slot < 0)
		return RES_PARERR;
	if (count == 0)
		return RES_OK;
	/* FF_LBA64: the 32-bit SD driver API caps addressable sectors. */
	if (sector > (LBA_t)0xFFFFFFFFu ||
	    (LBA_t)(uint32_t)((LBA_t)0xFFFFFFFFu - sector) < (LBA_t)(count - 1))
		return RES_PARERR;

	if (((uintptr_t)buff & 3u) == 0) {
		if (x1600_sd_read_blocks(slot, (uint32_t)sector, count, buff) != 0)
			return RES_ERROR;
		return RES_OK;
	}

	for (i = 0; i < (LBA_t)count; i++) {
		if (x1600_sd_read_blocks(slot, (uint32_t)(sector + i), 1,
					 align_buf) != 0)
			return RES_ERROR;
		{
			const uint8_t *src = (const uint8_t *)align_buf;
			uint8_t *dst = buff + (size_t)i * 512u;
			size_t n;
			for (n = 0; n < 512u; n++)
				dst[n] = src[n];
		}
	}
	return RES_OK;
}

#if !FF_FS_READONLY
DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
	int slot = drv_slot(pdrv);
	LBA_t i;

	if (slot < 0)
		return RES_PARERR;
	if (count == 0)
		return RES_OK;
	if (sector > (LBA_t)0xFFFFFFFFu ||
	    (LBA_t)(uint32_t)((LBA_t)0xFFFFFFFFu - sector) < (LBA_t)(count - 1))
		return RES_PARERR;

	if (((uintptr_t)buff & 3u) == 0) {
		if (x1600_sd_write_blocks(slot, (uint32_t)sector, count,
					  buff) != 0)
			return RES_ERROR;
		return RES_OK;
	}

	for (i = 0; i < (LBA_t)count; i++) {
		{
			const uint8_t *src = buff + (size_t)i * 512u;
			uint8_t *dst = (uint8_t *)align_buf;
			size_t n;
			for (n = 0; n < 512u; n++)
				dst[n] = src[n];
		}
		if (x1600_sd_write_blocks(slot, (uint32_t)(sector + i), 1,
					  align_buf) != 0)
			return RES_ERROR;
	}
	return RES_OK;
}
#endif /* !FF_FS_READONLY */

/* ---- Misc functions ------------------------------------------------------ */

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
	int slot = drv_slot(pdrv);
	struct hontoh_sdcard_info info;

	switch (cmd) {
	case CTRL_SYNC:
		/* x1600_sd_write_blocks() completes synchronously. */
		return slot >= 0 ? RES_OK : RES_PARERR;

	case GET_SECTOR_COUNT:
		if (slot < 0 || drive_status[pdrv] & STA_NOINIT)
			return RES_NOTRDY;
		if (x1600_sd_get_info(slot, &info) != 0)
			return RES_ERROR;
		*(LBA_t *)buff = (LBA_t)info.capacity_blocks;
		return RES_OK;

	case GET_SECTOR_SIZE:
		*(WORD *)buff = 512;
		return slot >= 0 ? RES_OK : RES_PARERR;

	case GET_BLOCK_SIZE:
		*(DWORD *)buff = 8;	/* typical SD erase block, in sectors */
		return RES_OK;

	case CTRL_TRIM:
		return RES_OK;		/* accepted, no-op */

	case CTRL_POWER:
	case CTRL_LOCK:
	case CTRL_EJECT:
	case CTRL_FORMAT:
	case MMC_GET_TYPE:
	case MMC_GET_CSD:
	case MMC_GET_CID:
	case MMC_GET_OCR:
	case MMC_GET_SDSTAT:
		return RES_PARERR;	/* not supported */

	default:
		return RES_PARERR;
	}
}

/* ---- OS-dependent functions required by the configuration ---------------- */

#if FF_USE_LFN == 3	/* Dynamic memory allocation for LFN working buffers */

void *ff_memalloc(UINT msize)
{
	return malloc((size_t)msize);
}

void ff_memfree(void *mblock)
{
	free(mblock);
}

#endif /* FF_USE_LFN == 3 */

#if !FF_FS_READONLY && !FF_FS_NORTC

/* No RTC driver in this phase: fixed timestamp 2027-01-01 00:00:00.
 * When the platform layer grows an RTC, replace the body here only. */
DWORD get_fattime(void)
{
	/* Bit layout: 31-25 year (0 = 1980), 24-21 month, 20-16 mday,
	 * 15-11 hour, 10-5 minute, 4-0 second/2. */
	return ((DWORD)(2027 - 1980) << 25) | ((DWORD)1 << 21) |
	       ((DWORD)1 << 16);
}

#endif /* !FF_FS_READONLY && !FF_FS_NORTC */
