/*
 * X1600E SDIO host (MSC0) for the Wi-Fi/BT radio, bare-metal PIO driver.
 *
 * The host management (clock gate, PB12..PB17 pinmux, controller reset,
 * CPM MSC0CDR programming, error recovery) is shared with the memory-card
 * layer: rtos/src/platform/x1600/msc.c owns slot 1 = MSC0 and its internal
 * API is used from here with the same duplicated-prototype convention as
 * rtos/src/drivers/sd.c (no private header by design).
 *
 * Everything SDIO-specific lives here.  Protocol details follow the kernel
 * SDIO core that the stock radio drivers sit on (drivers/mmc/core/sdio*.c
 * + include/linux/mmc/sdio.h of the X1600 SDK):
 *   - CMD5 IO_SEND_OP_COND: R4 OCR; bits [30:28] = number of I/O functions,
 *     bit 27 = memory present, bit 31 = ready.  A card that never answers
 *     CMD5 is "no radio".
 *   - CMD52 IO_RW_DIRECT: R5 response payload [15] COM_CRC_ERROR,
 *     [14] ILLEGAL_COMMAND, [11] ERROR, [9] FUNCTION_NUMBER,
 *     [8] OUT_OF_RANGE, [7:0] data.  RAW flag = arg bit 27.
 *   - CMD53 IO_RW_EXTENDED: arg bit 27 = block mode, bit 26 = increment,
 *     bits [8:0] = byte count (byte mode, 0 = 512) or block count
 *     (block mode, 0 = 512).
 *   - IO_ENABLE/IO_READY/INT_ENABLE/INT_PENDING (CCCR 0x02..0x05):
 *     bit N = function N (kernel writes 1 << func->num); INT_ENABLE bit 0
 *     is the master interrupt enable.
 *   - FBR base = 0x100 * fn: interface code at +0x00 (+0x01 when 0x0F),
 *     CIS pointer at +0x09 (3 bytes), block size (current) at +0x10 (2
 *     bytes).  The function's MAXIMUM block size comes from its CIS
 *     CISTPL_FUNCE (TPLFE_MAX_BLK_SIZE, body bytes 12..13), not the FBR.
 *   - CCCR_IF (0x07): bits [1:0] bus width (0x02 = 4-bit), bit 7 = CD
 *     pull-up disable.  CCCR_SPEED (0x13): bit 0 SHS = supports high
 *     speed, bit 1 EHS = enable high speed.
 *
 * Register map and programming order sources:
 *   - SDK module_drivers/drivers/mmc/host/ingenic_mmc.{c,h,reg.h}
 *   - compas kit/modules/soc_msc/soc_msc.c (IRQ_SDIO = IFLG bit 7, CMD53
 *     CRC-error retry at 50 MHz, PIO final-word handling)
 *   - Stock soc_msc.sh: msc0 4-bit, max 50 MHz, manual detect, no SDIO
 *     clock kept between commands.
 *
 * Data-phase completion after CMD53 writes follows the stock driver: the
 * transfer-done flag is awaited, the (optional) card busy period is only
 * given a short bounded window - the next command is started either way,
 * exactly as the stock PIO path completes a request without waiting.
 */

#include <stdint.h>
#include <stddef.h>

#include "hontoh/platform.h"
#include "hontoh/sdio.h"
#include "x1600_regs.h"

/* ---- internal MSC0 host API (implemented in rtos/src/platform/x1600/msc.c) -- */

#define X1600_MSC_OK		0
#define X1600_MSC_EIO		(-1)
#define X1600_MSC_ETIMEOUT	(-2)
#define X1600_MSC_ECRC		(-3)
#define X1600_MSC_ENODEV	(-4)

int x1600_msc_setup(int slot);
int x1600_msc_card_present(int slot);
int x1600_msc_power(int slot, int on);
int x1600_msc_set_clock(int slot, uint32_t hz);
int x1600_msc_set_bus_width(int slot, int bits);
int x1600_msc_recovery(int slot);

/* MSC slot 1 = the Wi-Fi SDIO host (X1600_SD_WIFI); slot 0 = TF (MSC1). */
#define SDIO_SLOT		1

/* ---- controller registers (see msc.c for the full map) ---------------------- */

#define SDIO_MSC0_BASE		0x13450000u

#define MSC_CTRL	0x00u
#define MSC_STAT	0x04u
#define MSC_CLKRT	0x08u
#define MSC_CMDAT	0x0Cu
#define MSC_RESTO	0x10u
#define MSC_RDTO	0x14u
#define MSC_BLKLEN	0x18u
#define MSC_NOB		0x1Cu
#define MSC_IMASK	0x24u
#define MSC_IFLG	0x28u
#define MSC_CMD		0x2Cu
#define MSC_ARG		0x30u
#define MSC_RES		0x34u
#define MSC_RXFIFO	0x38u
#define MSC_TXFIFO	0x3Cu
#define MSC_LPM		0x40u

#define CTRL_RESET		(1u << 3)
#define CTRL_START_OP		(1u << 2)

#define STAT_IS_RESETTING	(1u << 15)
#define STAT_PRG_DONE		(1u << 13)
#define STAT_DATA_TRAN_DONE	(1u << 12)
#define STAT_END_CMD_RES	(1u << 11)
#define STAT_DATA_FIFO_FULL	(1u << 7)
#define STAT_DATA_FIFO_EMPTY	(1u << 6)
#define STAT_CRC_RES_ERR	(1u << 5)
#define STAT_CRC_READ_ERROR	(1u << 4)
#define STAT_CRC_WRITE_ERROR	(3u << 2)
#define STAT_TO_RES		(1u << 1)
#define STAT_TO_READ		(1u << 0)
#define STAT_ERROR_MASK		0x3Fu
/* CRC_READ_ERROR and CRC_RES_ERR: the CMD53 glitches the stock driver
 * retries (compas soc_msc.c "cmd53 crc error, retry"). */
#define STAT_READ_CRC_ERR	(STAT_CRC_READ_ERROR | STAT_CRC_RES_ERR)

#define CMDAT_BUS_WIDTH_1BIT	(0u << 9)
#define CMDAT_BUS_WIDTH_4BIT	(2u << 9)
#define CMDAT_INIT		(1u << 7)
#define CMDAT_BUSY		(1u << 6)
#define CMDAT_WRITE_READ	(1u << 4)
#define CMDAT_DATA_EN		(1u << 3)
#define CMDAT_RESP_NONE		(0u << 0)
#define CMDAT_RESP_R1		(1u << 0)	/* R1/R5/R6/R7 */
#define CMDAT_RESP_R3		(3u << 0)	/* R3/R4 (OCR) */

#define LPM_DRV_SEL_RISING	(2u << 30)	/* sample at rising edge  */
#define LPM_LPM			(1u << 0)	/* low power between ops  */

#define IFLG_SDIO_IRQ		(1u << 7)	/* card asserts DAT1 */

static volatile uint32_t *sio_reg(uint32_t off)
{
	return x1600_reg32(SDIO_MSC0_BASE + off);
}

static uint32_t sio_rd(uint32_t off)
{
	return *sio_reg(off);
}

static void sio_wr(uint32_t off, uint32_t v)
{
	*sio_reg(off) = v;
}

/* ---- host state (touched only from driver tasks, no ISR yet) ----------------- */

static uint8_t sio_inited;
static uint8_t sio_width4;
static uint32_t sio_clk_hz;
static struct hontoh_sdio_card sio_card;

/* ---- timeouts ---------------------------------------------------------------- */

#define SDIO_CMD_TIMEOUT_US	200000u		/* response wait          */
#define SDIO_BUSY_TIMEOUT_US	1000000u	/* card busy window       */
#define SDIO_WRITE_IDLE_US	10000u		/* PRG_DONE grace window  */
#define SDIO_OCR_POLL_US	1000000u	/* CMD5 ready poll        */
#define SDIO_ENABLE_TIMEOUT_US	1000000u	/* IOE -> IOR (CIS value can
						 * ask for up to 1 s)     */

#define SDIO_US_PER_BYTE(clk)	(8000000u / ((clk) ? (clk) : 400000u) + 1u)

static int sio_expired(uint64_t deadline)
{
	return x1600_ost_now_us() >= deadline;
}

/* Classify STAT error bits the same way msc.c does. */
static int sio_stat_error(uint32_t stat)
{
	if ((stat & STAT_ERROR_MASK) == 0u)
		return X1600_MSC_OK;
	if (stat & (STAT_TO_RES | STAT_TO_READ))
		return X1600_MSC_ETIMEOUT;
	return X1600_MSC_ECRC;
}

static int sio_wait_stat(uint32_t bits, uint32_t timeout_us)
{
	uint64_t dl = x1600_ost_now_us() + timeout_us;

	for (;;) {
		uint32_t stat = sio_rd(MSC_STAT);

		if ((stat & STAT_ERROR_MASK) != 0u)
			return sio_stat_error(stat);
		if ((stat & bits) != 0u)
			return X1600_MSC_OK;
		if (sio_expired(dl))
			return X1600_MSC_ETIMEOUT;
	}
}

/* Pull the 32-bit response payload (R1/R5/R6: wire bits 39:8) out of the
 * 16-bit RES FIFO; identical to msc.c's short-response path. */
static uint32_t sio_read_resp(void)
{
	uint32_t res = sio_rd(MSC_RES);
	uint32_t v = res << 24;

	res = sio_rd(MSC_RES);
	v |= res << 8;
	res = sio_rd(MSC_RES);
	v |= res & 0xFFu;
	return v;
}

/* ---- command engine ----------------------------------------------------------- */

/*
 * opcode/arg/resp: 0 = none, 1 = R1/R5/R6 (32-bit, CRC checked),
 * 3 = R3/R4 (OCR, no CRC check).  Returns X1600_MSC_*; *resp holds the
 * 32-bit payload.  No data phase - see sio_cmd_data().
 */
static int sio_cmd(uint32_t opcode, uint32_t arg, uint32_t resp_type,
		   uint32_t *resp)
{
	uint32_t cmdat;
	int ret;

	switch (resp_type) {
	case 3u:
		cmdat = CMDAT_RESP_R3;
		break;
	case 1u:
		cmdat = CMDAT_RESP_R1;
		break;
	default:
		cmdat = CMDAT_RESP_NONE;
		break;
	}
	if (opcode == 0u)
		cmdat |= CMDAT_INIT;	/* 74/80 clocks: go-idle after power */

	sio_wr(MSC_IFLG, 0xFFFFFFFFu);	/* drop stale event flags */
	sio_wr(MSC_CMD, opcode);
	sio_wr(MSC_ARG, arg);
	sio_wr(MSC_CMDAT, cmdat);
	sio_wr(MSC_CTRL, CTRL_START_OP);

	ret = sio_wait_stat(STAT_END_CMD_RES, SDIO_CMD_TIMEOUT_US);
	if (ret != X1600_MSC_OK) {
		x1600_msc_recovery(SDIO_SLOT);
		return ret;
	}

	if (resp != 0)
		*resp = sio_read_resp();
	sio_wr(MSC_IFLG, 0xFFFFFFFFu);
	return X1600_MSC_OK;
}

/* PIO read of `total` bytes (byte-granular; final word masked). */
static int sio_pio_read(uint32_t total, uint8_t *p)
{
	uint32_t upb = SDIO_US_PER_BYTE(sio_clk_hz);
	uint32_t done = 0u;
	uint64_t dl = x1600_ost_now_us() + (uint64_t)total * upb + 500000u;

	while (done < total) {
		uint32_t word, n, i;
		uint32_t stat = sio_rd(MSC_STAT);

		if ((stat & STAT_ERROR_MASK) != 0u)
			return sio_stat_error(stat);
		if ((stat & STAT_DATA_FIFO_EMPTY) != 0u) {
			if (sio_expired(dl))
				return X1600_MSC_ETIMEOUT;
			continue;
		}

		word = sio_rd(MSC_RXFIFO);
		n = total - done;
		if (n > 4u)
			n = 4u;
		for (i = 0u; i < n; i++)
			p[done + i] = (uint8_t)(word >> (8u * i));
		done += n;
	}
	return X1600_MSC_OK;
}

/* PIO write of `total` bytes (byte-granular; final word zero-padded,
 * the controller sends exactly BLKLEN*NOB bytes - stock behaviour). */
static int sio_pio_write(uint32_t total, const uint8_t *p)
{
	uint32_t upb = SDIO_US_PER_BYTE(sio_clk_hz);
	uint32_t done = 0u;
	uint64_t dl = x1600_ost_now_us() + (uint64_t)total * upb + 500000u;

	while (done < total) {
		uint32_t word = 0u, n, i;
		uint32_t stat = sio_rd(MSC_STAT);

		if ((stat & STAT_ERROR_MASK) != 0u)
			return sio_stat_error(stat);
		if ((stat & STAT_DATA_FIFO_FULL) != 0u) {
			if (sio_expired(dl))
				return X1600_MSC_ETIMEOUT;
			continue;
		}

		n = total - done;
		if (n > 4u)
			n = 4u;
		for (i = 0u; i < n; i++)
			word |= (uint32_t)p[done + i] << (8u * i);
		sio_wr(MSC_TXFIFO, word);
		done += 4u;	/* FIFO is 32-bit wide */
	}
	return X1600_MSC_OK;
}

/*
 * Command with a data phase (CMD53).  blksz: block size (block mode) or the
 * byte length (byte mode); blocks: block count (block mode, 0 = 512) or 1
 * (byte mode).  The card gets exactly blksz*blocks bytes on the wire.
 */
static int sio_cmd_data(uint32_t opcode, uint32_t arg, int is_write,
			uint32_t blksz, uint32_t blocks, void *buf)
{
	uint32_t total = blksz * blocks;
	uint32_t cmdat = CMDAT_RESP_R1;
	int ret;

	if (total == 0u || buf == 0)
		return X1600_MSC_EIO;

	sio_wr(MSC_RDTO, 0xFFFFFFu);
	sio_wr(MSC_NOB, blocks);
	sio_wr(MSC_BLKLEN, blksz);

	cmdat |= CMDAT_DATA_EN;
	if (is_write)
		cmdat |= CMDAT_WRITE_READ;
	cmdat |= (sio_width4 ? CMDAT_BUS_WIDTH_4BIT : CMDAT_BUS_WIDTH_1BIT);

	sio_wr(MSC_IFLG, 0xFFFFFFFFu);
	sio_wr(MSC_CMD, opcode);
	sio_wr(MSC_ARG, arg);
	sio_wr(MSC_CMDAT, cmdat);
	sio_wr(MSC_CTRL, CTRL_START_OP);

	ret = sio_wait_stat(STAT_END_CMD_RES, SDIO_CMD_TIMEOUT_US);
	if (ret != X1600_MSC_OK) {
		x1600_msc_recovery(SDIO_SLOT);
		return ret;
	}
	(void)sio_read_resp();
	sio_wr(MSC_IFLG, 0xFFFFFFFFu);

	ret = is_write ? sio_pio_write(total, (const uint8_t *)buf)
		       : sio_pio_read(total, (uint8_t *)buf);
	if (ret == X1600_MSC_OK) {
		/* Transfer end; for writes give the card a short bounded
		 * busy window (PRG_DONE) but never stall on it - the stock
		 * PIO path completes without waiting at all. */
		ret = sio_wait_stat(STAT_DATA_TRAN_DONE,
				    (uint32_t)((uint64_t)total *
					       SDIO_US_PER_BYTE(sio_clk_hz) +
					       SDIO_BUSY_TIMEOUT_US));
		if (ret == X1600_MSC_OK && is_write)
			(void)sio_wait_stat(STAT_PRG_DONE, SDIO_WRITE_IDLE_US);
	}

	if (ret != X1600_MSC_OK)
		x1600_msc_recovery(SDIO_SLOT);
	else
		sio_wr(MSC_IFLG, 0xFFFFFFFFu);

	return ret;
}

/* ---- host lifecycle ----------------------------------------------------------- */

int x1600_sdio_host_init(void)
{
	if (x1600_msc_setup(SDIO_SLOT) != X1600_MSC_OK)
		return -1;
	sio_width4 = 0u;
	sio_clk_hz = 400000u;
	sio_inited = 1u;
	return 0;
}

int x1600_sdio_host_reset(void)
{
	if (!sio_inited)
		return -1;
	if (x1600_msc_recovery(SDIO_SLOT) != X1600_MSC_OK)
		return -1;
	return 0;
}

void x1600_sdio_host_release(void)
{
	uint32_t i;

	/* Drive the bus low while the radio is unpowered (same hold the
	 * memory-card layer applies to its slot power-off). */
	for (i = 0u; i < 6u; i++) {
		uint32_t pin = X1600_GPIO_PB(12) + i;

		x1600_gpio_set_func(pin, X1600_GPIO_OUTPUT0,
				    X1600_GPIO_PULL_NONE);
	}
	sio_inited = 0u;
	sio_width4 = 0u;
	sio_clk_hz = 0u;
	sio_card.present = 0;
}

/* ---- clock helper ------------------------------------------------------------ */

static void sio_set_clock(uint32_t hz)
{
	if (x1600_msc_set_clock(SDIO_SLOT, hz) == X1600_MSC_OK)
		sio_clk_hz = hz;
}

/* ---- card probe ----------------------------------------------------------------- */

/* CMD5: IO_SEND_OP_COND.  Returns the OCR response (R4) or <0. */
static int sio_cmd5(uint32_t arg, uint32_t *ocr)
{
	return sio_cmd(5u, arg, 3u, ocr);
}

/* CMD3: SEND_RELATIVE_ADDR (R6). */
static int sio_cmd3(uint32_t *rca)
{
	uint32_t resp = 0u;
	int ret;

	ret = sio_cmd(3u, 0u, 1u, &resp);
	if (ret != X1600_MSC_OK)
		return ret;
	*rca = resp >> 16;
	return X1600_MSC_OK;
}

/* CMD7: select the card (R1). */
static int sio_cmd7(uint32_t rca)
{
	uint32_t resp = 0u;

	return sio_cmd(7u, rca << 16, 1u, &resp);
}

/* ---- CMD52 ------------------------------------------------------------------------ */

/*
 * Command 52 argument: [31] R/W, [30:28] function, [27] RAW,
 * [25:9] register address, [7:0] write data.  R5 response payload:
 * [15] COM_CRC_ERROR, [14] ILLEGAL_COMMAND, [11] ERROR,
 * [9] FUNCTION_NUMBER, [8] OUT_OF_RANGE, [7:0] data.
 */
static int sio_cmd52(uint32_t fn, uint32_t addr, uint8_t val, int write,
		     int raw, uint8_t *out)
{
	uint32_t arg, resp = 0u;
	int ret;

	arg = (write ? 0x80000000u : 0u) | (fn << 28) |
	      (raw ? 0x08000000u : 0u) | ((addr & 0x1FFFFu) << 9) |
	      (write ? (uint32_t)val : 0u);

	ret = sio_cmd(52u, arg, 1u, &resp);
	if (ret != X1600_MSC_OK)
		return ret;

	if (resp & (1u << 15))	/* COM_CRC_ERROR */
		return X1600_MSC_ECRC;
	if (resp & (1u << 14))	/* ILLEGAL_COMMAND */
		return X1600_MSC_EIO;
	if (resp & (1u << 11))	/* ERROR */
		return X1600_MSC_EIO;
	if (resp & (1u << 9))	/* FUNCTION_NUMBER */
		return X1600_MSC_EIO;
	if (resp & (1u << 8))	/* OUT_OF_RANGE */
		return X1600_MSC_EIO;

	if (out != 0)
		*out = (uint8_t)(resp & 0xFFu);
	return X1600_MSC_OK;
}

int x1600_sdio_read_byte(uint8_t fn, uint32_t addr, uint8_t *val)
{
	if (!sio_inited || fn > 7u || val == 0)
		return -1;
	return sio_cmd52(fn, addr, 0u, 0, 0, val) == X1600_MSC_OK ? 0 : -1;
}

int x1600_sdio_write_byte(uint8_t fn, uint32_t addr, uint8_t val)
{
	if (!sio_inited || fn > 7u)
		return -1;
	return sio_cmd52(fn, addr, val, 1, 0, 0) == X1600_MSC_OK ? 0 : -1;
}

int x1600_sdio_rw_byte(uint8_t fn, uint32_t addr, uint8_t val, uint8_t *old)
{
	uint8_t got = 0u;
	int ret;

	if (!sio_inited || fn > 7u)
		return -1;
	ret = sio_cmd52(fn, addr, val, 1, 1, &got);
	if (ret != X1600_MSC_OK)
		return -1;
	if (old != 0)
		*old = got;
	return 0;
}

/* ---- CMD53 FIFO transfers --------------------------------------------------------- */

/*
 * Command 53 argument: [31] R/W, [30:28] function, [27] block mode,
 * [26] increment address, [25:9] register address, [8:0] count
 * (byte mode: bytes, 0 = 512; block mode: blocks, 0 = 512).
 */
static int sio_cmd53(uint32_t fn, uint32_t addr, int write, int incr,
		     uint32_t blksz, uint32_t blocks, void *buf)
{
	uint32_t arg;
	int ret;

	arg = (write ? 0x80000000u : 0u) | (fn << 28) |
	      ((blocks > 1u) ? 0x08000000u : 0u) |
	      (incr ? 0x04000000u : 0u) | ((addr & 0x1FFFFu) << 9);

	if (blocks > 1u)
		arg |= (blocks == 512u) ? 0u : blocks;
	else
		arg |= (blksz == 512u) ? 0u : blksz;

	ret = sio_cmd_data(53u, arg, write, blksz, blocks, buf);
	if (ret == X1600_MSC_ECRC && (sio_rd(MSC_STAT) & STAT_READ_CRC_ERR)) {
		/* Occasional CMD53 read CRC glitch at 50 MHz (stock driver
		 * retries it once). */
		ret = sio_cmd_data(53u, arg, write, blksz, blocks, buf);
	}
	return ret;
}

static int sio_transfer(uint8_t fn, uint32_t addr, void *buf, uint32_t len,
			int incr, int write)
{
	uint32_t blk = sio_card.fn[fn].blksize;
	uint32_t maxbs = 512u;

	if (!sio_inited || fn == 0u || fn > 7u || buf == 0 || len == 0u)
		return -1;

	if (blk != 0u && blk < maxbs)
		maxbs = blk;

	/* Block mode: multiple of the programmed function block size,
	 * up to 512 blocks (count field 0 encodes 512). */
	if (blk >= 4u && len > maxbs && (len % blk) == 0u) {
		uint32_t blocks = len / blk;

		if (blocks > 512u)
			return -1;
		if (sio_cmd53(fn, addr, write, incr, blk, blocks, buf)
		    != X1600_MSC_OK)
			return -1;
		return (int)len;
	}

	/* Byte mode: any count 1..512 in one transfer (count 0 = 512). */
	if (len <= 512u) {
		if (sio_cmd53(fn, addr, write, incr, len, 1u, buf)
		    != X1600_MSC_OK)
			return -1;
		return (int)len;
	}

	return -1;
}

int x1600_sdio_read(uint8_t fn, uint32_t addr, void *buf, uint32_t len,
		    int incr_addr)
{
	return sio_transfer(fn, addr, buf, len, incr_addr, 0);
}

int x1600_sdio_write(uint8_t fn, uint32_t addr, const void *buf, uint32_t len,
		     int incr_addr)
{
	return sio_transfer(fn, addr, (void *)buf, len, incr_addr, 1);
}

/* ---- CIS parsing ---------------------------------------------------------------- */

static int sio_rd24(uint8_t fn, uint32_t addr, uint32_t *val)
{
	uint8_t b[3];
	uint32_t i;

	for (i = 0u; i < 3u; i++) {
		if (sio_cmd52(fn, addr + i, 0u, 0, 0, &b[i]) != X1600_MSC_OK)
			return -1;
	}
	*val = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16);
	return 0;
}

#define SDIO_TPL_MANFID		0x20u	/* manufacturer + product id */
#define SDIO_TPL_FUNCE		0x22u	/* function extension        */
#define SDIO_TPL_VEND_SPEC	0x81u	/* vendor specific           */
#define SDIO_TPL_END		0xFFu

/*
 * Walk a CIS tuple chain in `fn`'s register space starting at `start`:
 * MANFID -> vendor/device; VEND_SPEC -> first body byte (the BCM module
 * marker: 0x01 = AzureWave, else AP6212A); FUNCE -> TPLFE_MAX_BLK_SIZE
 * (body bytes 12..13) when `max_blk` is given.  Bounded to 256 tuples.
 */
static void sio_parse_cis(uint8_t fn, uint32_t start, uint16_t *vendor,
			  uint16_t *device, uint8_t *vspec0,
			  uint16_t *max_blk)
{
	uint32_t addr = start;
	uint32_t guard;

	if (start == 0u || start >= 0x1FFFFu)
		return;

	for (guard = 0u; guard < 256u; guard++) {
		uint8_t code = 0u, link = 0u;
		uint32_t body;
		uint32_t i;

		if (sio_cmd52(fn, addr, 0u, 0, 0, &code) != X1600_MSC_OK)
			return;
		if (code == SDIO_TPL_END)
			return;
		if (sio_cmd52(fn, addr + 1u, 0u, 0, 0, &link) != X1600_MSC_OK)
			return;
		if (link == SDIO_TPL_END)
			return;
		body = addr + 2u;

		if (code == SDIO_TPL_MANFID && link >= 4u &&
		    vendor != 0 && *vendor == 0u) {
			uint8_t b[4];

			for (i = 0u; i < 4u; i++) {
				if (sio_cmd52(fn, body + i, 0u, 0, 0,
					      &b[i]) != X1600_MSC_OK)
					return;
			}
			*vendor = (uint16_t)(b[0] | ((uint16_t)b[1] << 8));
			*device = (uint16_t)(b[2] | ((uint16_t)b[3] << 8));
		} else if (code == SDIO_TPL_VEND_SPEC && link >= 1u &&
			   vspec0 != 0 && *vspec0 == 0u) {
			(void)sio_cmd52(fn, body, 0u, 0, 0, vspec0);
		} else if (code == SDIO_TPL_FUNCE && link >= 14u &&
			   max_blk != 0 && *max_blk == 0u) {
			uint8_t b[2];

			if (sio_cmd52(fn, body + 12u, 0u, 0, 0, &b[0])
			    == X1600_MSC_OK &&
			    sio_cmd52(fn, body + 13u, 0u, 0, 0, &b[1])
			    == X1600_MSC_OK)
				*max_blk = (uint16_t)(b[0] |
						      ((uint16_t)b[1] << 8));
		}

		addr = body + link;
		if (addr >= 0x1FFFFu)
			return;
	}
}

/* ---- FBR / function management ------------------------------------------------- */

#define SDIO_FBR_BASE(fn)	(((uint32_t)(fn)) * 0x100u)
#define SDIO_FBR_STD_IF		0x00u
#define SDIO_FBR_STD_IF_EXT	0x01u
#define SDIO_FBR_CIS		0x09u
#define SDIO_FBR_BLKSIZE	0x10u

/* CCCR registers */
#define SDIO_CCCR_CCCR		0x00u
#define SDIO_CCCR_SDIO_REV	0x01u
#define SDIO_CCCR_IO_ENABLE	0x02u
#define SDIO_CCCR_IO_READY	0x03u
#define SDIO_CCCR_INT_ENABLE	0x04u
#define SDIO_CCCR_INT_PENDING	0x05u
#define SDIO_CCCR_ABORT		0x06u
#define SDIO_CCCR_IF		0x07u
#define SDIO_CCCR_CAPS		0x08u
#define SDIO_CCCR_CIS		0x09u
#define SDIO_CCCR_SPEED		0x13u

/* Kernel mapping: bit N = function N (1 << func->num); INT_ENABLE
 * bit 0 is the master interrupt enable. */
#define SDIO_FN_BIT(fn)		(1u << (fn))
#define SDIO_INT_MASTER_BIT	0x01u

#define SDIO_IF_WIDTH_4BIT	0x02u
#define SDIO_IF_CD_DISABLE	0x80u	/* DAT3 pull-up disable    */
#define SDIO_SPEED_SHS		0x01u	/* supports high speed     */
#define SDIO_SPEED_EHS		0x02u	/* enable high speed       */

int x1600_sdio_fn_enable(uint8_t fn, int on)
{
	uint8_t ioe = 0u, ior = 0u;
	uint64_t dl;

	if (!sio_inited || fn == 0u || fn > 7u)
		return -1;

	if (sio_cmd52(0u, SDIO_CCCR_IO_ENABLE, 0u, 0, 0, &ioe)
	    != X1600_MSC_OK)
		return -1;

	if (on) {
		if (ioe & SDIO_FN_BIT(fn))
			return 0;	/* already enabled */
		ioe |= SDIO_FN_BIT(fn);
	} else {
		if ((ioe & SDIO_FN_BIT(fn)) == 0u)
			return 0;
		ioe &= (uint8_t)~SDIO_FN_BIT(fn);
	}

	if (sio_cmd52(0u, SDIO_CCCR_IO_ENABLE, ioe, 1, 0, 0) != X1600_MSC_OK)
		return -1;

	if (!on) {
		sio_card.fn[fn].enabled = 0u;
		sio_card.fn[fn].ready = 0u;
		return 0;
	}

	/* Wait for the function to report ready (kernel: func->enable_timeout,
	 * up to 1 s for SDIO >= 1.1 cards). */
	dl = x1600_ost_now_us() + SDIO_ENABLE_TIMEOUT_US;
	for (;;) {
		if (sio_cmd52(0u, SDIO_CCCR_IO_READY, 0u, 0, 0, &ior)
		    != X1600_MSC_OK)
			return -1;
		if (ior & SDIO_FN_BIT(fn))
			break;
		if (sio_expired(dl))
			return -1;
	}

	sio_card.fn[fn].enabled = 1u;
	sio_card.fn[fn].ready = 1u;
	return 0;
}

int x1600_sdio_fn_blocksize(uint8_t fn, uint32_t blksz)
{
	uint16_t maxbs;

	if (!sio_inited || fn == 0u || fn > 7u)
		return -1;
	if (blksz == 0u || blksz > 512u)
		return -1;

	maxbs = sio_card.fn[fn].max_blksize;
	if (maxbs != 0u && blksz > maxbs)
		blksz = maxbs;

	/* FBR block size (10 bits, two registers) - kernel sdio_io.c. */
	if (sio_cmd52(fn, SDIO_FBR_BASE(fn) + SDIO_FBR_BLKSIZE,
		      (uint8_t)(blksz & 0xFFu), 1, 0, 0) != X1600_MSC_OK)
		return -1;
	if (sio_cmd52(fn, SDIO_FBR_BASE(fn) + SDIO_FBR_BLKSIZE + 1u,
		      (uint8_t)((blksz >> 8) & 0x03u), 1, 0, 0) != X1600_MSC_OK)
		return -1;

	sio_card.fn[fn].blksize = (uint16_t)blksz;
	return 0;
}

int x1600_sdio_bus_width(int wide)
{
	uint8_t if_ctrl = 0u;

	if (!sio_inited)
		return -1;

	if (wide) {
		if (sio_cmd52(0u, SDIO_CCCR_IF, 0u, 0, 0, &if_ctrl)
		    != X1600_MSC_OK)
			return -1;
		/* 4-bit; leave CD pull-up enabled here (kernel does that
		 * separately via sdio_disable_cd()). */
		if_ctrl = (uint8_t)((if_ctrl & ~0x03u) | SDIO_IF_WIDTH_4BIT);
		if (sio_cmd52(0u, SDIO_CCCR_IF, if_ctrl, 1, 0, 0)
		    != X1600_MSC_OK)
			return -1;
		sio_width4 = 1u;
		x1600_msc_set_bus_width(SDIO_SLOT, 4);
	} else {
		if (sio_cmd52(0u, SDIO_CCCR_IF, 0u, 0, 0, &if_ctrl)
		    == X1600_MSC_OK) {
			if_ctrl = (uint8_t)(if_ctrl & ~0x03u);
			(void)sio_cmd52(0u, SDIO_CCCR_IF, if_ctrl, 1, 0, 0);
		}
		sio_width4 = 0u;
		x1600_msc_set_bus_width(SDIO_SLOT, 1);
	}
	sio_card.wide = sio_width4 ? 1 : 0;
	return 0;
}

int x1600_sdio_highspeed(int on)
{
	uint8_t speed = 0u;

	if (!sio_inited)
		return -1;
	if (sio_cmd52(0u, SDIO_CCCR_SPEED, 0u, 0, 0, &speed) != X1600_MSC_OK)
		return -1;

	if (on) {
		if ((speed & SDIO_SPEED_SHS) == 0u)
			return -1;	/* card cannot do high speed */
		speed |= SDIO_SPEED_EHS;
		if (sio_cmd52(0u, SDIO_CCCR_SPEED, speed, 1, 0, 0)
		    != X1600_MSC_OK)
			return -1;
		sio_set_clock(50000000u);
		sio_card.hs = 1;
	} else {
		speed &= (uint8_t)~SDIO_SPEED_EHS;
		(void)sio_cmd52(0u, SDIO_CCCR_SPEED, speed, 1, 0, 0);
		sio_set_clock(25000000u);
		sio_card.hs = 0;
	}
	return 0;
}

/* ---- card interrupt -------------------------------------------------------------- */

int x1600_sdio_dat1_assert(void)
{
	return (sio_rd(MSC_IFLG) & IFLG_SDIO_IRQ) ? 1 : 0;
}

void x1600_sdio_dat1_clear(void)
{
	sio_wr(MSC_IFLG, IFLG_SDIO_IRQ);
}

/* CCCR-level per-function pending bits (poll; fn 1..7). */
int x1600_sdio_irq_pending(uint8_t fn)
{
	uint8_t pend = 0u;

	if (!sio_inited || fn == 0u || fn > 7u)
		return -1;
	if (sio_cmd52(0u, SDIO_CCCR_INT_PENDING, 0u, 0, 0, &pend)
	    != X1600_MSC_OK)
		return -1;
	return (pend & SDIO_FN_BIT(fn)) ? 1 : 0;
}

int x1600_sdio_irq_enable(uint8_t fn, int on)
{
	uint8_t ien = 0u;

	if (!sio_inited || fn == 0u || fn > 7u)
		return -1;
	if (sio_cmd52(0u, SDIO_CCCR_INT_ENABLE, 0u, 0, 0, &ien)
	    != X1600_MSC_OK)
		return -1;
	if (on)
		ien |= (uint8_t)(SDIO_FN_BIT(fn) | SDIO_INT_MASTER_BIT);
	else
		ien &= (uint8_t)~SDIO_FN_BIT(fn);
	if (sio_cmd52(0u, SDIO_CCCR_INT_ENABLE, ien, 1, 0, 0) != X1600_MSC_OK)
		return -1;
	return 0;
}

/* SDIO spec 4.4 card reset: write RES bit (0x08) to CCCR ABORT. */
int x1600_sdio_card_reset(void)
{
	if (!sio_inited)
		return -1;
	if (sio_cmd52(0u, SDIO_CCCR_ABORT, 0x08u, 1, 0, 0) != X1600_MSC_OK)
		return -1;
	return 0;
}

/* ---- FBR scan + probe -------------------------------------------------------------- */

/* Scan the FBRs of functions 1..count: interface code (FBR+0x00, or
 * FBR+0x01 when 0x0F), CIS pointer (FBR+0x09) and the function CIS. */
static void sio_scan_fbrs(struct hontoh_sdio_card *cd, uint8_t count)
{
	uint8_t fn;

	for (fn = 1u; fn <= count && fn <= 7u; fn++) {
		uint32_t base = SDIO_FBR_BASE(fn);
		uint8_t iface = 0u, ext = 0u;
		uint32_t cis = 0u;
		struct hontoh_sdio_fn *f = &cd->fn[fn];

		if (sio_cmd52(fn, base + SDIO_FBR_STD_IF, 0u, 0, 0, &iface)
		    != X1600_MSC_OK)
			continue;
		if ((iface & 0x0Fu) == 0x0Fu) {
			if (sio_cmd52(fn, base + SDIO_FBR_STD_IF_EXT, 0u, 0, 0,
				      &ext) != X1600_MSC_OK)
				continue;
			iface = (uint8_t)(ext & 0x0Fu);
		} else {
			iface = (uint8_t)(iface & 0x0Fu);
		}

		(void)sio_rd24(fn, base + SDIO_FBR_CIS, &cis);

		f->num = fn;
		f->interface = iface;
		f->cis_ptr = cis;
		f->vendor = 0u;
		f->device = 0u;
		f->max_blksize = 0u;
		if (cis != 0u)
			sio_parse_cis(fn, cis, &f->vendor, &f->device, 0,
				      &f->max_blksize);
	}
}

int x1600_sdio_probe(struct hontoh_sdio_card *out)
{
	struct hontoh_sdio_card *cd = &sio_card;
	uint32_t ocr = 0u, rca = 0u;
	uint64_t dl;
	uint8_t rev = 0u;
	uint8_t i, fn_count;

	if (!sio_inited || out == 0)
		return -1;

	for (i = 0u; i < X1600_SDIO_FN_MAX; i++) {
		struct hontoh_sdio_fn *f = &cd->fn[i];

		f->num = (uint8_t)i;
		f->interface = 0u;
		f->enabled = 0u;
		f->ready = 0u;
		f->blksize = 0u;
		f->max_blksize = 0u;
		f->cis_ptr = 0u;
		f->vendor = 0u;
		f->device = 0u;
	}
	cd->present = 0;
	cd->wide = 0;
	cd->hs = 0;
	cd->rca = 0u;
	cd->ocr = 0u;
	cd->cccr_rev = 0u;
	cd->sdio_rev = 0u;
	cd->fn_count = 0u;
	cd->vendor = 0u;
	cd->device = 0u;
	cd->cis_ptr = 0u;
	cd->module_vendor = 0u;

	/* CMD0 with the 74 init clocks, then the CMD5 OCR poll. */
	if (sio_cmd(0u, 0u, 0u, 0) != X1600_MSC_OK)
		return -1;

	dl = x1600_ost_now_us() + SDIO_OCR_POLL_US;
	for (;;) {
		if (sio_cmd5(0x300000u /* 3.2-3.4 V window */, &ocr)
		    != X1600_MSC_OK)
			return -1;	/* no SDIO card answered */
		if (ocr & 0x80000000u)
			break;
		if (sio_expired(dl))
			return -1;
	}

	cd->present = 1;
	cd->ocr = ocr;
	fn_count = (uint8_t)((ocr >> 28) & 0x7u);	/* R4 NF field */
	cd->fn_count = fn_count;

	if (sio_cmd3(&rca) != X1600_MSC_OK || rca == 0u)
		goto fail;
	cd->rca = rca;
	if (sio_cmd7(rca) != X1600_MSC_OK)
		goto fail;

	if (sio_cmd52(0u, SDIO_CCCR_CCCR, 0u, 0, 0, &rev) != X1600_MSC_OK)
		goto fail;
	cd->cccr_rev = (uint8_t)(rev & 0x0Fu);
	cd->sdio_rev = (uint8_t)((rev >> 4) & 0x0Fu);

	if (sio_rd24(0u, SDIO_CCCR_CIS, &cd->cis_ptr) != 0)
		goto fail;
	/* Common CIS: MANFID vendor/device + the BCM module vendor tuple. */
	sio_parse_cis(0u, cd->cis_ptr, &cd->vendor, &cd->device,
		      &cd->module_vendor, 0);

	sio_scan_fbrs(cd, fn_count);

	*out = *cd;
	return 0;

fail:
	cd->present = 0;
	*out = *cd;
	return -1;
}

const struct hontoh_sdio_card *x1600_sdio_card(void)
{
	return &sio_card;
}
