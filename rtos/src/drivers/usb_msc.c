/*
 * USB Mass Storage (BOT - Bulk-Only Transport) gadget class over the DWC2
 * device controller.  Implements the storage half of the stock player's
 * mass-storage gadget (sonix-player/src/system/device/usb.c +
 * usbexport.c, built there on Linux configfs) natively on the RTOS: SCSI
 * transparent command set over two bulk endpoints, CBW/CSW framing,
 * static buffers, sector-based backing storage through a pluggable
 * backend (hontoh/usb_msc.h).
 *
 * Identity facts come from the stock player: the mass-storage gadget
 * carries VID 0x32BB / PID 0x0101 (sonix-player/src/system/device/usb.c
 * USB_ID_VENDOR/USB_ID_PRODUCT - config.json "usb_pid"; the UAC2 DAC
 * gadget uses 0x22E1:0xF008 and must stay distinct so hosts do not reuse
 * cached storage descriptors), manufacturer "HiBy", product "TempoTec V1".
 *
 * Supported SCSI commands (enough for every mainstream host):
 *   TEST UNIT READY, REQUEST SENSE, INQUIRY, MODE SENSE(6)/(10),
 *   PREVENT/ALLOW MEDIUM REMOVAL, READ CAPACITY(10), READ(10),
 *   WRITE(10), SYNCHRONIZE CACHE(10), START STOP UNIT.
 * Unsupported commands raise ILLEGAL REQUEST / INVALID COMMAND OPERATION
 * sense and fail the CSW (stalling the data endpoint when the host
 * expects data, per BOT 6.6.1).
 *
 * Data streaming: READ(10)/WRITE(10) move up to CHUNK_SECTORS sectors per
 * queued transfer; the completion callback refills from the backend and
 * re-arms, so the host never sees a gap beyond one backend call.  Backend
 * calls run in the USB task (never in the DWC2 IRQ); the transfer
 * completion path is the only bridge between the two.
 *
 * BOT error protocol: on command failure with data the host still
 * expects, the data endpoint is stalled, the command is failed in the
 * sense data, and the CSW (status FAIL, correct residue) is sent once the
 * host clears the halt - the same dance f_mass_storage does.  An invalid
 * CBW stalls both endpoints (reset recovery; the host issues the BOT
 * control reset and clear-halts, then we re-arm).
 *
 * Short data phases are handled the f_mass_storage way: the device
 * transfers what the command provides, and the undelivered remainder
 * becomes dCSWDataResidue.
 *
 * All waits are event-driven; there is no malloc anywhere.
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "tron/tron.h"
#include "hontoh/platform.h"
#include "hontoh/sd.h"
#include "hontoh/usb.h"
#include "hontoh/usb_msc.h"

/* ---- Identity (stock player mass-storage gadget) ------------------------- */

#define MSC_VID			0x32BBu
#define MSC_PID			0x0101u
#define MSC_BCD_DEVICE		0x0100u
#define MSC_MANUFACTURER	"HiBy"
#define MSC_PRODUCT		"TempoTec V1"
#define MSC_SERIAL		"0123456789abcdef"

/* ---- BOT / SCSI constants ------------------------------------------------- */

#define MSC_BOT_CBW_SIG		0x43425355u	/* "USBC" little-endian  */
#define MSC_BOT_CSW_SIG		0x53425355u	/* "USSB" little-endian  */
#define MSC_BOT_CBW_LEN		31u
#define MSC_BOT_CSW_LEN		13u

#define MSC_CSW_OK		0x00u
#define MSC_CSW_FAIL		0x01u

#define MSC_LUN_COUNT		1u		/* Get Max LUN reply     */

/* Bulk endpoints (EP1 both directions; OUT needs no TX FIFO). */
#define MSC_EP_IN		0x81u
#define MSC_EP_OUT		0x01u

/* Sectors moved per queued transfer (32 * 512 = 16 KiB). */
#define MSC_CHUNK_SECTORS	32u
#define MSC_SECTOR		512u

/* SCSI command opcodes. */
#define SCSI_TEST_UNIT_READY	0x00u
#define SCSI_REQUEST_SENSE	0x03u
#define SCSI_INQUIRY		0x12u
#define SCSI_MODE_SENSE_6	0x1Au
#define SCSI_PREVENT_ALLOW	0x1Eu
#define SCSI_READ_CAPACITY	0x25u
#define SCSI_READ_10		0x28u
#define SCSI_WRITE_10		0x2Au
#define SCSI_SYNCHRONIZE_CACHE	0x35u
#define SCSI_MODE_SENSE_10	0x5Au
#define SCSI_START_STOP_UNIT	0x1Bu

/* Sense codes (key, ASC). */
#define SENSE_OK		0x00u
#define SENSE_NOT_READY		0x02u
#define SENSE_MEDIUM_ERROR	0x03u
#define SENSE_ILLEGAL_REQUEST	0x05u
#define SENSE_UNIT_ATTENTION	0x06u

#define ASC_NO_SENSE		0x00u
#define ASC_UNRECOVERABLE_WRITE	0x03u
#define ASC_UNRECOVERABLE_READ	0x11u
#define ASC_INVALID_COMMAND	0x20u
#define ASC_LBA_OUT_OF_RANGE	0x21u
#define ASC_MEDIA_CHANGED	0x28u
#define ASC_MEDIUM_NOT_PRESENT	0x3Au

/* ---- State ------------------------------------------------------------------ */

enum msc_state {
	MSC_DOWN = 0,		/* not configured                        */
	MSC_WAIT_CBW,		/* waiting for a command block wrapper   */
	MSC_DATA_IN,		/* streaming IN data (READ, Inquiry ...) */
	MSC_DATA_OUT,		/* receiving OUT data (WRITE)            */
	MSC_SEND_CSW,		/* data stage done, CSW queued           */
	MSC_CSW_WAIT,		/* stalled data EP; CSW after halt clear */
	MSC_BROKEN,		/* bad CBW; both EPs stalled             */
};

struct msc_softc {
	struct husb_ep *ep_in;
	struct husb_ep *ep_out;

	enum msc_state state;
	uint8_t  ejected;
	uint8_t  csw_status;
	uint8_t  sense_key, sense_asc, sense_ascq;
	uint8_t  csw_owed;		/* CSW pending after a data stall      */
	uint8_t  op;			/* current command opcode              */

	/* Current BOT command. */
	uint32_t cbw_tag;
	uint32_t cbw_data_len;		/* dCBWDataTransferLength            */
	uint32_t xfer_pos;		/* bytes moved so far                */
	uint32_t lba;			/* current sector                    */
	uint32_t lba_end;		/* first sector past the command     */
	uint32_t chunk_bytes;		/* bytes in the current chunk        */

	/* Buffers. */
	uint8_t  cbw[MSC_BOT_CBW_LEN];
	uint8_t  csw[MSC_BOT_CSW_LEN];
	uint8_t  chunk[MSC_CHUNK_SECTORS * MSC_SECTOR]
		      __attribute__((aligned(4)));

	/* Request objects (static; one active per endpoint by design). */
	struct husb_req cbw_req;
	struct husb_req csw_req;
	struct husb_req data_req;

	const struct hontoh_usb_msc_backend *be;

	/* Default backend (TF slot) state. */
	ID sd_mtx;
	int sd_mtx_ready;
};

static struct msc_softc msc;

/* ---- Forward decls ------------------------------------------------------------- */

static void csw_send(void);
static void msc_cbw_queue(void);
static void msc_stall_for_csw(int dir_in);
static void msc_read_fill(void);
static void msc_chunk_out(void);
static void msc_teardown_eps(void);
static void msc_cbw_done(void *ctx, int status);
static void msc_in_done(void *ctx, int status);
static void msc_out_done(void *ctx, int status);

/* ---- Descriptors (static) ------------------------------------------------------ */

static const uint8_t msc_device_desc[18] = {
	0x12u, 0x01u,
	0x00u, 0x02u,			/* bcdUSB 2.00                     */
	0x00u, 0x00u, 0x00u,		/* class at interface level        */
	64u,				/* bMaxPacketSize0                 */
	(uint8_t)(MSC_VID & 0xFFu), (uint8_t)(MSC_VID >> 8),
	(uint8_t)(MSC_PID & 0xFFu), (uint8_t)(MSC_PID >> 8),
	(uint8_t)(MSC_BCD_DEVICE & 0xFFu), (uint8_t)(MSC_BCD_DEVICE >> 8),
	1u, 2u, 3u,			/* iManufacturer/iProduct/iSerial  */
	1u				/* bNumConfigurations              */
};

/* Config: 9 + 9 + 7 + 7 = 32 bytes. */
static const uint8_t msc_config_desc[32] = {
	/* Configuration. */
	0x09u, 0x02u, 32u, 0x00u, 1u, 1u, 0x00u, 0x80u, 50u,
	/* Interface 0: MSC BOT, SCSI transparent. */
	0x09u, 0x04u, 0x00u, 0x00u, 2u, 0x08u, 0x06u, 0x50u, 0x00u,
	/* EP1 IN bulk 512. */
	0x07u, 0x05u, 0x81u, 0x02u, 0x00u, 0x02u, 0x00u,
	/* EP1 OUT bulk 512. */
	0x07u, 0x05u, 0x01u, 0x02u, 0x00u, 0x02u, 0x00u
};

static const uint8_t msc_qualifier_desc[10] = {
	0x0Au, 0x06u, 0x00u, 0x02u, 0x00u, 0x00u, 0x00u, 64u, 1u, 0u
};

static const uint8_t msc_langid_desc[4] = {
	0x04u, 0x03u, 0x09u, 0x04u	/* English (United States)         */
};

/* UTF-16LE string descriptors, built on demand into a static buffer. */
static uint8_t msc_string_buf[64];

static const uint8_t *string_desc(const char *s, uint16_t *len)
{
	uint32_t i;

	msc_string_buf[0] = (uint8_t)(2u + 2u * strlen(s));
	msc_string_buf[1] = 0x03u;
	for (i = 0; s[i] != 0 && i < 30u; i++) {
		msc_string_buf[2 + i * 2] = (uint8_t)s[i];
		msc_string_buf[3 + i * 2] = 0x00u;
	}
	*len = msc_string_buf[0];
	return msc_string_buf;
}

/* ---- Sense -------------------------------------------------------------------- */

static void msc_sense(uint8_t key, uint8_t asc)
{
	msc.sense_key = key;
	msc.sense_asc = asc;
	msc.sense_ascq = 0;
}

/* ---- Default backend: TF card (slot 0) with its own mutex ----------------------- */

static int msc_sd_read(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
	int rc;
	(void)ctx;

	if (!msc.sd_mtx_ready)
		return -1;
	if (tk_loc_mtx(msc.sd_mtx, 5000) != E_OK)
		return -1;
	rc = x1600_sd_read_blocks(X1600_SD_TF, lba, count, buf);
	tk_unl_mtx(msc.sd_mtx);
	return rc;
}

static int msc_sd_write(void *ctx, uint32_t lba, uint32_t count,
			const void *buf)
{
	int rc;
	(void)ctx;

	if (!msc.sd_mtx_ready)
		return -1;
	if (tk_loc_mtx(msc.sd_mtx, 5000) != E_OK)
		return -1;
	rc = x1600_sd_write_blocks(X1600_SD_TF, lba, count, buf);
	tk_unl_mtx(msc.sd_mtx);
	return rc;
}

static int msc_sd_capacity(void *ctx, uint32_t *blocks)
{
	struct hontoh_sdcard_info info;
	int rc;
	(void)ctx;

	*blocks = 0;
	if (!msc.sd_mtx_ready)
		return -1;
	if (tk_loc_mtx(msc.sd_mtx, 5000) != E_OK)
		return -1;
	rc = x1600_sd_get_info(X1600_SD_TF, &info);
	tk_unl_mtx(msc.sd_mtx);
	if (rc != 0)
		return -1;
	*blocks = info.capacity_blocks;
	return 0;
}

static const struct hontoh_usb_msc_backend msc_sd_backend = {
	NULL, msc_sd_read, msc_sd_write, msc_sd_capacity
};

/* ---- BOT framing ------------------------------------------------------------------ */

static void csw_init(void)
{
	msc.csw[0] = (uint8_t)(MSC_BOT_CSW_SIG & 0xFFu);
	msc.csw[1] = (uint8_t)((MSC_BOT_CSW_SIG >> 8) & 0xFFu);
	msc.csw[2] = (uint8_t)((MSC_BOT_CSW_SIG >> 16) & 0xFFu);
	msc.csw[3] = (uint8_t)((MSC_BOT_CSW_SIG >> 24) & 0xFFu);
	msc.csw[4] = (uint8_t)(msc.cbw_tag & 0xFFu);
	msc.csw[5] = (uint8_t)((msc.cbw_tag >> 8) & 0xFFu);
	msc.csw[6] = (uint8_t)((msc.cbw_tag >> 16) & 0xFFu);
	msc.csw[7] = (uint8_t)((msc.cbw_tag >> 24) & 0xFFu);
}

static void csw_send(void)
{
	uint32_t residue = (msc.xfer_pos > msc.cbw_data_len)
			   ? 0u : msc.cbw_data_len - msc.xfer_pos;
	struct husb_req *req = &msc.csw_req;

	csw_init();
	msc.csw[8] = (uint8_t)(residue & 0xFFu);
	msc.csw[9] = (uint8_t)((residue >> 8) & 0xFFu);
	msc.csw[10] = (uint8_t)((residue >> 16) & 0xFFu);
	msc.csw[11] = (uint8_t)((residue >> 24) & 0xFFu);
	msc.csw[12] = msc.csw_status;

	req->buf = msc.csw;
	req->length = MSC_BOT_CSW_LEN;
	req->zero = 0;
	req->done = msc_in_done;	/* CSW rides the bulk IN endpoint */
	req->ctx = NULL;
	msc.state = MSC_SEND_CSW;
	if (hontoh_usb_ep_queue(msc.ep_in, req) != 0) {
		/* Should not happen; recover by waiting for a new CBW. */
		msc_cbw_queue();
	}
}

/* Queue the CBW request on the bulk OUT endpoint. */
static void msc_cbw_queue(void)
{
	struct husb_req *req = &msc.cbw_req;

	msc.state = MSC_WAIT_CBW;
	req->buf = msc.cbw;
	req->length = MSC_BOT_CBW_LEN;
	req->zero = 0;
	req->done = msc_cbw_done;
	req->ctx = NULL;
	if (hontoh_usb_ep_queue(msc.ep_out, req) != 0) {
		/* Endpoint not usable; re-armed by the next set_config. */
		msc.state = MSC_DOWN;
	}
}

/* Stall the data endpoint and remember that a CSW is still owed. */
static void msc_stall_for_csw(int dir_in)
{
	if (msc.ep_in != NULL && msc.ep_out != NULL)
		(void)hontoh_usb_ep_stall(dir_in ? msc.ep_in : msc.ep_out, 1);
	msc.csw_owed = 1;
	msc.state = MSC_CSW_WAIT;
}

/* ---- Streaming helpers ------------------------------------------------------------------------- */

/* Queue one IN transfer of `len` bytes from `buf`. */
static void msc_stream_in(const uint8_t *buf, uint32_t len)
{
	struct husb_req *req = &msc.data_req;

	msc.chunk_bytes = len;
	msc.state = MSC_DATA_IN;
	req->buf = (uint8_t *)buf;
	req->length = len;
	req->zero = 0;
	req->done = msc_in_done;
	req->ctx = NULL;
	if (hontoh_usb_ep_queue(msc.ep_in, req) != 0) {
		msc_sense(SENSE_MEDIUM_ERROR, ASC_UNRECOVERABLE_READ);
		msc.csw_status = MSC_CSW_FAIL;
		msc_stall_for_csw(1);
	}
}

/*
 * READ(10) engine: read the next chunk from the backend into msc.chunk
 * and stream it.  Falls back to a stalled-IN + failing CSW when the
 * medium gives up.
 */
static void msc_read_fill(void)
{
	uint32_t want = (msc.lba_end - msc.lba) * MSC_SECTOR;
	uint32_t have = msc.cbw_data_len - msc.xfer_pos;
	uint32_t sectors, extra;

	if (want > MSC_CHUNK_SECTORS * MSC_SECTOR)
		want = MSC_CHUNK_SECTORS * MSC_SECTOR;
	if (have < want)
		want = have;
	if (want == 0u) {
		csw_send();
		return;
	}

	sectors = want / MSC_SECTOR;
	extra = want - sectors * MSC_SECTOR;
	if (extra != 0u)
		sectors++;		/* partial final sector reads whole */

	if (msc.be->read(msc.be->ctx, msc.lba, sectors, msc.chunk) != 0) {
		msc_sense(SENSE_MEDIUM_ERROR, ASC_UNRECOVERABLE_READ);
		msc.csw_status = MSC_CSW_FAIL;
		msc_stall_for_csw(1);
		return;
	}

	msc_stream_in(msc.chunk, want);
}

static void msc_read_done(int status)
{
	if (status != 0) {
		msc_sense(SENSE_MEDIUM_ERROR, ASC_UNRECOVERABLE_READ);
		msc.csw_status = MSC_CSW_FAIL;
		msc_stall_for_csw(1);
		return;
	}

	msc.xfer_pos += msc.chunk_bytes;
	msc.lba += msc.chunk_bytes / MSC_SECTOR;
	if (msc.xfer_pos < msc.cbw_data_len)
		msc_read_fill();
	else
		csw_send();
}

/* Queue one OUT chunk (WRITE(10) engine). */
static void msc_chunk_out(void)
{
	struct husb_req *req = &msc.data_req;
	uint32_t want = (msc.lba_end - msc.lba) * MSC_SECTOR;
	uint32_t have = msc.cbw_data_len - msc.xfer_pos;

	msc.state = MSC_DATA_OUT;
	if (want > MSC_CHUNK_SECTORS * MSC_SECTOR)
		want = MSC_CHUNK_SECTORS * MSC_SECTOR;
	if (have < want)
		want = have;
	if (want == 0u) {
		/* Received everything the host promised. */
		csw_send();
		return;
	}

	req->buf = msc.chunk;
	req->length = want;
	req->zero = 0;
	req->done = msc_out_done;
	req->ctx = NULL;
	if (hontoh_usb_ep_queue(msc.ep_out, req) != 0) {
		msc_sense(SENSE_MEDIUM_ERROR, ASC_UNRECOVERABLE_WRITE);
		msc.csw_status = MSC_CSW_FAIL;
		msc_stall_for_csw(0);
	}
}

static void msc_write_done(int status)
{
	uint32_t sectors;

	if (status != 0) {
		msc_sense(SENSE_MEDIUM_ERROR, ASC_UNRECOVERABLE_WRITE);
		msc.csw_status = MSC_CSW_FAIL;
		msc_stall_for_csw(0);
		return;
	}

	sectors = msc.chunk_bytes / MSC_SECTOR;
	if (msc.be->write(msc.be->ctx, msc.lba, sectors, msc.chunk) != 0) {
		msc_sense(SENSE_MEDIUM_ERROR, ASC_UNRECOVERABLE_WRITE);
		msc.csw_status = MSC_CSW_FAIL;
		msc_stall_for_csw(0);
		return;
	}

	msc.xfer_pos += msc.chunk_bytes;
	msc.lba += sectors;
	if (msc.xfer_pos < msc.cbw_data_len)
		msc_chunk_out();
	else
		csw_send();
}

/* ---- SCSI command responses ---------------------------------------------------------- */

static void scsi_inquiry(uint8_t evpd)
{
	uint32_t alloc;

	if (evpd != 0u) {
		/* Vital product data unsupported. */
		msc_sense(SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND);
		msc.csw_status = MSC_CSW_FAIL;
		csw_send();
		return;
	}

	memset(msc.chunk, 0, 36);
	msc.chunk[0] = 0x00u;		/* direct-access block device  */
	msc.chunk[1] = 0x80u;		/* removable medium            */
	msc.chunk[2] = 0x04u;		/* SPC-2                       */
	msc.chunk[3] = 0x02u;		/* response format             */
	msc.chunk[4] = 36u - 5u;	/* additional length           */
	memcpy(&msc.chunk[8], "Ingenic ", 8);
	memcpy(&msc.chunk[16], "Hontoh MSC     ", 16);
	memcpy(&msc.chunk[32], "1.00", 4);

	/* Allocation length caps the response (f_mass_storage behaviour:
	 * short transfer, remainder becomes CSW residue). */
	alloc = msc.cbw_data_len;
	if (alloc > 36u)
		alloc = 36u;
	msc_stream_in(msc.chunk, alloc);
}

static void scsi_read_capacity(void)
{
	uint32_t blocks = 0;
	uint32_t alloc;

	if (msc.be->capacity(msc.be->ctx, &blocks) != 0 || blocks == 0u) {
		msc_sense(SENSE_NOT_READY, ASC_MEDIUM_NOT_PRESENT);
		msc.csw_status = MSC_CSW_FAIL;
		csw_send();
		return;
	}

	memset(msc.chunk, 0, 8);
	msc.chunk[0] = (uint8_t)((blocks - 1u) >> 24);	/* last LBA */
	msc.chunk[1] = (uint8_t)((blocks - 1u) >> 16);
	msc.chunk[2] = (uint8_t)((blocks - 1u) >> 8);
	msc.chunk[3] = (uint8_t)(blocks - 1u);
	msc.chunk[6] = 0x02u;			/* block size 512 */

	alloc = msc.cbw_data_len;
	if (alloc > 8u)
		alloc = 8u;
	msc_stream_in(msc.chunk, alloc);
}

static void scsi_request_sense(uint8_t desc)
{
	uint32_t alloc;

	if (desc != 0u) {
		msc_sense(SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND);
		msc.csw_status = MSC_CSW_FAIL;
		csw_send();
		return;
	}

	memset(msc.chunk, 0, 18);
	msc.chunk[0] = 0x70u;		/* current errors, fixed format */
	msc.chunk[2] = msc.sense_key;
	msc.chunk[7] = 18u - 7u;	/* additional sense length      */
	msc.chunk[12] = msc.sense_asc;
	msc.chunk[13] = msc.sense_ascq;
	/* Sense data is consumed by this command. */
	msc_sense(SENSE_OK, ASC_NO_SENSE);

	alloc = msc.cbw_data_len;
	if (alloc > 18u)
		alloc = 18u;
	msc_stream_in(msc.chunk, alloc);
}

static void scsi_mode_sense(uint8_t page, int ten)
{
	uint32_t len, alloc;

	if (page != 0x00u && page != 0x3Fu) {
		/* Only the default / all-pages mode header. */
		msc_sense(SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND);
		msc.csw_status = MSC_CSW_FAIL;
		csw_send();
		return;
	}

	memset(msc.chunk, 0, 8);
	if (ten != 0) {
		msc.chunk[0] = 8u;	/* mode data length   */
		len = 8u;
	} else {
		msc.chunk[0] = 4u;
		len = 4u;
	}

	alloc = msc.cbw_data_len;
	if (alloc > len)
		alloc = len;
	msc_stream_in(msc.chunk, alloc);
}

/* ---- Command dispatch -------------------------------------------------------------------- */

static void msc_dispatch(void)
{
	const uint8_t *cbw = msc.cbw;
	uint8_t op = cbw[15];			/* CBWCB[0]   */
	uint32_t data_len = msc.cbw_data_len;

	msc.csw_status = MSC_CSW_OK;
	msc.xfer_pos = 0;
	msc.op = op;

	switch (op) {
	case SCSI_TEST_UNIT_READY:
		if (msc.ejected) {
			msc_sense(SENSE_NOT_READY, ASC_MEDIUM_NOT_PRESENT);
			msc.csw_status = MSC_CSW_FAIL;
		}
		csw_send();
		return;

	case SCSI_REQUEST_SENSE:
		scsi_request_sense(cbw[16] & 1u);	/* CBWCB[1] DESC */
		return;

	case SCSI_INQUIRY:
		scsi_inquiry(cbw[16] & 1u);		/* CBWCB[1] EVPD */
		return;

	case SCSI_READ_CAPACITY:
		scsi_read_capacity();
		return;

	case SCSI_MODE_SENSE_6:
		scsi_mode_sense(cbw[17], 0);		/* CBWCB[2] PC/page */
		return;

	case SCSI_MODE_SENSE_10:
		scsi_mode_sense(cbw[18], 1);
		return;

	case SCSI_PREVENT_ALLOW:
		/* No removable-medium locking semantics to enforce. */
		csw_send();
		return;

	case SCSI_START_STOP_UNIT: {
		uint8_t loej = (cbw[16] >> 1) & 1u;	/* CBWCB[4] LoEj */
		uint8_t start = cbw[17] & 1u;		/* CBWCB[4] Start */

		if (loej != 0u && start == 0u) {
			msc.ejected = 1;
			msc_sense(SENSE_NOT_READY, ASC_MEDIUM_NOT_PRESENT);
		}
		csw_send();
		return;
	}

	case SCSI_SYNCHRONIZE_CACHE:
		/* The backend writes through; nothing to flush. */
		csw_send();
		return;

	case SCSI_READ_10: {
		/* CBWCB[2..5] LBA (BE), CBWCB[7..8] transfer length (BE). */
		uint32_t lba = ((uint32_t)cbw[17] << 24) |
			       ((uint32_t)cbw[18] << 16) |
			       ((uint32_t)cbw[19] << 8) |
			       (uint32_t)cbw[20];
		uint32_t blocks = ((uint32_t)cbw[22] << 8) |
				  (uint32_t)cbw[23];

		if (data_len == 0u) {
			csw_send();
			return;
		}
		if (msc.ejected) {
			msc_sense(SENSE_NOT_READY, ASC_MEDIUM_NOT_PRESENT);
			msc.csw_status = MSC_CSW_FAIL;
			msc_stall_for_csw(1);
			return;
		}
		msc.lba = lba;
		msc.lba_end = lba + blocks;
		if (msc.lba_end < lba) {	/* wrap: bogus block count */
			msc_sense(SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE);
			msc.csw_status = MSC_CSW_FAIL;
			msc_stall_for_csw(1);
			return;
		}
		msc_read_fill();
		return;
	}

	case SCSI_WRITE_10: {
		uint32_t lba = ((uint32_t)cbw[17] << 24) |
			       ((uint32_t)cbw[18] << 16) |
			       ((uint32_t)cbw[19] << 8) |
			       (uint32_t)cbw[20];
		uint32_t blocks = ((uint32_t)cbw[22] << 8) |
				  (uint32_t)cbw[23];

		if (data_len == 0u) {
			csw_send();
			return;
		}
		if (msc.ejected) {
			msc_sense(SENSE_NOT_READY, ASC_MEDIUM_NOT_PRESENT);
			msc.csw_status = MSC_CSW_FAIL;
			msc_stall_for_csw(0);
			return;
		}
		if (data_len < blocks * MSC_SECTOR) {
			/* Host sends less than the command promises: serve
			 * what actually arrives. */
			blocks = data_len / MSC_SECTOR;
		}
		msc.lba = lba;
		msc.lba_end = lba + blocks;
		msc_chunk_out();
		return;
	}

	default:
		msc_sense(SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND);
		msc.csw_status = MSC_CSW_FAIL;
		if (data_len != 0u) {
			/* Host expects data we cannot provide: stall the
			 * data endpoint, CSW follows the halt clear. */
			msc_stall_for_csw((msc.cbw[12] & 0x80u) ? 1 : 0);
		} else {
			csw_send();
		}
		return;
	}
}

/* ---- Endpoint request completions (task context) ----------------------------------------------- */

static void msc_cbw_done(void *ctx, int status)
{
	(void)ctx;

	if (status != 0) {
		/* Reset / closed endpoint: re-armed by the next set_config. */
		msc.state = MSC_DOWN;
		return;
	}

	/* BOT 6.6.1 validity checks. */
	if (msc.cbw[0] != (uint8_t)(MSC_BOT_CBW_SIG & 0xFFu) ||
	    msc.cbw[1] != (uint8_t)((MSC_BOT_CBW_SIG >> 8) & 0xFFu) ||
	    msc.cbw[2] != (uint8_t)((MSC_BOT_CBW_SIG >> 16) & 0xFFu) ||
	    msc.cbw[3] != (uint8_t)((MSC_BOT_CBW_SIG >> 24) & 0xFFu) ||
	    (msc.cbw[12] & 0x7Fu) != 0x00u ||	/* bmCBWFlags reserved   */
	    (msc.cbw[13] & 0xF0u) != 0x00u ||	/* bCBWLUN reserved      */
	    (msc.cbw[13] & 0x0Fu) >= MSC_LUN_COUNT ||
	    (msc.cbw[14] & 0xE0u) != 0x00u ||	/* bCBWCBLength reserved */
	    (msc.cbw[14] & 0x1Fu) == 0x00u ||
	    msc.cbw[15] == 0x00u) {
		/* Invalid CBW: reset recovery - stall both endpoints; the
		 * host issues the BOT reset and clear-halts. */
		(void)hontoh_usb_ep_stall(msc.ep_in, 1);
		(void)hontoh_usb_ep_stall(msc.ep_out, 1);
		msc.state = MSC_BROKEN;
		return;
	}

	msc.cbw_tag = (uint32_t)msc.cbw[4] | ((uint32_t)msc.cbw[5] << 8) |
		      ((uint32_t)msc.cbw[6] << 16) |
		      ((uint32_t)msc.cbw[7] << 24);
	msc.cbw_data_len = (uint32_t)msc.cbw[8] |
			   ((uint32_t)msc.cbw[9] << 8) |
			   ((uint32_t)msc.cbw[10] << 16) |
			   ((uint32_t)msc.cbw[11] << 24);

	msc_dispatch();
}

static void msc_in_done(void *ctx, int status)
{
	(void)ctx;

	switch (msc.state) {
	case MSC_DATA_IN:
		if (msc.op == SCSI_READ_10) {
			msc_read_done(status);
		} else if (status != 0) {
			msc.csw_status = MSC_CSW_FAIL;
			msc_stall_for_csw(1);
		} else {
			msc.xfer_pos += msc.chunk_bytes;
			csw_send();
		}
		break;
	case MSC_SEND_CSW:
		/* CSW is out: back to CBW wait (or broken recovery). */
		if (status != 0) {
			msc.state = MSC_BROKEN;
			(void)hontoh_usb_ep_stall(msc.ep_in, 1);
			(void)hontoh_usb_ep_stall(msc.ep_out, 1);
		} else {
			msc_cbw_queue();
		}
		break;
	default:
		break;
	}
}

static void msc_out_done(void *ctx, int status)
{
	(void)ctx;

	if (msc.state == MSC_DATA_OUT)
		msc_write_done(status);
}

/* ---- Class interface --------------------------------------------------------------------------- */

static int msc_setup(const struct husb_setup *s);
static int msc_set_config(uint8_t config_value);
static void msc_reset_cb(void);
static void msc_disconnect_cb(void);
static void msc_halt_changed_cb(uint8_t epaddr, int stalled);

static const struct hontoh_usb_class msc_class = {
	"mass-storage",
	msc_setup,
	msc_set_config,
	msc_reset_cb,
	msc_disconnect_cb,
	NULL,			/* suspend                                */
	NULL,			/* resume                                 */
	NULL,			/* speed_changed                          */
	msc_halt_changed_cb,
	NULL			/* control_out: MSC has no OUT ctrl data  */
};

/* Bus reset: configuration is gone; the host re-enumerates.  Pending
 * requests were already killed by the core with ESHUTDOWN. */
static void msc_reset_cb(void)
{
	msc_teardown_eps();
	msc.state = MSC_DOWN;
	msc_sense(SENSE_UNIT_ATTENTION, ASC_MEDIA_CHANGED);
}

static void msc_disconnect_cb(void)
{
	msc_teardown_eps();
	msc.state = MSC_DOWN;
}

static void msc_halt_changed_cb(uint8_t epaddr, int stalled)
{
	if (stalled != 0)
		return;

	switch (msc.state) {
	case MSC_CSW_WAIT:
		/* Data endpoint unstalled after a failed command: send the
		 * CSW the host is now waiting for. */
		if ((epaddr & 0x7Fu) == 1u && msc.csw_owed != 0u) {
			msc.csw_owed = 0;
			csw_send();
		}
		break;
	case MSC_BROKEN:
		/* Reset recovery complete once both EPs are cleared. */
		if ((epaddr & 0x7Fu) == 1u &&
		    !hontoh_usb_ep_halted(msc.ep_in) &&
		    !hontoh_usb_ep_halted(msc.ep_out)) {
			msc_sense(SENSE_OK, ASC_NO_SENSE);
			msc_cbw_queue();
		}
		break;
	default:
		break;
	}
}

static int msc_setup(const struct husb_setup *s)
{
	uint8_t req = s->bRequest;
	uint8_t type = s->bmRequestType;

	/* Class-specific requests to the MSC interface. */
	if ((type & 0x60u) == 0x20u && (type & 0x1Fu) == 0x01u) {
		switch (req) {
		case 0xFEu: {		/* Get Max LUN */
			static const uint8_t maxlun = MSC_LUN_COUNT - 1u;

			return hontoh_usb_control_reply(&maxlun, 1);
		}
		case 0xFFu:		/* Bulk-Only Mass Storage Reset */
			/* Stall both EPs; the host clears them, we re-arm. */
			(void)hontoh_usb_ep_stall(msc.ep_in, 1);
			(void)hontoh_usb_ep_stall(msc.ep_out, 1);
			msc.state = MSC_BROKEN;
			return hontoh_usb_control_status_zlp();
		default:
			return -1;
		}
	}

	/* Standard requests the core does not handle itself. */
	if ((type & 0x60u) != 0u)
		return -1;

	switch (req) {
	case HUSB_REQ_GET_DESCRIPTOR: {
		uint8_t kind = (uint8_t)(s->wValue >> 8);
		uint8_t idx = (uint8_t)(s->wValue & 0xFFu);
		uint16_t len = s->wLength;

		switch (kind) {
		case HUSB_DESC_DEVICE:
			if (len > sizeof(msc_device_desc))
				len = sizeof(msc_device_desc);
			return hontoh_usb_control_reply(msc_device_desc, len);
		case HUSB_DESC_CONFIG:
			if (len > sizeof(msc_config_desc))
				len = sizeof(msc_config_desc);
			return hontoh_usb_control_reply(msc_config_desc, len);
		case HUSB_DESC_STRING:
			switch (idx) {
			case 0:
				return hontoh_usb_control_reply(msc_langid_desc,
								(uint16_t)sizeof(msc_langid_desc));
			case 1: {
				uint16_t n;
				const uint8_t *d = string_desc(MSC_MANUFACTURER,
							       &n);

				return hontoh_usb_control_reply(d, n);
			}
			case 2: {
				uint16_t n;
				const uint8_t *d = string_desc(MSC_PRODUCT, &n);

				return hontoh_usb_control_reply(d, n);
			}
			case 3: {
				uint16_t n;
				const uint8_t *d = string_desc(MSC_SERIAL, &n);

				return hontoh_usb_control_reply(d, n);
			}
			default:
				return -1;	/* STALL: no such string */
			}
		case HUSB_DESC_QUALIFIER:
			if (len > sizeof(msc_qualifier_desc))
				len = sizeof(msc_qualifier_desc);
			return hontoh_usb_control_reply(msc_qualifier_desc,
							len);
		default:
			return -1;
		}
	}
	case HUSB_REQ_GET_CONFIG: {
		static const uint8_t one = 1u;

		return hontoh_usb_control_reply(&one, 1);
	}
	case HUSB_REQ_SET_CONFIG:
		/* Applied by msc_set_config (class set_config hook). */
		return hontoh_usb_control_status_zlp();
	case HUSB_REQ_GET_INTERFACE: {
		static const uint8_t zero = 0u;

		return hontoh_usb_control_reply(&zero, 1);
	}
	case HUSB_REQ_SET_INTERFACE:
		/* Single alt-setting; accept. */
		return hontoh_usb_control_status_zlp();
	default:
		return -1;
	}
}

static void msc_teardown_eps(void)
{
	if (msc.ep_out != NULL) {
		(void)hontoh_usb_ep_close(msc.ep_out);
		msc.ep_out = NULL;
	}
	if (msc.ep_in != NULL) {
		(void)hontoh_usb_ep_close(msc.ep_in);
		msc.ep_in = NULL;
	}
}

static int msc_set_config(uint8_t config_value)
{
	if (config_value == 0u) {
		/* Deconfigure. */
		msc_teardown_eps();
		msc.state = MSC_DOWN;
		return 0;
	}

	/* Re-arm from scratch. */
	msc_teardown_eps();

	msc.ep_in = hontoh_usb_ep_open(MSC_EP_IN, HUSB_XFER_BULK,
				       MSC_SECTOR);
	msc.ep_out = hontoh_usb_ep_open(MSC_EP_OUT, HUSB_XFER_BULK,
					MSC_SECTOR);
	if (msc.ep_in == NULL || msc.ep_out == NULL) {
		msc_teardown_eps();
		return -1;
	}

	msc.ejected = 0;
	msc.csw_owed = 0;
	msc.op = 0;
	msc_sense(SENSE_UNIT_ATTENTION, ASC_MEDIA_CHANGED);
	msc_cbw_queue();
	return 0;
}

/* ---- Public API --------------------------------------------------------------------------------- */

int hontoh_usb_msc_start(void)
{
	int rc;

	if (msc.sd_mtx_ready == 0 && tron_kernel_ready()) {
		T_CMTX cm;

		memset(&cm, 0, sizeof(cm));
		msc.sd_mtx = tk_cre_mtx(&cm);
		msc.sd_mtx_ready = msc.sd_mtx > 0;
	}

	rc = hontoh_usb_init();
	if (rc != 0)
		return rc;
	if (msc.be == NULL)
		msc.be = &msc_sd_backend;
	rc = hontoh_usb_register_class(&msc_class);
	if (rc != 0)
		return rc;
	return hontoh_usb_connect();
}

int hontoh_usb_msc_stop(void)
{
	(void)hontoh_usb_disconnect();
	(void)hontoh_usb_register_class(NULL);
	msc_teardown_eps();
	msc.state = MSC_DOWN;
	return 0;
}

/* 1 while a host has configured the gadget (mass storage in use). */
int hontoh_usb_msc_active(void)
{
	return msc.state != MSC_DOWN &&
	       hontoh_usb_state() == HUSB_STATE_CONFIGURED;
}

/* 1 after the host issued START STOP UNIT with LoEj and Start=0 (eject). */
int hontoh_usb_msc_ejected(void)
{
	return msc.ejected;
}

/*
 * Replace the backing storage.  The default backend exports TF slot 0.
 * Call before hontoh_usb_msc_start() (or while stopped): switching under
 * a live host would corrupt the block map.
 */
int hontoh_usb_msc_set_backend(const struct hontoh_usb_msc_backend *be)
{
	if (hontoh_usb_msc_active())
		return -1;
	msc.be = be ? be : &msc_sd_backend;
	return 0;
}
