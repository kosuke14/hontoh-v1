/*
 * SD memory card protocol on the X1600 MSC hosts (hontoh/sd.h).
 *
 * Slot 0 (X1600_SD_TF, MSC1) is the microSD slot and the only one served
 * here; slot 1 (X1600_SD_WIFI, MSC0) carries the Wi-Fi SDIO function and
 * every entry point reports it as unsupported (-1) rather than sending
 * memory-card commands at a SDIO device.
 *
 * Card bring-up follows the SD Physical Layer spec:
 *   CMD0 (74-clock init) -> CMD8 (v2 voltage check) -> ACMD41 OCR poll
 *   with HCS -> CMD2 CID -> CMD3 RCA -> CMD9 CSD -> CMD7 select ->
 *   ACMD6 4-bit bus -> CMD6 high-speed switch (if the card takes it) ->
 *   CMD16 block length (byte-addressed cards only).
 *
 * Transfers: CMD17/CMD24 single block, CMD18/CMD25 multi block with an
 * explicit CMD12 stop; writes are followed by CMD13 status polling until
 * the card leaves the programming state and the R1 error bits are clean.
 * SDHC/SDXC use block addressing, v1/SC cards byte addressing (the host
 * layer is told which via hontoh_sdcard_info.high_capacity).
 *
 * CRC7 (commands/responses) and CRC16 (data) are generated and checked by
 * the MSC controller in native mode - see rtos/src/platform/x1600/msc.c -
 * so this layer ships no CRC tables.
 *
 * The MSC host API prototypes below are implemented in
 * rtos/src/platform/x1600/msc.c and duplicated here on purpose (no shared
 * private header exists by design).
 */

#include <stdint.h>
#include <stddef.h>

#include "hontoh/sd.h"
#include "hontoh/platform.h"

/* ---- MSC host API (implemented in rtos/src/platform/x1600/msc.c) ------- */

#define X1600_MSC_RESP_NONE	0u
#define X1600_MSC_RESP_R1	1u
#define X1600_MSC_RESP_R2	2u
#define X1600_MSC_RESP_R3	3u

#define X1600_MSC_OK		0
#define X1600_MSC_EIO		(-1)
#define X1600_MSC_ETIMEOUT	(-2)
#define X1600_MSC_ECRC		(-3)
#define X1600_MSC_ENODEV	(-4)

struct x1600_msc_cmd {
	uint32_t opcode;
	uint32_t arg;
	uint32_t resp_type;
	uint8_t	 init_74;
	uint8_t	 busy;
	uint8_t	 auto_cmd12;
	uint8_t	 is_write;
	uint32_t blocks;
	uint32_t blksz;
	void	*buf;
	uint32_t resp[4];
};

int x1600_msc_setup(int slot);
int x1600_msc_card_present(int slot);
int x1600_msc_power(int slot, int on);
int x1600_msc_set_clock(int slot, uint32_t hz);
int x1600_msc_set_bus_width(int slot, int bits);
int x1600_msc_cmd(int slot, struct x1600_msc_cmd *c);
int x1600_msc_recovery(int slot);

/* ---- SD commands ---------------------------------------------------------- */

#define SD_GO_IDLE_STATE	0	/* CMD0, no response          */
#define SD_ALL_SEND_CID		2	/* CMD2, R2                   */
#define SD_SEND_REL_ADDR	3	/* CMD3, R6 (R1)              */
#define SD_SWITCH_FUNC		6	/* CMD6, R1 + 64-byte data    */
#define SD_SELECT_DESELECT_CARD	7	/* CMD7, R1/R1b               */
#define SD_SEND_IF_COND		8	/* CMD8, R7 (R1)              */
#define SD_SEND_CSD		9	/* CMD9, R2                   */
#define SD_STOP_TRANSMISSION	12	/* CMD12, R1/R1b              */
#define SD_SEND_STATUS		13	/* CMD13, R1                  */
#define SD_SET_BLOCKLEN		16	/* CMD16, R1                  */
#define SD_READ_SINGLE_BLOCK	17	/* CMD17, R1 + data           */
#define SD_READ_MULTIPLE	18	/* CMD18, R1 + data           */
#define SD_WRITE_BLOCK		24	/* CMD24, R1 + data           */
#define SD_WRITE_MULTIPLE	25	/* CMD25, R1 + data           */
#define SD_APP_CMD		55	/* CMD55, R1                  */

#define ACMD_SD_SEND_OP_COND	41	/* ACMD41, R3                 */
#define ACMD_SET_BUS_WIDTH	6	/* ACMD6, R1                  */

/* R1 status bits (SD Physical Layer spec 4.10.1). */
#define SD_R1_OUT_OF_RANGE	(1u << 31)
#define SD_R1_ERROR_MASK	0xFFF80000u	/* bits 31:19             */
#define SD_R1_CURRENT_STATE_SHF	9u
#define SD_R1_READY_FOR_DATA	(1u << 8)

/* OCR bits. */
#define SD_OCR_BUSY		(1u << 31)
#define SD_OCR_CCS		(1u << 30)
#define SD_OCR_S18A		(1u << 24)
/* 3.2-3.3 V and 3.3-3.4 V window (stock soc_msc.sh: 3300 mV). */
#define SD_OCR_3V3_WINDOW	((1u << 20) | (1u << 21))
#define SD_CMD8_CHECK_PATTERN	0xAAu
#define SD_CMD8_VOLTAGE_27_36	(1u << 8)	/* VHS: 2.7-3.6 V */

/* CMD6 argument: mode[31], function group 1 = high speed (function 1). */
#define SD_SWITCH_CHECK_HS	0x00FFFFF1u
#define SD_SWITCH_SET_HS	0x80FFFFF1u
/* Switch-function status: byte 16 low nibble = group 1 selected function
 * (Linux mmc_sd_switch_hs() checks (status[16] & 0xF) == 1). */
#define SD_SW_STATUS_HS_BYTE	16u

/* Card states (R1 CURRENT_STATE, bits 12:9). */
#define SD_STATE_TRAN		4u
#define SD_STATE_DATA		5u
#define SD_STATE_RCV		6u
#define SD_STATE_PRG		7u

/* Limits. */
#define SD_BLOCK_SIZE		512u
#define SD_MAX_BLOCKS		4096u		/* per call (host limit)  */
#define SD_INIT_TIMEOUT_US	1000000u	/* ACMD41 OCR poll window */
#define SD_PRG_TIMEOUT_US	5000000u	/* CMD13 poll after write */
#define SD_HS_CLOCK_HZ		50000000u	/* stock msc1 max 50 MHz  */
#define SD_DS_CLOCK_HZ		25000000u	/* default speed cap      */

/* ---- per-slot card state --------------------------------------------------- */

struct sd_card {
	uint8_t	 init_done;
	uint8_t	 high_capacity;
	uint8_t	 hs_mode;
	uint32_t rca;
	uint32_t ocr;
	uint32_t blocks;	/* capacity in 512-byte blocks */
	uint32_t max_khz;
	char	 pname[8];	/* CID product name (PNM)      */
};

static struct sd_card sd_cards[2];

/* ---- helpers ---------------------------------------------------------------- */

/* Blank a region without pulling in libc helpers. */
static void sd_zero(void *p, uint32_t n)
{
	uint8_t *b = (uint8_t *)p;

	while (n--)
		*b++ = 0u;
}

static int sd_inited(int slot)
{
	return slot == X1600_SD_TF && sd_cards[slot].init_done;
}

/* Raw command with response capture. */
static int sd_cmd(int slot, uint32_t op, uint32_t arg, uint32_t resp_type,
		  int busy, uint32_t resp[4])
{
	struct x1600_msc_cmd c;
	int ret;

	sd_zero(&c, (uint32_t)sizeof(c));
	c.opcode = op;
	c.arg = arg;
	c.resp_type = resp_type;
	c.busy = busy ? 1u : 0u;

	ret = x1600_msc_cmd(slot, &c);
	if (resp != 0) {
		resp[0] = c.resp[0];
		resp[1] = c.resp[1];
		resp[2] = c.resp[2];
		resp[3] = c.resp[3];
	}
	return ret;
}

static int sd_r1_ok(uint32_t r1)
{
	return (r1 & SD_R1_ERROR_MASK) == 0u;
}

/* ACMD: CMD55 gate command followed by the application command. */
static int sd_acmd(int slot, uint32_t rca, uint32_t op, uint32_t arg,
		   uint32_t resp_type, uint32_t resp[4])
{
	uint32_t r1[4];
	int ret;

	ret = sd_cmd(slot, SD_APP_CMD, rca << 16, X1600_MSC_RESP_R1, 0, r1);
	if (ret != X1600_MSC_OK)
		return ret;
	if (!sd_r1_ok(r1[0]))
		return X1600_MSC_EIO;
	if ((r1[0] & (1u << 5)) == 0u)
		return X1600_MSC_EIO;	/* card is not expecting an ACMD */

	return sd_cmd(slot, op, arg, resp_type, 0, resp);
}

/* Extract a field [hi:lo] (hi = MSB) of a 128-bit register held as four
 * 32-bit response words w[0..3]: register bit 127 = w[0] bit 31, bit 0 =
 * w[3] bit 0 (the RES FIFO delivers the response MSB-first).  Equivalent
 * of the kernel mmc core UNSTUFF_BITS(resp, lo, hi-lo+1). */
static uint32_t sd_reg_field(const uint32_t w[4], uint32_t hi, uint32_t lo)
{
	uint32_t width = hi - lo + 1u;
	uint32_t off = 3u - (lo >> 5);	/* word holding register bit lo */
	uint32_t shft = lo & 31u;
	uint32_t res;

	if (hi < lo || lo > 127u || width > 32u || off > 3u)
		return 0u;

	res = w[off] >> shft;
	if (shft + width > 32u) {
		/* Field crosses into the next response word (lower index,
		 * higher register bits). */
		if (off == 0u)
			return 0u;
		res |= w[off - 1u] << (32u - shft);
	}
	return res & ((width == 32u) ? 0xFFFFFFFFu : ((1u << width) - 1u));
}

/* Parse CSD capacity into 512-byte blocks (spec 5.6 / 5.3). */
static void sd_parse_csd(struct sd_card *cd, const uint32_t csd[4])
{
	uint32_t structure = sd_reg_field(csd, 127u, 126u);

	if (structure == 0u) {
		/* CSD v1.0: byte addressed.
		 * bytes = (C_SIZE+1) * 2^(C_SIZE_MULT+2+READ_BL_LEN). */
		uint32_t csize = sd_reg_field(csd, 73u, 62u);
		uint32_t cmult = sd_reg_field(csd, 49u, 47u);
		uint32_t rbl   = sd_reg_field(csd, 83u, 80u);
		uint32_t shift;

		cd->high_capacity = 0u;
		if (rbl > 11u)
			rbl = 11u;
		shift = cmult + 2u + rbl;
		if (shift >= 9u)
			cd->blocks = (csize + 1u) << (shift - 9u);
		else
			cd->blocks = (csize + 1u) >> (9u - shift);
	} else {
		/* CSD v2.0/v3.0: block addressed.
		 * capacity = (C_SIZE+1) * 512 KiB. */
		uint64_t csize = sd_reg_field(csd, 69u, 48u);
		uint64_t blocks = (csize + 1u) * 1024u;

		cd->high_capacity = 1u;
		cd->blocks = (blocks > 0xFFFFFFFFu) ? 0xFFFFFFFFu
						    : (uint32_t)blocks;
	}
}

/* ---- card lifecycle ---------------------------------------------------------- */

static void sd_forget(int slot)
{
	struct sd_card *cd = &sd_cards[slot];

	if (cd->init_done) {
		cd->init_done = 0u;
		x1600_msc_power(slot, 0);
	}
}

int x1600_sd_card_present(int slot)
{
	int present;

	if (slot != X1600_SD_TF)
		return 0;	/* slot 1: Wi-Fi SDIO, not a memory card */

	present = x1600_msc_card_present(slot);
	if (!present && sd_cards[slot].init_done)
		sd_forget(slot);	/* card pulled: drop state, cut power */
	return present;
}

int x1600_sd_init(int slot)
{
	struct sd_card *cd;
	uint32_t resp[4];
	uint32_t arg, ocr, rca, csd[4];
	uint64_t dl;
	uint8_t have_cmd8 = 0u;
	static uint8_t sw_status[64] __attribute__((aligned(4)));
	struct x1600_msc_cmd c;
	int ret;

	if (slot < 0 || slot > X1600_SD_WIFI || slot != X1600_SD_TF)
		return -1;		/* slot 1: Wi-Fi SDIO, unsupported */
	cd = &sd_cards[slot];

	if (!x1600_sd_card_present(slot))
		return -1;

	/* Power cycle for a guaranteed-cold card (msc.c enforces the
	 * >=100 ms cut), then bring the controller up at 400 kHz. */
	x1600_msc_power(slot, 0);
	x1600_msc_power(slot, 1);
	if (x1600_msc_setup(slot) != X1600_MSC_OK)
		return -1;

	/* CMD0: reset the card, prefixed by 74/80 clock cycles. */
	if (sd_cmd(slot, SD_GO_IDLE_STATE, 0, X1600_MSC_RESP_NONE, 0, 0)
	    != X1600_MSC_OK)
		goto fail;

	/* CMD8: SDv2 interface condition.  A timeout or an illegal-command
	 * R1 just means a v1.x card. */
	ret = sd_cmd(slot, SD_SEND_IF_COND,
		     SD_CMD8_VOLTAGE_27_36 | SD_CMD8_CHECK_PATTERN,
		     X1600_MSC_RESP_R1, 0, resp);
	if (ret == X1600_MSC_OK && (resp[0] & 0xFFu) == SD_CMD8_CHECK_PATTERN)
		have_cmd8 = 1u;

	/* ACMD41: OCR poll with HCS until the card leaves busy (1 s). */
	arg = SD_OCR_3V3_WINDOW | (have_cmd8 ? SD_OCR_CCS : 0u);
	ocr = 0u;
	dl = x1600_ost_now_us() + SD_INIT_TIMEOUT_US;
	for (;;) {
		if (sd_acmd(slot, 0, ACMD_SD_SEND_OP_COND, arg,
			    X1600_MSC_RESP_R3, resp) != X1600_MSC_OK)
			goto fail;
		ocr = resp[0];
		if ((ocr & SD_OCR_BUSY) != 0u)
			break;
		if (x1600_ost_now_us() >= dl)
			goto fail;
	}

	cd->ocr = ocr;
	cd->high_capacity = (have_cmd8 && (ocr & SD_OCR_CCS)) ? 1u : 0u;

	/* CMD2: CID (R2). */
	if (sd_cmd(slot, SD_ALL_SEND_CID, 0, X1600_MSC_RESP_R2, 0, resp)
	    != X1600_MSC_OK)
		goto fail;

	/* CID[103:64] = PNM (5 ASCII chars) -> product name.  With the
	 * response word layout (bit 127 = resp[0] bit 31), CID[103:96] is
	 * resp[0]'s low byte and CID[95:64] is resp[1] MSB-first. */
	cd->pname[0] = (char)(resp[0] & 0xFFu);
	cd->pname[1] = (char)((resp[1] >> 24) & 0xFFu);
	cd->pname[2] = (char)((resp[1] >> 16) & 0xFFu);
	cd->pname[3] = (char)((resp[1] >> 8) & 0xFFu);
	cd->pname[4] = (char)(resp[1] & 0xFFu);
	cd->pname[5] = '\0';
	cd->pname[6] = '\0';
	cd->pname[7] = '\0';

	/* CMD3: new RCA (R6). */
	if (sd_cmd(slot, SD_SEND_REL_ADDR, 0, X1600_MSC_RESP_R1, 0, resp)
	    != X1600_MSC_OK || !sd_r1_ok(resp[0]))
		goto fail;
	rca = resp[0] >> 16;
	cd->rca = rca;

	/* CMD9: CSD (R2) -> capacity. */
	if (sd_cmd(slot, SD_SEND_CSD, rca << 16, X1600_MSC_RESP_R2, 0, csd)
	    != X1600_MSC_OK)
		goto fail;
	sd_parse_csd(cd, csd);

	/* CMD7: select into transfer state (R1b, DAT0 busy). */
	if (sd_cmd(slot, SD_SELECT_DESELECT_CARD, rca << 16,
		   X1600_MSC_RESP_R1, 1, resp) != X1600_MSC_OK ||
	    !sd_r1_ok(resp[0]))
		goto fail;

	/* ACMD6: wide bus (4 data lines), then the matching host width. */
	if (sd_acmd(slot, rca, ACMD_SET_BUS_WIDTH, 0x2u,
		    X1600_MSC_RESP_R1, resp) != X1600_MSC_OK ||
	    !sd_r1_ok(resp[0]))
		goto fail;
	x1600_msc_set_bus_width(slot, 4);

	/* Default-speed clock for the data phases below. */
	if (x1600_msc_set_clock(slot, SD_DS_CLOCK_HZ) != X1600_MSC_OK)
		goto fail;

	/* CMD6: switch to high speed (50 MHz, stock msc1_max_frequency)
	 * when the card supports function group 1 function 1. */
	sd_zero(sw_status, sizeof(sw_status));
	sd_zero(&c, (uint32_t)sizeof(c));
	c.opcode = SD_SWITCH_FUNC;
	c.arg = SD_SWITCH_SET_HS;
	c.resp_type = X1600_MSC_RESP_R1;
	c.blocks = 1u;
	c.blksz = 64u;
	c.buf = sw_status;
	ret = x1600_msc_cmd(slot, &c);
	if (ret != X1600_MSC_OK) {
		/* The card may sit mid-data; free it (result irrelevant). */
		uint32_t stop[4];

		(void)sd_cmd(slot, SD_STOP_TRANSMISSION, 0,
			     X1600_MSC_RESP_R1, 0, stop);
	} else if (sd_r1_ok(c.resp[0]) &&
		   (sw_status[SD_SW_STATUS_HS_BYTE] & 0xFu) == 1u) {
		if (x1600_msc_set_clock(slot, SD_HS_CLOCK_HZ) == X1600_MSC_OK)
			cd->hs_mode = 1u;
	}

	/* CMD16: 512-byte blocks for byte-addressed (v1) cards; SDHC/SDXC
	 * are fixed at 512. */
	if (!cd->high_capacity &&
	    (sd_cmd(slot, SD_SET_BLOCKLEN, SD_BLOCK_SIZE,
		    X1600_MSC_RESP_R1, 0, resp) != X1600_MSC_OK ||
	     !sd_r1_ok(resp[0])))
		goto fail;

	cd->max_khz = cd->hs_mode ? SD_HS_CLOCK_HZ / 1000u
				  : SD_DS_CLOCK_HZ / 1000u;
	cd->init_done = 1u;
	return 0;

fail:
	cd->init_done = 0u;
	cd->blocks = 0u;
	x1600_msc_power(slot, 0);
	return -1;
}

int x1600_sd_get_info(int slot, struct hontoh_sdcard_info *info)
{
	struct sd_card *cd;
	uint32_t i;

	if (info == 0 || slot != X1600_SD_TF)
		return -1;
	cd = &sd_cards[slot];

	info->present = x1600_sd_card_present(slot);
	info->high_capacity = (cd->init_done && cd->high_capacity) ? 1 : 0;
	info->rca = cd->init_done ? cd->rca : 0u;
	info->ocr = cd->init_done ? cd->ocr : 0u;
	info->capacity_blocks = cd->init_done ? cd->blocks : 0u;
	info->block_size = SD_BLOCK_SIZE;
	info->max_speed_khz = cd->init_done ? cd->max_khz : 0u;
	for (i = 0u; i < 8u; i++)
		info->product_name[i] = cd->pname[i];
	return 0;
}

/* ---- block transfers ----------------------------------------------------------- */

static int sd_transfer(int slot, const struct sd_card *cd, uint32_t lba,
		       uint32_t count, void *buf, int write)
{
	uint32_t resp[4];
	uint32_t addr, op, state;
	uint64_t dl;
	struct x1600_msc_cmd c;
	int ret, multi = (count > 1u);

	addr = cd->high_capacity ? lba : lba * SD_BLOCK_SIZE;
	op = write ? (multi ? SD_WRITE_MULTIPLE : SD_WRITE_BLOCK)
		   : (multi ? SD_READ_MULTIPLE : SD_READ_SINGLE_BLOCK);

	sd_zero(&c, (uint32_t)sizeof(c));
	c.opcode = op;
	c.arg = addr;
	c.resp_type = X1600_MSC_RESP_R1;
	c.blocks = count;
	c.blksz = SD_BLOCK_SIZE;
	c.buf = buf;
	c.is_write = write ? 1u : 0u;

	ret = x1600_msc_cmd(slot, &c);
	if (ret != X1600_MSC_OK)
		goto abort;

	/* Multi-block: explicit CMD12 stop (R1; after a write the card has
	 * already left its busy period, PRG_DONE was awaited by the host
	 * layer). */
	if (multi) {
		ret = sd_cmd(slot, SD_STOP_TRANSMISSION, 0,
			     X1600_MSC_RESP_R1, 0, resp);
		if (ret != X1600_MSC_OK || !sd_r1_ok(resp[0]))
			goto abort;
	}

	if (!write)
		return 0;

	/* CMD13 status polling until programming is over and clean. */
	dl = x1600_ost_now_us() + SD_PRG_TIMEOUT_US;
	for (;;) {
		if (sd_cmd(slot, SD_SEND_STATUS, cd->rca << 16,
			   X1600_MSC_RESP_R1, 0, resp) != X1600_MSC_OK)
			goto abort;
		if (!sd_r1_ok(resp[0]))
			return -1;	/* e.g. write-protect violation */
		state = (resp[0] >> SD_R1_CURRENT_STATE_SHF) & 0xFu;
		if (state == SD_STATE_TRAN || state == 3u /* stby */)
			return 0;
		if (x1600_ost_now_us() >= dl)
			goto abort;
	}

abort:
	if (multi) {
		/* Best effort stop; the result no longer matters. */
		(void)sd_cmd(slot, SD_STOP_TRANSMISSION, 0,
			     X1600_MSC_RESP_R1, 0, resp);
	}
	x1600_msc_recovery(slot);
	return -1;
}

int x1600_sd_read_blocks(int slot, uint32_t lba, uint32_t count, void *buf)
{
	struct sd_card *cd;

	if (buf == 0 || count == 0u || count > SD_MAX_BLOCKS)
		return -1;
	if (!sd_inited(slot))
		return -1;
	if (!x1600_sd_card_present(slot))
		return -1;
	cd = &sd_cards[slot];

	/* Range check against the CSD capacity (if it parsed). */
	if (cd->blocks != 0u &&
	    (lba >= cd->blocks || count > cd->blocks - lba))
		return -1;

	return sd_transfer(slot, cd, lba, count, buf, 0);
}

int x1600_sd_write_blocks(int slot, uint32_t lba, uint32_t count,
			  const void *buf)
{
	struct sd_card *cd;

	if (buf == 0 || count == 0u || count > SD_MAX_BLOCKS)
		return -1;
	if (!sd_inited(slot))
		return -1;
	if (!x1600_sd_card_present(slot))
		return -1;
	cd = &sd_cards[slot];

	if (cd->blocks != 0u &&
	    (lba >= cd->blocks || count > cd->blocks - lba))
		return -1;

	return sd_transfer(slot, cd, lba, count, (void *)buf, 1);
}
