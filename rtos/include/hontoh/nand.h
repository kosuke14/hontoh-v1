#ifndef HONTOH_NAND_H
#define HONTOH_NAND_H

/*
 * Hontoh RTOS - X1600E SFC (Serial Flash Controller) SPI-NAND driver.
 *
 * Bare-metal port of the Ingenic U-Boot jz_sfc_v2 NAND path
 * (u-boot/drivers/mtd/devices/jz_sfc_v2/{jz_sfc_nand,jz_sfc_common}.c and
 * nand_device files) to the RTOS platform layer.  Implemented in
 * rtos/src/platform/x1600/sfc_nand.c; only the read side is implemented
 * (program/erase were not ported - the driver exists to serve the
 * read-only HONTOHAS1 asset archive, see rtos/docs/ASSETS.md).
 *
 * Facts taken from the SDK / stock firmware:
 *   - SFC registers at physical 0x13440000 (stock dts sfc@0x13440000),
 *     accessed through the kseg1 uncached window.
 *   - CPM gate CLKGR0 bit 2 (CLK_GATE_SFC, set-to-disable polarity);
 *     SFC clock from CPM_SFCCDR (0x74): mux [31:30] (0=APLL 1=MPLL
 *     2=EPLL 3=extal 24 MHz), CE bit 27, busy bit 28, stop bit 29,
 *     divider bits [7:0] = value + 1.  U-Boot x1600_base_common.h runs
 *     the flash at CONFIG_SFC_NAND_RATE 200 MHz and the stock dts agrees
 *     (sfc-init-frequency 200 MHz, max 400 MHz).
 *   - Pins PC17..PC22, UAE function 0 (stock dts "sfc-pin" group
 *     sfc-pc: pins 0x11..0x16 of gpc, pinmux-funcsel 0; the cloner
 *     config's "sfc,pc17-22,2" third field does not match the dts and
 *     the dts is what the stock kernel applied).
 *   - SPI-NAND geometry comes from the chip's parameter table after a
 *     0x9F (RDID) identification; erase block 128 KiB, page 2/4 KiB.
 *   - Main data is read through the chip's internal ECC (feature 0xB0
 *     bit 0 enabled at init); the driver reports the corrected-bit
 *     count and fails with -EIO on uncorrectable (EBADMSG) pages.
 *   - All waits are polling loops bounded by x1600_ost_now_us(); no
 *     interrupts are used (stock dts SFC IRQ 7 stays unused).
 *
 * All functions are idempotent/serialisation-neutral: callers (the VFS)
 * hold their own lock across calls.  init() may be called repeatedly.
 *
 * Return conventions: 0 on success, negative -Exxx style value on error
 * (-EIO = 5, -ENODEV = 19, -ENOMEM = 12, -EINVAL = 22, -ETIME = 62).
 * Read functions never return partial success: on error the buffer
 * content is undefined.
 */

#include <stddef.h>
#include <stdint.h>

/* Error codes (errno values; errno.h is not included on purpose so this
 * header stays usable from fully freestanding TUs). */
#define XNAND_EINVAL	(-22)
#define XNAND_ENOMEM	(-12)
#define XNAND_EIO	(-5)
#define XNAND_ENODEV	(-19)
#define XNAND_ETIME	(-62)

/*
 * Bring up the SFC controller, identify the SPI-NAND chip and enable its
 * internal ECC.  Returns 0 (already initialised or success) or a
 * negative error.  Idempotent; safe to call before the VFS exists.
 */
int x1600_nand_init(void);

/* 1 when x1600_nand_init() succeeded, 0 otherwise. */
int x1600_nand_ready(void);

/*
 * Geometry of the detected chip (all in bytes / pages).  Any output
 * pointer may be NULL.  Before a successful init everything is 0.
 *   page_size      - NAND main-area page size (2048 or 4096)
 *   pages_per_block - erase block size / page size (64 for 128 KiB)
 *   total_pages    - whole flash / page size
 */
void x1600_nand_info(uint32_t *page_size, uint32_t *pages_per_block,
		     uint32_t *total_pages);

uint32_t x1600_nand_page_size(void);	/* 0 before init            */
uint32_t x1600_nand_block_size(void);	/* erase size, e.g. 131072  */
uint32_t x1600_nand_oob_size(void);	/* spare bytes per page     */
uint64_t x1600_nand_total_size(void);	/* raw capacity, bytes      */

/* JEDEC id bytes from identification: (manufacturer << 16) | device. */
uint32_t x1600_nand_id(void);
/* Chip name from the parameter table ("GD5F1GQ4UB", ...). */
const char *x1600_nand_name(void);

/*
 * Read one full page.  `main` (page_size bytes) receives the ECC-corrected
 * main data; `oob` (oob_size bytes) receives the raw spare area.  Either
 * pointer may be NULL to skip that part.  Returns 0, a positive value
 * equal to the number of ECC-corrected bit errors, or a negative error
 * (-EIO for an uncorrectable page).  Raw spare bytes are not ECC covered.
 */
int x1600_nand_page_read(uint32_t page, void *main, void *oob);

/*
 * Raw byte-offset read (page-wise, ECC on).  byte_off is an absolute
 * flash byte offset (main area only - the OOB is not mapped into this
 * address space).  len may be arbitrary; reads never cross a page
 * internally in a way the caller can observe.  Returns 0 or a negative
 * error (-EIO on uncorrectable ECC, -EINVAL when the range exceeds the
 * chip).
 */
int x1600_nand_read(uint32_t byte_off, void *buf, size_t len);

/*
 * 1 when the erase block containing byte_off is factory-marked bad
 * (OOB byte 0 of the block's first page != 0xFF), 0 when good or when
 * the check cannot be performed.
 */
int x1600_nand_block_isbad(uint32_t byte_off);

/*
 * Program one page (up to page_size bytes) at a page-aligned byte offset.
 * The rest of the page is padded with 0xFF.  Only used for the small OTA
 * boot-selector marker; returns 0 or a negative error (-EIO on program
 * failure / uncorrectable readback).
 */
int x1600_nand_write_page(uint32_t byte_off, const void *buf, size_t len);

/* Erase the 128 KiB block containing byte_off (must be block-aligned). */
int x1600_nand_erase_block(uint32_t byte_off);

#endif /* HONTOH_NAND_H */
