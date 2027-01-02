#ifndef HONTOH_SDIO_H
#define HONTOH_SDIO_H

#include <stddef.h>
#include <stdint.h>

/*
 * Hontoh RTOS - SDIO host for the X1600E Wi-Fi radio (hontoh/sdio.h).
 *
 * Slot: MSC0 @ 0x13450000, 4-bit bus on PB12..PB17 (stock dts "msc0-pin"
 * 4bit_f0), non-removable (soc_msc.sh: msc0_cd_method=manual), max 50 MHz.
 * The microSD slot (MSC1) is served by rtos/src/drivers/sd.c and is not
 * touched by any entry point below.
 *
 * Protocol level (SDIO Simplified Spec 3.00):
 *   CMD5  IO_SEND_OP_COND      card detection + OCR (R4, like R3)
 *   CMD3  SEND_RELATIVE_ADDR   RCA (R6)
 *   CMD7  SELECT_CARD          select the card (R1)
 *   CMD52 IO_RW_DIRECT         single register read/write (R5, like R1)
 *   CMD53 IO_RW_EXTENDED       FIFO byte/block transfers (R5 + data)
 *
 * Power sequencing of the radio module itself (WL_REG_ON/BT_REG_ON/LPO)
 * lives in the chip layer (rtos/src/drivers/wifi_probe.c); this layer only
 * drives the host controller and the SDIO bus.  All waits are bounded by
 * x1600_ost_now_us() deadlines; every operation can be retried after
 * x1600_sdio_host_reset() (controller reset + clock restore).
 *
 * Block/byte counts handed to the CMD53 helpers are moved through the 32-bit
 * MSC FIFO PIO-style; the wire length is exact (the final partial FIFO word
 * is zero-padded on writes and masked on reads), matching the stock
 * module_drivers PIO behaviour.
 */

#define X1600_SDIO_FN_MAX	8	/* functions 0..7 (0 = CCCR) */

/* SDIO standard vendor IDs seen on the V1 radios. */
#define SDIO_VENDOR_BROADCOM	0x02D0u		/* BCM43430A1 (AP6212A)   */
#define SDIO_VENDOR_AIC		0xC8A1u		/* AIC8800D40             */
#define SDIO_VENDOR_AIC_ALT	0x5449u		/* AIC8800D40 (alternate) */

/* Highest data function number of the radios we must bring up. */
#define X1600_SDIO_FUNC_BT_HS	1
#define X1600_SDIO_FUNC_WLAN	2

struct hontoh_sdio_fn {
	uint8_t	 num;		/* 1..7                              */
	uint8_t	 interface;	/* FBR standard interface code       */
	uint8_t	 enabled;	/* IOE bit set (IOR seen by caller)  */
	uint8_t	 ready;		/* IOR bit after enable              */
	uint16_t blksize;	/* programmed block size             */
	uint16_t max_blksize;	/* FBR maximum (10 bits)             */
	uint32_t cis_ptr;	/* FBR CIS tuple pointer (0 = none)  */
	uint16_t vendor;	/* CISTPL_MANFID (function CIS)      */
	uint16_t device;
};

struct hontoh_sdio_card {
	int	 present;	/* CMD5 answered                     */
	int	 wide;		/* 4-bit bus negotiated              */
	int	 hs;		/* CCCR EHS set, clock raised        */
	uint32_t rca;
	uint32_t ocr;		/* CMD5 response (bit31 busy, bit27 memory) */
	uint8_t	 cccr_rev;	/* CCCR/FMA revision (low nibble)    */
	uint8_t	 sdio_rev;	/* SDIO spec revision                */
	uint8_t	 fn_count;	/* number of I/O functions (CMD5 OCR
				 * bits 30:28, kernel mmc core rule) */
	uint16_t vendor;	/* common CIS CISTPL_MANFID vendor   */
	uint16_t device;	/* common CIS CISTPL_MANFID device   */
	uint8_t	 module_vendor;	/* common CIS CISTPL_VEND_SPEC (0x81)
				 * first byte: 0x01 = AzureWave module,
				 * 0 = AP6212A (cywdhd "chipvendor") */
	uint32_t cis_ptr;	/* common CIS pointer (CCCR 0x09..0x0b) */
	struct hontoh_sdio_fn fn[X1600_SDIO_FN_MAX];
};

/* ---- host lifecycle ---------------------------------------------------- */

/* Gate + pinmux + controller reset at the 400 kHz identification clock.
 * Idempotent; also stages the bus pull-ups. */
int x1600_sdio_host_init(void);

/* Controller reset only (after a transfer error); keeps clock/width. */
int x1600_sdio_host_reset(void);

/* Release the bus: pins driven low (chip is unpowered at driver level). */
void x1600_sdio_host_release(void);

/* ---- card probe / identity ------------------------------------------------ */

/* CMD5 + CMD3 + CMD7, CCCR/FBR parse, common + function CIS MANFID.
 * The card must be powered (WL_REG_ON) and x1600_sdio_host_init() done. */
int x1600_sdio_probe(struct hontoh_sdio_card *out);

/* Last probe result (static storage; NULL before the first probe). */
const struct hontoh_sdio_card *x1600_sdio_card(void);

/* ---- CCCR / FBR byte access (CMD52) ---------------------------------------- */

/* fn 0 = CCCR, 1..7 = function FBR space. */
int x1600_sdio_read_byte(uint8_t fn, uint32_t addr, uint8_t *val);
int x1600_sdio_write_byte(uint8_t fn, uint32_t addr, uint8_t val);
/* RAW: write `val`, read back the post-write value into *old (may be NULL). */
int x1600_sdio_rw_byte(uint8_t fn, uint32_t addr, uint8_t val, uint8_t *old);

/* ---- FIFO transfers (CMD53) -------------------------------------------------- */

/*
 * len bytes between the function register window at `addr` and `buf`.
 * incr_addr: 1 = increment across bytes/blocks, 0 = fixed window (FIFO).
 * Byte mode is used while len <= max_blksize and len is not a multiple of
 * the block size; block mode otherwise (stock sdio block sizes: 64/512).
 * Any len 1..512 is legal; larger needs block mode (multiple of blksize).
 */
int x1600_sdio_read(uint8_t fn, uint32_t addr, void *buf, uint32_t len,
		    int incr_addr);
int x1600_sdio_write(uint8_t fn, uint32_t addr, const void *buf, uint32_t len,
		     int incr_addr);

/* ---- function / bus management ------------------------------------------- */

int x1600_sdio_fn_enable(uint8_t fn, int on);	/* CCCR IOE, wait IOR   */
int x1600_sdio_fn_blocksize(uint8_t fn, uint32_t blksz); /* FBR blksize  */
int x1600_sdio_bus_width(int wide);		/* CCCR IF + host 4-bit */
int x1600_sdio_highspeed(int on);		/* CCCR EHS + 50 MHz    */

/* SDIO spec 4.4 card reset (CCCR ABORT RES bit) for a wedged chip. */
int x1600_sdio_card_reset(void);

/* ---- card interrupt --------------------------------------------------------- */

/* 1 when the card asserts the interrupt line (DAT1) - MSC0 IFLG bit 7.
 * The CCCR-level per-function pending bits (CCCR INT_PENDING 0x05,
 * bit N = function N) come from x1600_sdio_irq_pending(); enable is
 * x1600_sdio_irq_enable() (sets the fn bit + master enable bit 0). */
int x1600_sdio_dat1_assert(void);
void x1600_sdio_dat1_clear(void);
int x1600_sdio_irq_pending(uint8_t fn);
int x1600_sdio_irq_enable(uint8_t fn, int on);

#endif /* HONTOH_SDIO_H */
