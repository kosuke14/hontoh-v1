/*
 * Hontoh RTOS - X1600E SFC SPI-NAND driver (read-only, polling).
 *
 * Bare-metal port of the Ingenic U-Boot jz_sfc_v2 NAND driver:
 *   u-boot/drivers/mtd/devices/jz_sfc_v2/jz_sfc_common.c   (controller)
 *   u-boot/drivers/mtd/devices/jz_sfc_v2/jz_sfc_nand.c     (NAND layer)
 *   u-boot/drivers/mtd/devices/jz_sfc_v2/nand_device files   (chip tables)
 *   u-boot/arch/mips/include/asm/arch-x1600/{sfc.h,spinand*.h}
 *   u-boot/arch/mips/cpu/xburst/x1600/clk.c                (SFCCDR math)
 * split so that everything Linux-specific (MTD, lists, linker tables,
 * kmalloc, IRQ) is replaced by static state and polling.
 *
 * What is ported (read path only - the driver serves the read-only
 * HONTOHAS1 asset archive, see rtos/docs/ASSETS.md):
 *   - controller init (CDT mode, threshold, timings, CPU FIFO ops)
 *   - CDT programming for reset / RDID / get+set feature / page read
 *     (standard + quad) / block erase / ECC status
 *   - chip identification through 0x9F (RDID) against the vendor
 *     parameter tables (GigaDevice, Winbond, Macronix, XTX x3 variants,
 *     FORESEE, Dosilicon, ATO - the tables likely on V1 hardware)
 *   - page read to cache + read from cache with the chip's internal
 *     ECC enabled; per-vendor ECC status decode (corrected bit count
 *     reported, uncorrectable -> -EIO)
 *   - raw byte read, page+OOB read, bad-block check
 *
 * Not ported: program/erase execution, BBT, reserved partitions, DMA
 * mode, NOR support, burner/cloner paths.  Erase/program CDT entries
 * are still written so a future write path only needs the transfer
 * functions.
 *
 * Hardware facts (SDK + stock firmware, see rtos/include/hontoh/nand.h):
 *   SFC @ 0x13440000 (kseg1 0xB3440000), CLKGR0 bit 2, CPM_SFCCDR 0x74,
 *   pins PC17..PC22 UAE function 0 (stock dts sfc-pin), 200 MHz.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "hontoh/platform.h"
#include "hontoh/nand.h"
#include "x1600_regs.h"

/* ---- compile-time trace (off by default, console via UART) -------------- */

#ifdef SFC_NAND_TRACE
#define SFC_TRACE(s)	x1600_uart_puts(s)
#else
#define SFC_TRACE(s)	((void)0)
#endif

/* ---- SFC register map (u-boot asm/arch-x1600/sfc.h) --------------------- */

#define X1600_SFC_BASE		0x13440000u

#define SFC_GLB			0x0000u
#define SFC_DEV_CONF		0x0004u
#define SFC_DEV_STA_EXP		0x0008u
#define SFC_DEV_STA_RT		0x000cu
#define SFC_DEV_STA_MSK		0x0010u
#define SFC_TRAN_CONF0(n)	(0x0014u + ((n) * 4u))
#define SFC_TRAN_LEN		0x002cu
#define SFC_DEV_ADDR(n)		(0x0030u + ((n) * 4u))
#define SFC_DEV_ADDR_PLUS(n)	(0x0048u + ((n) * 4u))
#define SFC_MEM_ADDR		0x0060u
#define SFC_TRIG		0x0064u
#define SFC_SR			0x0068u
#define SFC_SCR			0x006cu
#define SFC_INTC		0x0070u
#define SFC_CGE			0x0078u
#define SFC_CMD_IDX		0x007cu
#define SFC_COL_ADDR		0x0080u
#define SFC_ROW_ADDR		0x0084u
#define SFC_STA_ADDR0		0x0088u
#define SFC_STA_ADDR1		0x008cu
#define SFC_DES_ADDR		0x0090u
#define SFC_GLB1		0x0094u
#define SFC_TRAN_CONF1(n)	(0x009cu + ((n) * 4u))
#define SFC_CDT			0x0800u
#define SFC_RM_DR		0x1000u

/* SFC_GLB */
#define GLB_THRESHOLD_OFFSET	7u
#define GLB_THRESHOLD_MSK	(0x3fu << GLB_THRESHOLD_OFFSET)
#define GLB_OP_MODE		(1u << 6)	/* 0=slave(CPU) 1=DMA   */
#define GLB_CDT_EN		(1u << 14)
#define GLB_BURST_MD_MSK	(0x3u << 0)

/* SFC_DEV_CONF */
#define DEV_CONF_SMP_DELAY_OFFSET 16u
#define DEV_CONF_SMP_DELAY_MSK	(0x1fu << DEV_CONF_SMP_DELAY_OFFSET)
#define DEV_CONF_SMP_DELAY_180	4u
#define DEV_CONF_CEDL		(1u << 2)
#define DEV_CONF_HOLDDL		(1u << 1)
#define DEV_CONF_WPDL		(1u << 0)
#define DEV_CONF_THOLD_OFFSET	11u
#define DEV_CONF_THOLD_MSK	(0x3u << DEV_CONF_THOLD_OFFSET)
#define DEV_CONF_TSETUP_OFFSET	9u
#define DEV_CONF_TSETUP_MSK	(0x3u << DEV_CONF_TSETUP_OFFSET)
#define DEV_CONF_TSH_OFFSET	5u
#define DEV_CONF_TSH_MSK	(0xfu << DEV_CONF_TSH_OFFSET)
#define DEV_CONF_CPHA		(1u << 4)
#define DEV_CONF_CPOL		(1u << 3)

/* SFC_TRAN_CONF0 */
#define TRAN_CONF0_ADDR_WIDTH_OFFSET 26u
#define TRAN_CONF0_ADDR_WIDTH_MSK	(0x7u << TRAN_CONF0_ADDR_WIDTH_OFFSET)
#define TRAN_CONF0_POLL_OFFSET	25u
#define TRAN_CONF0_CMDEN	(1u << 24)
#define TRAN_CONF0_FMAT_OFFSET	23u
#define TRAN_CONF0_DMYBITS_OFFSET 17u
#define TRAN_CONF0_DMYBITS_MSK	(0x3fu << TRAN_CONF0_DMYBITS_OFFSET)
#define TRAN_CONF0_CMD_MSK	0xffffu

/* SFC_TRAN_CONF1 */
#define TRAN_CONF1_TRAN_MODE_OFFSET 4u
#define TRAN_CONF1_TRAN_MODE_MSK (0xfu << TRAN_CONF1_TRAN_MODE_OFFSET)

/* SFC_TRIG / SFC_SR / SFC_SCR / SFC_INTC */
#define TRIG_FLUSH		(1u << 2)
#define TRIG_STOP		(1u << 1)
#define TRIG_START		(1u << 0)
#define SR_END			(1u << 4)
#define SR_TRAN_REQ		(1u << 3)
#define SR_RECE_REQ		(1u << 2)
#define SR_OVER			(1u << 1)
#define SR_UNDER		(1u << 0)
#define CLR_END			(1u << 4)
#define CLR_TREQ		(1u << 3)
#define CLR_RREQ		(1u << 2)
#define CLR_OVER		(1u << 1)
#define CLR_UNDER		(1u << 0)

/* SFC_CMD_IDX */
#define CMD_IDX_MSK		0x3fu
#define CDT_DATAEN_MSK		(1u << 31)
#define CDT_DATAEN_OFF		31u
#define CDT_DIR_MSK		(1u << 30)
#define CDT_DIR_OFF		30u

/* transfer modes (TM_*) and constants */
#define TM_STD_SPI		0u
#define TM_QI_QO_SPI		5u
#define THRESHOLD		32u
#define N_MAX			6u
#define ENABLE			1u
#define DISABLE			0u

/* CPM SFCCDR (clk-x1600.c: mux [31:30], ce 27, busy 28, stop 29, div [7:0]) */
#define X1600_CPM_SFCCDR	(X1600_CPM(0x74u))
#define X1600_CPM_CPEPCR	(X1600_CPM(0x18u))
#define SFCCDR_CE		(1u << 27)
#define SFCCDR_BUSY		(1u << 28)
#define SFCCDR_STOP		(1u << 29)
#define SFCCDR_MUX_SFT		30u
#define SFCCDR_DIV_MSK		0xffu

#define SFC_NAND_RATE_HZ	100000000u	/* V1 SPL/Halley6 CONFIG_SFC_NAND_RATE */

/* ---- CDT (command description table) ------------------------------------- */

/* CDT index values, u-boot asm/arch-x1600/spinand.h */
enum {
	NAND_RESET = 0,
	NAND_TRY_ID,
	NAND_TRY_ID_DMY,
	NAND_SET_FEATURE,
	NAND_GET_FEATURE,
	NAND_STANDARD_READ_TO_CACHE,
	NAND_STANDARD_READ_GET_FEATURE,
	NAND_STANDARD_READ_FROM_CACHE,
	NAND_QUAD_READ_TO_CACHE,
	NAND_QUAD_READ_GET_FEATURE,
	NAND_QUAD_READ_FROM_CACHE,
	NAND_STANDARD_WRITE_ENABLE,
	NAND_STANDARD_WRITE_TO_CACHE,
	NAND_STANDARD_WRITE_EXEC,
	NAND_STANDARD_WRITE_GET_FEATURE,
	NAND_QUAD_WRITE_ENABLE,
	NAND_QUAD_WRITE_TO_CACHE,
	NAND_QUAD_WRITE_EXEC,
	NAND_QUAD_WRITE_GET_FEATURE,
	NAND_ERASE_WRITE_ENABLE,
	NAND_BLOCK_ERASE,
	NAND_ERASE_GET_FEATURE,
	NAND_ECC_STATUS_READ,
	NAND_MAX_INDEX		/* 23 used of 32 hardware slots */
};

struct sfc_cdt {
	uint32_t link;		/* TRAN_CONF1 layout + link bit 31 */
	uint32_t xfer;		/* TRAN_CONF0 layout               */
	uint32_t sta_exp;
	uint32_t sta_msk;
};

/* stage address kinds (CDT link field bits [1:0]) */
#define CDT_COL_ADDR		0u
#define CDT_ROW_ADDR		1u
#define CDT_STA_ADDR0		2u
#define CDT_STA_ADDR1		3u
#define CDT_DEFAULT_ADDRMODE	0u

#define CMD_XFER(ADDR_WIDTH, POLL_EN, DMY_BITS, DATA_EN, CMD) (	    \
	(((uint32_t)(ADDR_WIDTH) << TRAN_CONF0_ADDR_WIDTH_OFFSET) &	    \
		TRAN_CONF0_ADDR_WIDTH_MSK)				    \
	| ((uint32_t)(POLL_EN) << TRAN_CONF0_POLL_OFFSET)		    \
	| TRAN_CONF0_CMDEN						    \
	| (0u << TRAN_CONF0_FMAT_OFFSET)				    \
	| (((uint32_t)(DMY_BITS) << TRAN_CONF0_DMYBITS_OFFSET) &	    \
		TRAN_CONF0_DMYBITS_MSK)					    \
	| ((uint32_t)(DATA_EN) << 16u)					    \
	| ((uint32_t)(CMD) & TRAN_CONF0_CMD_MSK))

#define CMD_LINK(LINK, ADDRMODE, TRAN_MODE) (				    \
	(((uint32_t)(LINK)) << 31) |					    \
	(((uint32_t)(TRAN_MODE) << TRAN_CONF1_TRAN_MODE_OFFSET) &	    \
		TRAN_CONF1_TRAN_MODE_MSK) | (uint32_t)(ADDRMODE))

/* ---- SPI-NAND commands / registers (spinand_cmd.h) ----------------------- */

#define SPINAND_CMD_RDID		0x9fu
#define SPINAND_CMD_WREN		0x06u
#define SPINAND_CMD_PRO_LOAD		0x02u
#define SPINAND_CMD_PRO_LOAD_X4		0x32u
#define SPINAND_CMD_PRO_EN		0x10u
#define SPINAND_CMD_PARD		0x13u	/* page read to cache   */
#define SPINAND_CMD_RDCH_X4		0x6bu	/* quad read from cache */
#define SPINAND_CMD_FRCH		0x0bu	/* fast read from cache */
#define SPINAND_CMD_ERASE_128K		0xd8u
#define SPINAND_CMD_GET_FEATURE		0x0fu
#define SPINAND_CMD_SET_FEATURE		0x1fu
#define SPINAND_CMD_RESET		0xffu

#define SPINAND_ADDR_PROTECT	0xa0u
#define SPINAND_ADDR_STATUS	0xc0u
#define SPINAND_ADDR_FEATURE	0xb0u

#define SPINAND_IS_BUSY		(1u << 0)

/* plane handling (nand_common.h): 64 pages per plane pair */
#define NAND_PLANE_PAGES_SH	6u

/* ---- chip parameter table (nand_device files) ------------------------------- */

struct nand_param {
	uint32_t pagesize;
	uint32_t blocksize;
	uint32_t oobsize;
	uint32_t flashsize;
	uint16_t tHOLD;		/* ns */
	uint16_t tSETUP;	/* ns */
	uint16_t tSHSL_R;	/* ns */
	uint16_t tSHSL_W;	/* ns */
	uint8_t plane_select;
	uint8_t ecc_max;
	uint8_t need_quad;
};

struct nand_id {
	uint16_t id_device;	/* low byte id, or 16-bit id (Winbond) */
	const char *name;
	const struct nand_param *param;
};

struct nand_device {
	uint8_t id_manufactory;
	uint8_t id_count;
	const struct nand_id *ids;
};

/* --- GigaDevice (nand_device/gd_nand.c) ------------------------------------ */

static const struct nand_param gd_params[15] = {
	[0] = { 2*1024, 2*1024*64, 128, 2*1024*64*1024,
		5, 5, 20, 20, 0, 0x8, 1 },	/* GD5F1GQ4UB    */
	[1] = { 2*1024, 2*1024*64, 128, 2*1024*64*2048,
		5, 5, 20, 20, 0, 0x8, 1 },	/* GD5F2GQ4UB    */
	[2] = { 4*1024, 4*1024*64, 256, 4*1024*64*2048,
		5, 5, 20, 20, 0, 0x8, 1 },	/* GD5F4GQ4UB    */
	[3] = { 2*1024, 2*1024*64, 128, 2*1024*64*1024,
		5, 5, 20, 20, 0, 0x8, 1 },	/* GD5F1GQ4UC    */
	[4] = { 2*1024, 2*1024*64, 128, 2*1024*64*2048,
		5, 5, 20, 20, 0, 0x8, 1 },	/* GD5F2GQ4UC    */
	[5] = { 4*1024, 4*1024*64, 256, 4*1024*64*2048,
		5, 5, 20, 20, 0, 0x8, 1 },	/* GD5F4GQ4UC    */
	[6] = { 2*1024, 2*1024*64,  64, 2*1024*64*1024,
		5, 5, 20, 20, 0, 0x8, 1 },	/* GD5F1GQ4RF    */
	[7] = { 2*1024, 2*1024*64,  64, 2*1024*64*1024,
		5, 5, 20, 20, 0, 0x4, 1 },	/* GD5F1GQ5UE    */
	[8] = { 2*1024, 2*1024*64,  64, 2*1024*64*2048,
		5, 5, 20, 20, 0, 0x4, 1 },	/* GD5F2GQ5UE    */
	[9] = { 2*1024, 2*1024*64,  64, 2*1024*64*4096,
		20, 20, 20, 20, 0, 0x4, 1 },	/* GD5F4GQ6UE    */
	[10] = { 2*1024, 2*1024*64,  64, 2*1024*64*2048,
		5, 5, 20, 20, 0, 0x4, 1 },	/* GD5F2GQ5UF    */
	[11] = { 2*1024, 2*1024*64,  64, 2*1024*64*2048,
		5, 5, 20, 20, 0, 0x8, 1 },	/* GD5F2GM7UE    */
	[12] = { 2*1024, 2*1024*64,  64, 2*1024*64*1024,
		5, 5, 20, 20, 0, 0x8, 1 },	/* GD5F1GM7UE    */
	[13] = { 2*1024, 2*1024*64,  64, 2*1024*64*2048,
		5, 5, 20, 20, 0, 0x4, 1 },	/* GD5F2GQ5UExxH */
	[14] = { 2*1024, 2*1024*64,  64, 2*1024*64*4096,
		5, 5, 20, 20, 0, 0x8, 1 },	/* GD5F4GM8UE    */
};

static const struct nand_id gd_ids[15] = {
	{ 0xD1, "GD5F1GQ4UB", &gd_params[0] },
	{ 0xD2, "GD5F2GQ4UB", &gd_params[1] },
	{ 0xD4, "GD5F4GQ4UB", &gd_params[2] },
	{ 0xB1, "GD5F1GQ4UC", &gd_params[3] },
	{ 0xB2, "GD5F2GQ4UC", &gd_params[4] },
	{ 0xB468, "GD5F4GQ4UC", &gd_params[5] },
	{ 0xA1, "GD5F1GQ4RF", &gd_params[6] },
	{ 0x51, "GD5F1GQ5UE", &gd_params[7] },
	{ 0x52, "GD5F2GQ5UE", &gd_params[8] },
	{ 0x55, "GD5F4GQ6UE", &gd_params[9] },
	{ 0x61, "GD5F2GQ5UF", &gd_params[10] },
	{ 0x92, "GD5F2GM7UE", &gd_params[11] },
	{ 0x91, "GD5F1GM7UE", &gd_params[12] },
	{ 0x32, "GD5F2GQ5UExxH", &gd_params[13] },
	{ 0x95, "GD5F4GM8UE", &gd_params[14] },
};

/* --- Winbond (winbond_nand.c) ----------------------------------------------- */

static const struct nand_param winbond_params[3] = {
	[0] = { 2*1024, 2*1024*64,  64, 2*1024*64*1024,
		5, 5, 10, 50, 0, 0x4, 1 },	/* W25N01GV */
	[1] = { 2*1024, 2*1024*64, 128, 2*1024*64*2048,
		5, 5, 10, 50, 1, 0x4, 1 },	/* W25N02KV */
	[2] = { 2*1024, 2*1024*64, 128, 1*1024*64*2048,
		5, 5, 10, 50, 1, 0x4, 1 },	/* W25N01KV */
};

static const struct nand_id winbond_ids[3] = {
	{ 0xAA21, "W25N01GVZEIG", &winbond_params[0] },
	{ 0xAA22, "W25N02KVxxIR", &winbond_params[1] },
	{ 0xAE21, "W25N01KVxxIR", &winbond_params[2] },
};

/* --- Macronix (mxic_nand.c) -------------------------------------------------- */

static const struct nand_param mxic_params[5] = {
	[0] = { 2*1024, 2*1024*64,  64, 2*1024*64*1024,
		4, 4, 100, 100, 0, 0x4, 1 },	/* MX35LF1GE4AB */
	[1] = { 2*1024, 2*1024*64,  64, 2*1024*64*2048,
		4, 4, 100, 100, 1, 0x4, 1 },	/* MX35LF2GE4AB */
	[2] = { 2*1024, 2*1024*64,  64, 2*1024*64*2048,
		4, 4, 100, 100, 0, 0x8, 1 },	/* MX35LF2GE4AD */
	[3] = { 4*1024, 4*1024*64, 128, 4*1024*64*2048,
		4, 4, 100, 100, 0, 0x8, 1 },	/* MX35LF4GE4AD */
	[4] = { 2*1024, 2*1024*64,  64, 2*1024*64*2048,
		4, 4, 100, 100, 0, 0x8, 1 },	/* MX35UF2GE4AD */
};

static const struct nand_id mxic_ids[5] = {
	{ 0x12, "MX35LF1GE4AB", &mxic_params[0] },
	{ 0x22, "MX35LF2GE4AB", &mxic_params[1] },
	{ 0x26, "MX35LF2GE4AD", &mxic_params[2] },
	{ 0x37, "MX35LF4GE4AD", &mxic_params[3] },
	{ 0xA6, "MX35UF2GE4AD", &mxic_params[4] },
};

/* --- FORESEE (foresee_nand.c) ------------------------------------------------- */

static const struct nand_param fs_params[8] = {
	[0] = { 2*1024, 2*1024*64,  64, 2*1024*64*1024,
		5, 5, 20, 20, 0, 0x4, 1 },	/* FS35ND01G-V1 */
	[1] = { 2*1024, 2*1024*64,  64, 2*1024*64*1024,
		5, 5, 20, 20, 0, 0x4, 1 },	/* FS35ND01G-V2 */
	[2] = { 2*1024, 2*1024*64,  64, 2*1024*64*2048,
		5, 5, 20, 20, 0, 0x4, 1 },	/* FS35ND02G    */
	[3] = { 2*1024, 2*1024*64,  64, 2*1024*64*1024,
		5, 5, 20, 20, 0, 0x4, 1 },	/* FS35ND01G-S1 */
	[4] = { 2*1024, 2*1024*64,  64, 2*1024*64*1024,
		5, 5, 20, 20, 0, 0x1, 1 },	/* FS35SQA001G  */
	[5] = { 2*1024, 2*1024*64,  64, 2*1024*64*512,
		5, 5, 20, 20, 0, 0x1, 1 },	/* FS35SQA512M  */
	[6] = { 2*1024, 2*1024*64,  64, 2*1024*64*2048,
		5, 5, 20, 20, 0, 0x1, 1 },	/* FS35SQA002G  */
	[7] = { 4*1024, 4*1024*64, 128, 4*1024*64*2048,
		5, 5, 20, 20, 0, 0x8, 1 },	/* FS35SQA004G  */
};

static const struct nand_id fs_ids[8] = {
	{ 0xA1, "FS35ND01G-V1", &fs_params[0] },
	{ 0xB1, "FS35ND01G-V2", &fs_params[1] },
	{ 0xEB, "FS35ND02G",    &fs_params[2] },
	{ 0xEA, "FS35ND01G-S1", &fs_params[3] },
	{ 0x71, "FS35SQA001G",  &fs_params[4] },
	{ 0x70, "FS35SQA512M",  &fs_params[5] },
	{ 0x72, "FS35SQA002G",  &fs_params[6] },
	{ 0x53, "FS35SQA004G",  &fs_params[7] },
};

/* --- Dosilicon (dosilicon_nand.c) ---------------------------------------------- */

static const struct nand_param ds_params[6] = {
	[0] = { 2*1024, 2*1024*64,  64, 2*1024*64*1024,
		5, 5, 100, 100, 0, 0x4, 1 },	/* DS35Q1GAXXX  */
	[1] = { 2*1024, 2*1024*64,  64, 2*1024*64*2048,
		5, 5, 100, 100, 1, 0x4, 1 },	/* DS35Q2GAXXX  */
	[2] = { 2*1024, 2*1024*64, 128, 2*1024*64*2048,
		5, 5, 100, 100, 1, 0x8, 1 },	/* DS35Q2GBXXX  */
	[3] = { 2*1024, 2*1024*64,  64, 2*1024*64*1024,
		5, 5, 100, 100, 0, 0x4, 1 },	/* DS35M1GA-1V8 */
	[4] = { 2*1024, 2*1024*64,  64, 2*1024*64*2048,
		5, 5, 100, 100, 1, 0x4, 1 },	/* DS35Q2GA-1V8 */
	[5] = { 2*1024, 2*1024*64, 128, 2*1024*64*1024,
		5, 5, 100, 100, 1, 0x8, 1 },	/* DS35X1GBXXX  */
};

static const struct nand_id ds_ids[6] = {
	{ 0x71, "DS35Q1GAXXX", &ds_params[0] },
	{ 0x72, "DS35Q2GAXXX", &ds_params[1] },
	{ 0xF2, "DS35Q2GBXXX", &ds_params[2] },
	{ 0x21, "DS35M1GA-1V8", &ds_params[3] },
	{ 0x22, "DS35Q2GA-1V8", &ds_params[4] },
	{ 0xF1, "DS35X1GBXXX", &ds_params[5] },
};

/* --- XTX PN series (xtx_nand.c) ------------------------------------------------- */

static const struct nand_param xtx_params[3] = {
	[0] = { 2*1024, 2*1024*64, 128, 2*1024*64*1024,
		5, 5, 20, 20, 0, 0x8, 1 },	/* PN26G01AW */
	[1] = { 2*1024, 2*1024*64, 128, 2*1024*64*2048,
		5, 5, 20, 20, 0, 0x8, 1 },	/* PN26G02AW */
	[2] = { 2*1024, 2*1024*64, 128, 2*1024*64*1024,
		5, 5, 20, 20, 0, 0x8, 1 },	/* PN26Q01AW */
};

static const struct nand_id xtx_ids[3] = {
	{ 0xE1, "PN26G01AW", &xtx_params[0] },
	{ 0xE2, "PN26G02AW", &xtx_params[1] },
	{ 0xC1, "PN26Q01AW", &xtx_params[2] },
};

/* --- XTX XT26 mid 0x0B (xtx_mid0b_nand.c) ---------------------------------------- */

static const struct nand_param xtx0b_params[5] = {
	[0] = { 2*1024, 2*1024*64,  64, 2*1024*64*1024,
		5, 20, 20, 20, 0, 0x8, 1 },	/* XT26G01A */
	[1] = { 2*1024, 2*1024*64,  64, 2*1024*64*2048,
		5, 20, 20, 20, 0, 0x4, 1 },	/* XT26G02B */
	[2] = { 2*1024, 2*1024*64, 128, 2*1024*64*1024,
		5, 20, 20, 20, 0, 0x8, 1 },	/* XT26G01C */
	[3] = { 2*1024, 2*1024*64, 128, 2*1024*64*2048,
		5, 20, 20, 20, 0, 0x8, 1 },	/* XT26G02C */
	[4] = { 2*1024, 2*1024*64, 128, 2*1024*64*2048,
		5, 20, 20, 20, 0, 0x8, 1 },	/* XT26G02D */
};

static const struct nand_id xtx0b_ids[5] = {
	{ 0xE1, "XT26G01A", &xtx0b_params[0] },
	{ 0xF2, "XT26G02B", &xtx0b_params[1] },
	{ 0x11, "XT26G01C", &xtx0b_params[2] },
	{ 0x12, "XT26G02C", &xtx0b_params[3] },
	{ 0x32, "XT26G02D", &xtx0b_params[4] },
};

/* --- XTX XT26G02E mid 0x2C (xtx_mid2c_nand.c) ------------------------------------- */

static const struct nand_param xtx2c_params[1] = {
	[0] = { 2*1024, 2*1024*64, 64, 2*1024*64*2048,
		4, 4, 30, 30, 1, 0x8, 1 },	/* XT26G02E / NM5A02G01A */
};

static const struct nand_id xtx2c_ids[1] = {
	{ 0x24, "XT26G02E", &xtx2c_params[0] },
};

/* --- ATO (ato_nand.c) -------------------------------------------------------------- */

static const struct nand_param ato_params[1] = {
	[0] = { 2*1024, 2*1024*64, 64, 2*1024*64*1024,
		5, 5, 30, 30, 0, 0x0, 1 },	/* ATO25D1GA */
};

static const struct nand_id ato_ids[1] = {
	{ 0x12, "ATO25D1GA", &ato_params[0] },
};

static const struct nand_device nand_devices[] = {
	{ 0xC8, 15, gd_ids },		/* GigaDevice */
	{ 0xEF,  3, winbond_ids },	/* Winbond    */
	{ 0xC2,  5, mxic_ids },		/* Macronix   */
	{ 0xCD,  8, fs_ids },		/* FORESEE    */
	{ 0xE5,  6, ds_ids },		/* Dosilicon  */
	{ 0xA1,  3, xtx_ids },		/* XTX PN     */
	{ 0x0B,  5, xtx0b_ids },	/* XTX XT26   */
	{ 0x2C,  1, xtx2c_ids },	/* XTX 2C     */
	{ 0x9B,  1, ato_ids },		/* ATO        */
};

/* GD read-from-cache needs a 3-byte column address on these ids (gd_nand.c) */
static int gd_col3_id(uint16_t id)
{
	return (id >= 0xB1 && id <= 0xB4) || id == 0xA1 || id == 0x61 ||
	       id == 0xB468;
}

/* ---- driver state ---------------------------------------------------------- */

struct sfc_xfer {
	uint16_t cmd_index;
	uint8_t dataen;
	uint32_t datalen;
	uint32_t data_dir;	/* GLB_TRAN_DIR_*                     */
	uint8_t *buf;		/* word-aligned staging for FIFO ops  */
	uint32_t cur_len;
	uint32_t columnaddr;
	uint32_t rowaddr;
	uint32_t staaddr0;
	uint32_t staaddr1;
};

static struct sfc_xfer g_xfer;

static struct {
	int ready;
	uint32_t rate_hz;		/* programmed SFC clock       */
	uint8_t id_manuf;
	uint16_t id_device;
	const struct nand_device *dev;
	const struct nand_id *id;
	const struct nand_param *param;
	uint32_t pages_per_block;
	uint32_t total_pages;
} g_nand;

/* Aligned staging page for the SFC FIFO (main + OOB).  4 KiB + 256 covers
 * every supported chip; the FIFO never sees a caller buffer directly, so
 * caller buffers may be unaligned. */
#define SFC_PAGE_MAX	4096u
#define SFC_OOB_MAX	256u
static uint8_t g_page_buf[SFC_PAGE_MAX + SFC_OOB_MAX] __attribute__((aligned(4)));

static uint32_t sfc_rd(uint32_t off)
{
	return x1600_rd32(X1600_SFC_BASE + off);
}

static void sfc_wr(uint32_t off, uint32_t v)
{
	x1600_wr32(X1600_SFC_BASE + off, v);
}

/* ---- time-bounded polling ---------------------------------------------------- */

static uint64_t sfc_deadline(uint32_t us)
{
	return x1600_ost_now_us() + (uint64_t)us;
}

static int sfc_timed_out(uint64_t dl)
{
	return (int64_t)(x1600_ost_now_us() - dl) >= 0;
}

/* ---- CDT helpers (jz_sfc_common.c) --------------------------------------------- */

static void sfc_cdt_write(uint16_t index, const struct sfc_cdt *cdt)
{
	uint32_t i;

	for (i = 0; i < 4u; i++)
		sfc_wr(SFC_CDT + (uint32_t)index * 16u + i * 4u,
		       ((const uint32_t *)cdt)[i]);
}

static void sfc_start(void)
{
	sfc_wr(SFC_TRIG, sfc_rd(SFC_TRIG) | TRIG_START);
}

static void sfc_stop(void)
{
	sfc_wr(SFC_TRIG, sfc_rd(SFC_TRIG) | TRIG_STOP);
}

static void sfc_flush_fifo(void)
{
	sfc_wr(SFC_TRIG, sfc_rd(SFC_TRIG) | TRIG_FLUSH);
}

static void sfc_clear_all_intc(void)
{
	sfc_wr(SFC_SCR, 0x1fu);
}

static void sfc_mask_all_intc(void)
{
	sfc_wr(SFC_INTC, 0x1fu);
}

/* ---- FIFO servicing (cpu_read_rxfifo / cpu_write_txfifo) ------------------------ */

/*
 * Pull `datalen` bytes of the transfer out of the RX FIFO into buf.
 * buf is the aligned staging buffer; the tail sub-word copy mirrors the
 * U-Boot last-word handling.
 */
static void cpu_read_rxfifo(struct sfc_xfer *x)
{
	uint32_t align_len = (x->datalen + 3u) & ~3u;
	uint32_t fifo_num, last_word = 0, i, tmp;

	if (((align_len - x->cur_len) / 4u) > THRESHOLD) {
		fifo_num = THRESHOLD;
	} else {
		if (x->datalen % 4u) {
			fifo_num = (align_len - x->cur_len) / 4u - 1u;
			last_word = 1u;
		} else {
			fifo_num = (align_len - x->cur_len) / 4u;
		}
	}

	for (i = 0; i < fifo_num; i++) {
		tmp = sfc_rd(SFC_RM_DR);
		memcpy(x->buf + x->cur_len, &tmp, 4);
		x->cur_len += 4u;
	}

	if (last_word) {
		tmp = sfc_rd(SFC_RM_DR);
		memcpy(x->buf + x->cur_len, &tmp, x->datalen % 4u);
		x->cur_len += 4u;
	}
}

/* Push up to THRESHOLD words from the aligned staging buffer into the TX FIFO. */
static void cpu_write_txfifo(struct sfc_xfer *x)
{
	uint32_t align_len = (x->datalen + 3u) & ~3u;
	uint32_t fifo_num, i, tmp;

	if (((align_len - x->cur_len) / 4u) > THRESHOLD)
		fifo_num = THRESHOLD;
	else
		fifo_num = (align_len - x->cur_len) / 4u;

	for (i = 0; i < fifo_num; i++) {
		memcpy(&tmp, x->buf + x->cur_len, 4);
		sfc_wr(SFC_RM_DR, tmp);
		x->cur_len += 4u;
	}
}

/* ---- transfer engine (sfc_sync_cdt + sfc_sr_handle) ------------------------------ */

static int sfc_sr_handle(uint64_t deadline)
{
	for (;;) {
		uint32_t sr = sfc_rd(SFC_SR);

		if (sr & SR_RECE_REQ) {
			sfc_wr(SFC_SCR, CLR_RREQ);
			cpu_read_rxfifo(&g_xfer);
		}
		if (sr & SR_TRAN_REQ) {
			sfc_wr(SFC_SCR, CLR_TREQ);
			cpu_write_txfifo(&g_xfer);
		}
		if (sr & SR_END) {
			sfc_wr(SFC_SCR, CLR_END);
			return 0;
		}
		if (sr & SR_UNDER) {
			sfc_wr(SFC_SCR, CLR_UNDER);
			return XNAND_EIO;
		}
		if (sr & SR_OVER) {
			sfc_wr(SFC_SCR, CLR_OVER);
			return XNAND_EIO;
		}
		if (sfc_timed_out(deadline)) {
			sfc_stop();
			sfc_flush_fifo();
			return XNAND_ETIME;
		}
	}
}

static int sfc_sync_cdt(struct sfc_xfer *x)
{
	uint64_t deadline = sfc_deadline(2000000u);	/* 2 s */

	g_xfer = *x;
	g_xfer.cur_len = 0;

	/* 1. CDT index + per-transfer data enable / direction */
	sfc_wr(SFC_CMD_IDX,
	       (sfc_rd(SFC_CMD_IDX) &
		~(uint32_t)(CMD_IDX_MSK | CDT_DATAEN_MSK | CDT_DIR_MSK)) |
	       (x->cmd_index & CMD_IDX_MSK) |
	       (x->dataen ? CDT_DATAEN_MSK : 0u) |
	       ((x->dataen ? x->data_dir : 0u) << CDT_DIR_OFF));

	/* 2. stage addresses */
	sfc_wr(SFC_COL_ADDR, x->columnaddr);
	sfc_wr(SFC_ROW_ADDR, x->rowaddr);
	sfc_wr(SFC_STA_ADDR0, x->staaddr0);
	sfc_wr(SFC_STA_ADDR1, x->staaddr1);

	/* 3. data config (CPU ops only; MEM_ADDR unused in slave mode) */
	if (x->dataen) {
		uint32_t glb = sfc_rd(SFC_GLB);

		glb &= ~GLB_OP_MODE;
		sfc_wr(SFC_GLB, glb);
		sfc_wr(SFC_TRAN_LEN, x->datalen);
		sfc_wr(SFC_MEM_ADDR, 0);
	}

	/* 4. start and service the FIFOs */
	sfc_clear_all_intc();
	sfc_mask_all_intc();
	sfc_start();
	return sfc_sr_handle(deadline);
}

/* ---- clock / controller init ------------------------------------------------------ */

/* PLL rate from a CPxPCR register, same field math as cpm.c x1600_pll_hz(). */
static uint32_t sfc_pll_hz(uint32_t pcr_phys)
{
	uint32_t pcr = x1600_rd32(pcr_phys);
	uint32_t m, n, od1, od0;

	m   = (pcr >> X1600_PLL_M_SFT) & X1600_PLL_M_MSK;
	n   = (pcr >> X1600_PLL_N_SFT) & X1600_PLL_N_MSK;
	od1 = (pcr >> X1600_PLL_OD1_SFT) & X1600_PLL_OD1_MSK;
	od0 = (pcr >> X1600_PLL_OD0_SFT) & X1600_PLL_OD0_MSK;

	if (n == 0u || od1 == 0u || od0 == 0u)
		return 0u;
	return (X1600_EXTAL_HZ / (od1 * od0) / n) * m;
}

/*
 * Read the SFC clock the SPL/U-Boot already programmed in CPM_SFCCDR.
 * Do not rewrite it from the loader: the SPL brought the flash up at
 * 100 MHz and has just read the kernel uImage through this exact setup,
 * so keeping it avoids any PLL/divider mismatch on real hardware.
 */
static uint32_t sfc_clk_get(void)
{
	uint32_t reg = x1600_rd32(X1600_CPM_SFCCDR);
	uint32_t actual;
	uint32_t rate;

	switch ((reg >> SFCCDR_MUX_SFT) & 0x3u) {
	case 0u:
		actual = sfc_pll_hz(X1600_CPAPCR);
		break;
	case 1u:
		actual = sfc_pll_hz(X1600_CPMPCR);
		break;
	case 2u:
		actual = sfc_pll_hz(X1600_CPM_CPEPCR);
		break;
	default:
		actual = X1600_EXTAL_HZ;
		break;
	}
	if (actual == 0u)
		return SFC_NAND_RATE_HZ;
	rate = actual / ((reg & SFCCDR_DIV_MSK) + 1u);
	if (rate == 0u || rate > 200000000u)
		return SFC_NAND_RATE_HZ;
	return rate;
}

/* DEV_CONF hold/setup/interval timing, port of set_flash_timing(). */
static void sfc_set_flash_timing(uint32_t t_hold, uint32_t t_setup,
				 uint32_t t_shslrd, uint32_t t_shslwr)
{
	uint32_t rate4 = g_nand.rate_hz / 4u;	/* SFC samples at clk/4 */
	uint32_t cycle_ns, half_ns, c, ch, t_in, thold, tsetup, tsh, tmp;

	if (rate4 == 0u)
		rate4 = 50000000u;
	cycle_ns = 1000000000u / rate4;
	half_ns = cycle_ns / 2u;

	c = t_hold / cycle_ns;
	ch = t_hold % cycle_ns;
	if (ch > half_ns) { ch = 0; c += 1; }
	thold = (c != 0u || ch != 0u) ? (2u * c) - 1u + (ch != 0u) : 0u;

	c = t_setup / cycle_ns;
	ch = t_setup % cycle_ns;
	if (ch > half_ns) { ch = 0; c += 1; }
	tsetup = (c != 0u || ch != 0u) ? (2u * c) - 1u + (ch != 0u) : 0u;

	t_in = (t_shslrd > t_shslwr) ? t_shslrd : t_shslwr;
	c = t_in / cycle_ns;
	ch = t_in % cycle_ns;
	if (ch > half_ns) { ch = 0; c += 1; }
	tsh = (c != 0u || ch != 0u) ? (2u * c) - 1u + (ch != 0u) : 0u;

	if (thold > 3u) thold = 3u;
	if (tsetup > 3u) tsetup = 3u;
	if (tsh > 15u) tsh = 15u;

	tmp = sfc_rd(SFC_DEV_CONF);
	tmp &= ~(DEV_CONF_THOLD_MSK | DEV_CONF_TSETUP_MSK | DEV_CONF_TSH_MSK);
	tmp |= (thold << DEV_CONF_THOLD_OFFSET) |
	       (tsetup << DEV_CONF_TSETUP_OFFSET) |
	       (tsh << DEV_CONF_TSH_OFFSET);
	sfc_wr(SFC_DEV_CONF, tmp);
}

static void sfc_smp_delay(uint32_t value)
{
	uint32_t tmp = sfc_rd(SFC_DEV_CONF);

	tmp &= ~DEV_CONF_SMP_DELAY_MSK;
	tmp |= value << DEV_CONF_SMP_DELAY_OFFSET;
	sfc_wr(SFC_DEV_CONF, tmp);
}

/* sfc_ctl_init(): reset every transfer register, enter CDT/CPU mode. */
static void sfc_ctl_init(void)
{
	uint32_t n, tmp;

	for (n = 0; n < N_MAX; n++) {
		sfc_wr(SFC_TRAN_CONF0(n), 0);
		sfc_wr(SFC_TRAN_CONF1(n), 0);
		sfc_wr(SFC_DEV_ADDR(n), 0);
		sfc_wr(SFC_DEV_ADDR_PLUS(n), 0);
	}
	sfc_wr(SFC_DEV_CONF, 0);
	sfc_wr(SFC_DEV_STA_EXP, 0);
	sfc_wr(SFC_DEV_STA_MSK, 0);
	sfc_wr(SFC_TRAN_LEN, 0);
	sfc_wr(SFC_MEM_ADDR, 0);
	sfc_wr(SFC_TRIG, 0);
	sfc_wr(SFC_SCR, 0);
	sfc_wr(SFC_INTC, 0);
	sfc_wr(SFC_CGE, 0);

	/* GLB: burst mode 2 (U-Boot sfc_init) */
	tmp = sfc_rd(SFC_GLB);
	tmp &= ~GLB_BURST_MD_MSK;
	tmp |= 2u;
	sfc_wr(SFC_GLB, tmp);

	sfc_stop();

	/* HOLD/WP idle high, CE invalid high */
	tmp = sfc_rd(SFC_DEV_CONF);
	tmp |= DEV_CONF_HOLDDL | DEV_CONF_WPDL | DEV_CONF_CEDL;
	sfc_wr(SFC_DEV_CONF, tmp);

	sfc_clear_all_intc();
	sfc_mask_all_intc();

	/* FIFO threshold */
	tmp = sfc_rd(SFC_GLB);
	tmp &= ~GLB_THRESHOLD_MSK;
	tmp |= THRESHOLD << GLB_THRESHOLD_OFFSET;
	sfc_wr(SFC_GLB, tmp);

	/* mode 0 SPI (CPHA=0, CPOL=0) */
	tmp = sfc_rd(SFC_DEV_CONF);
	tmp &= ~(DEV_CONF_CPHA | DEV_CONF_CPOL);
	sfc_wr(SFC_DEV_CONF, tmp);

	/* CDT mode on, CPU (slave) transfer mode */
	tmp = sfc_rd(SFC_GLB);
	tmp |= GLB_CDT_EN;
	tmp &= ~GLB_OP_MODE;
	sfc_wr(SFC_GLB, tmp);
}

/* ---- CDT tables ---------------------------------------------------------------------- */

/* Common per-chip CDT command set (nand_common.h CDT_PARAMS_INIT). */
struct cmd_info {
	uint8_t cmd;
	uint8_t dummy;
	uint8_t addr_nbyte;
	uint8_t tm;
};

struct st_info {
	uint8_t cmd;
	uint8_t bit_shift;
	uint8_t mask;
	uint8_t val;
	uint8_t dummy;
};

struct cdt_params {
	struct cmd_info r_to_cache;
	struct cmd_info standard_r;
	struct cmd_info quad_r;
	struct cmd_info standard_w_cache;
	struct cmd_info quad_w_cache;
	struct cmd_info w_exec;
	struct cmd_info b_erase;
	struct cmd_info w_en;
	struct cmd_info ecc_r;
	struct st_info oip;
};

static void cdt_params_defaults(struct cdt_params *p)
{
	p->r_to_cache.cmd = SPINAND_CMD_PARD;
	p->r_to_cache.dummy = 0;
	p->r_to_cache.addr_nbyte = 3;
	p->r_to_cache.tm = TM_STD_SPI;

	p->standard_r.cmd = SPINAND_CMD_FRCH;	/* 8 dummy, 2-byte col */
	p->standard_r.dummy = 8;
	p->standard_r.addr_nbyte = 2;
	p->standard_r.tm = TM_STD_SPI;

	p->quad_r.cmd = SPINAND_CMD_RDCH_X4;
	p->quad_r.dummy = 8;
	p->quad_r.addr_nbyte = 2;
	p->quad_r.tm = TM_QI_QO_SPI;

	p->standard_w_cache.cmd = SPINAND_CMD_PRO_LOAD;
	p->standard_w_cache.dummy = 0;
	p->standard_w_cache.addr_nbyte = 2;
	p->standard_w_cache.tm = TM_STD_SPI;

	p->quad_w_cache.cmd = SPINAND_CMD_PRO_LOAD_X4;
	p->quad_w_cache.dummy = 0;
	p->quad_w_cache.addr_nbyte = 2;
	p->quad_w_cache.tm = TM_QI_QO_SPI;

	p->w_exec.cmd = SPINAND_CMD_PRO_EN;
	p->w_exec.dummy = 0;
	p->w_exec.addr_nbyte = 3;
	p->w_exec.tm = TM_STD_SPI;

	p->b_erase.cmd = SPINAND_CMD_ERASE_128K;
	p->b_erase.dummy = 0;
	p->b_erase.addr_nbyte = 3;
	p->b_erase.tm = TM_STD_SPI;

	p->w_en.cmd = SPINAND_CMD_WREN;
	p->w_en.dummy = 0;
	p->w_en.addr_nbyte = 0;
	p->w_en.tm = TM_STD_SPI;

	p->ecc_r.cmd = 0;
	p->ecc_r.dummy = 0;
	p->ecc_r.addr_nbyte = 0;
	p->ecc_r.tm = TM_STD_SPI;

	/* status poll: GET FEATURE 0x0f @ 0xc0, wait OIP (bit0) == 0 */
	p->oip.cmd = SPINAND_CMD_GET_FEATURE;
	p->oip.bit_shift = 0;
	p->oip.mask = 0x1;
	p->oip.val = 0x0;
	p->oip.dummy = 0;
}

static void sfc_cdt_default(void)
{
	struct sfc_cdt cdt[NAND_MAX_INDEX];

	memset(cdt, 0, sizeof(cdt));

	/* 1. reset (0xff) */
	cdt[NAND_RESET].link = CMD_LINK(0, CDT_DEFAULT_ADDRMODE, TM_STD_SPI);
	cdt[NAND_RESET].xfer = CMD_XFER(0, DISABLE, 0, DISABLE,
					SPINAND_CMD_RESET);
	/* 2. try id (0x9f) */
	cdt[NAND_TRY_ID].link = CMD_LINK(0, CDT_DEFAULT_ADDRMODE, TM_STD_SPI);
	cdt[NAND_TRY_ID].xfer = CMD_XFER(0, DISABLE, 0, ENABLE,
					 SPINAND_CMD_RDID);
	/* 3. try id with dummy byte (some chips need 8 dummy clocks) */
	cdt[NAND_TRY_ID_DMY].link = CMD_LINK(0, CDT_ROW_ADDR, TM_STD_SPI);
	cdt[NAND_TRY_ID_DMY].xfer = CMD_XFER(1, DISABLE, 0, ENABLE,
					     SPINAND_CMD_RDID);
	/* 4. set feature (0x1f), feature addr in STA_ADDR0 */
	cdt[NAND_SET_FEATURE].link = CMD_LINK(0, CDT_STA_ADDR0, TM_STD_SPI);
	cdt[NAND_SET_FEATURE].xfer = CMD_XFER(1, DISABLE, 0, ENABLE,
					      SPINAND_CMD_SET_FEATURE);
	/* 5. get feature (0x0f) */
	cdt[NAND_GET_FEATURE].link = CMD_LINK(0, CDT_STA_ADDR0, TM_STD_SPI);
	cdt[NAND_GET_FEATURE].xfer = CMD_XFER(1, DISABLE, 0, ENABLE,
					      SPINAND_CMD_GET_FEATURE);

	sfc_cdt_write(NAND_RESET, &cdt[NAND_RESET]);
	sfc_cdt_write(NAND_TRY_ID, &cdt[NAND_TRY_ID]);
	sfc_cdt_write(NAND_TRY_ID_DMY, &cdt[NAND_TRY_ID_DMY]);
	sfc_cdt_write(NAND_SET_FEATURE, &cdt[NAND_SET_FEATURE]);
	sfc_cdt_write(NAND_GET_FEATURE, &cdt[NAND_GET_FEATURE]);
}

/* poll-OIP get-feature stage shared by read/write/erase chains */
static void cdt_stage_poll(struct sfc_cdt *e, const struct cdt_params *p,
			   int link)
{
	e->link = CMD_LINK(link, CDT_STA_ADDR0, TM_STD_SPI);
	e->xfer = CMD_XFER(1, ENABLE, p->oip.dummy, DISABLE, p->oip.cmd);
	e->sta_exp = (uint32_t)p->oip.val << p->oip.bit_shift;
	e->sta_msk = (uint32_t)p->oip.mask << p->oip.bit_shift;
}

/* params_to_cdt(): program read (std+quad) / write / erase / ecc entries. */
static void sfc_cdt_update(const struct cdt_params *p)
{
	struct sfc_cdt cdt[NAND_MAX_INDEX];

	memset(cdt, 0, sizeof(cdt));

	/* standard read: TO_CACHE -> poll OIP -> FROM_CACHE */
	cdt[NAND_STANDARD_READ_TO_CACHE].link =
		CMD_LINK(1, CDT_ROW_ADDR, p->r_to_cache.tm);
	cdt[NAND_STANDARD_READ_TO_CACHE].xfer =
		CMD_XFER(p->r_to_cache.addr_nbyte, DISABLE, p->r_to_cache.dummy,
			 DISABLE, p->r_to_cache.cmd);
	cdt_stage_poll(&cdt[NAND_STANDARD_READ_GET_FEATURE], p, 1);
	cdt[NAND_STANDARD_READ_FROM_CACHE].link =
		CMD_LINK(0, CDT_COL_ADDR, p->standard_r.tm);
	cdt[NAND_STANDARD_READ_FROM_CACHE].xfer =
		CMD_XFER(p->standard_r.addr_nbyte, DISABLE, p->standard_r.dummy,
			 ENABLE, p->standard_r.cmd);

	/* quad read */
	cdt[NAND_QUAD_READ_TO_CACHE].link =
		CMD_LINK(1, CDT_ROW_ADDR, p->r_to_cache.tm);
	cdt[NAND_QUAD_READ_TO_CACHE].xfer =
		CMD_XFER(p->r_to_cache.addr_nbyte, DISABLE, p->r_to_cache.dummy,
			 DISABLE, p->r_to_cache.cmd);
	cdt_stage_poll(&cdt[NAND_QUAD_READ_GET_FEATURE], p, 1);
	cdt[NAND_QUAD_READ_FROM_CACHE].link =
		CMD_LINK(0, CDT_COL_ADDR, p->quad_r.tm);
	cdt[NAND_QUAD_READ_FROM_CACHE].xfer =
		CMD_XFER(p->quad_r.addr_nbyte, DISABLE, p->quad_r.dummy,
			 ENABLE, p->quad_r.cmd);

	/* standard write: WREN -> LOAD -> EXEC -> poll */
	cdt[NAND_STANDARD_WRITE_ENABLE].link =
		CMD_LINK(1, CDT_DEFAULT_ADDRMODE, p->w_en.tm);
	cdt[NAND_STANDARD_WRITE_ENABLE].xfer =
		CMD_XFER(p->w_en.addr_nbyte, DISABLE, p->w_en.dummy,
			 DISABLE, p->w_en.cmd);
	cdt[NAND_STANDARD_WRITE_TO_CACHE].link =
		CMD_LINK(1, CDT_COL_ADDR, p->standard_w_cache.tm);
	cdt[NAND_STANDARD_WRITE_TO_CACHE].xfer =
		CMD_XFER(p->standard_w_cache.addr_nbyte, DISABLE,
			 p->standard_w_cache.dummy, ENABLE,
			 p->standard_w_cache.cmd);
	cdt[NAND_STANDARD_WRITE_EXEC].link =
		CMD_LINK(1, CDT_ROW_ADDR, p->w_exec.tm);
	cdt[NAND_STANDARD_WRITE_EXEC].xfer =
		CMD_XFER(p->w_exec.addr_nbyte, DISABLE, p->w_exec.dummy,
			 DISABLE, p->w_exec.cmd);
	cdt_stage_poll(&cdt[NAND_STANDARD_WRITE_GET_FEATURE], p, 0);

	/* quad write (same shape, quad load cmd) */
	cdt[NAND_QUAD_WRITE_ENABLE].link =
		CMD_LINK(1, CDT_DEFAULT_ADDRMODE, p->w_en.tm);
	cdt[NAND_QUAD_WRITE_ENABLE].xfer =
		CMD_XFER(p->w_en.addr_nbyte, DISABLE, p->w_en.dummy,
			 DISABLE, p->w_en.cmd);
	cdt[NAND_QUAD_WRITE_TO_CACHE].link =
		CMD_LINK(1, CDT_COL_ADDR, p->quad_w_cache.tm);
	cdt[NAND_QUAD_WRITE_TO_CACHE].xfer =
		CMD_XFER(p->quad_w_cache.addr_nbyte, DISABLE,
			 p->quad_w_cache.dummy, ENABLE, p->quad_w_cache.cmd);
	cdt[NAND_QUAD_WRITE_EXEC].link =
		CMD_LINK(1, CDT_ROW_ADDR, p->w_exec.tm);
	cdt[NAND_QUAD_WRITE_EXEC].xfer =
		CMD_XFER(p->w_exec.addr_nbyte, DISABLE, p->w_exec.dummy,
			 DISABLE, p->w_exec.cmd);
	cdt_stage_poll(&cdt[NAND_QUAD_WRITE_GET_FEATURE], p, 0);

	/* block erase: WREN -> ERASE 128K -> poll */
	cdt[NAND_ERASE_WRITE_ENABLE].link =
		CMD_LINK(1, CDT_DEFAULT_ADDRMODE, p->w_en.tm);
	cdt[NAND_ERASE_WRITE_ENABLE].xfer =
		CMD_XFER(p->w_en.addr_nbyte, DISABLE, p->w_en.dummy,
			 DISABLE, p->w_en.cmd);
	cdt[NAND_BLOCK_ERASE].link =
		CMD_LINK(1, CDT_ROW_ADDR, p->b_erase.tm);
	cdt[NAND_BLOCK_ERASE].xfer =
		CMD_XFER(p->b_erase.addr_nbyte, DISABLE, p->b_erase.dummy,
			 DISABLE, p->b_erase.cmd);
	cdt_stage_poll(&cdt[NAND_ERASE_GET_FEATURE], p, 0);

	/* ECC status read (MXIC uses its 0x7c command here) */
	{
		const struct cmd_info *e = &p->ecc_r;

		cdt[NAND_ECC_STATUS_READ].link =
			CMD_LINK(0, CDT_DEFAULT_ADDRMODE, e->tm);
		cdt[NAND_ECC_STATUS_READ].xfer =
			CMD_XFER(e->addr_nbyte, DISABLE, e->dummy, ENABLE,
				 e->cmd);
	}

	sfc_cdt_write(NAND_STANDARD_READ_TO_CACHE,
		      &cdt[NAND_STANDARD_READ_TO_CACHE]);
	sfc_cdt_write(NAND_STANDARD_READ_GET_FEATURE,
		      &cdt[NAND_STANDARD_READ_GET_FEATURE]);
	sfc_cdt_write(NAND_STANDARD_READ_FROM_CACHE,
		      &cdt[NAND_STANDARD_READ_FROM_CACHE]);
	sfc_cdt_write(NAND_QUAD_READ_TO_CACHE, &cdt[NAND_QUAD_READ_TO_CACHE]);
	sfc_cdt_write(NAND_QUAD_READ_GET_FEATURE,
		      &cdt[NAND_QUAD_READ_GET_FEATURE]);
	sfc_cdt_write(NAND_QUAD_READ_FROM_CACHE,
		      &cdt[NAND_QUAD_READ_FROM_CACHE]);
	sfc_cdt_write(NAND_STANDARD_WRITE_ENABLE,
		      &cdt[NAND_STANDARD_WRITE_ENABLE]);
	sfc_cdt_write(NAND_STANDARD_WRITE_TO_CACHE,
		      &cdt[NAND_STANDARD_WRITE_TO_CACHE]);
	sfc_cdt_write(NAND_STANDARD_WRITE_EXEC, &cdt[NAND_STANDARD_WRITE_EXEC]);
	sfc_cdt_write(NAND_STANDARD_WRITE_GET_FEATURE,
		      &cdt[NAND_STANDARD_WRITE_GET_FEATURE]);
	sfc_cdt_write(NAND_QUAD_WRITE_ENABLE, &cdt[NAND_QUAD_WRITE_ENABLE]);
	sfc_cdt_write(NAND_QUAD_WRITE_TO_CACHE, &cdt[NAND_QUAD_WRITE_TO_CACHE]);
	sfc_cdt_write(NAND_QUAD_WRITE_EXEC, &cdt[NAND_QUAD_WRITE_EXEC]);
	sfc_cdt_write(NAND_QUAD_WRITE_GET_FEATURE,
		      &cdt[NAND_QUAD_WRITE_GET_FEATURE]);
	sfc_cdt_write(NAND_ERASE_WRITE_ENABLE, &cdt[NAND_ERASE_WRITE_ENABLE]);
	sfc_cdt_write(NAND_BLOCK_ERASE, &cdt[NAND_BLOCK_ERASE]);
	sfc_cdt_write(NAND_ERASE_GET_FEATURE, &cdt[NAND_ERASE_GET_FEATURE]);
	sfc_cdt_write(NAND_ECC_STATUS_READ, &cdt[NAND_ECC_STATUS_READ]);
}

/* ---- raw feature / status helpers --------------------------------------------------- */

static int sfc_nand_get_feature(uint8_t addr, uint8_t *val)
{
	static uint32_t buf4;	/* word-aligned staging */
	struct sfc_xfer x;

	memset(&x, 0, sizeof(x));
	buf4 = 0;
	x.cmd_index = NAND_GET_FEATURE;
	x.staaddr0 = addr;
	x.dataen = ENABLE;
	x.datalen = 1;
	x.data_dir = 0u;	/* GLB_TRAN_DIR_READ */
	x.buf = (uint8_t *)&buf4;

	if (sfc_sync_cdt(&x))
		return XNAND_EIO;
	*val = (uint8_t)(buf4 & 0xffu);
	return 0;
}

static int sfc_nand_set_feature(uint8_t addr, uint8_t val)
{
	static uint32_t buf4;	/* word-aligned staging */
	struct sfc_xfer x;

	memset(&x, 0, sizeof(x));
	buf4 = val;
	x.cmd_index = NAND_SET_FEATURE;
	x.staaddr0 = addr;
	x.dataen = ENABLE;
	x.datalen = 1;
	x.data_dir = 1u;	/* GLB_TRAN_DIR_WRITE */
	x.buf = (uint8_t *)&buf4;

	return sfc_sync_cdt(&x);
}

/*
 * Wait until the status register clears OIP, then return the status byte.
 * The CDT poll stage already waits for OIP == 0 before the transfer
 * completes; this software poll is the nand_common_get_feature() retry
 * loop, bounded by a deadline.
 */
static int sfc_nand_wait_status(uint8_t *status, uint32_t timeout_us)
{
	uint64_t dl = sfc_deadline(timeout_us);
	uint8_t st = 0;

	for (;;) {
		if (sfc_nand_get_feature(SPINAND_ADDR_STATUS, &st))
			return XNAND_EIO;
		if (!(st & SPINAND_IS_BUSY))
			break;
		if (sfc_timed_out(dl))
			return XNAND_ETIME;
	}
	*status = st;
	return 0;
}

/* ---- ECC status decode per vendor (per-vendor nand_device files) ----------------------------- */

/* MXIC: dedicated ECC status command through the NAND_ECC_STATUS_READ CDT. */
static int mxic_get_ecc_value(uint8_t *val)
{
	static uint32_t buf4;
	struct sfc_xfer x;
	int tries = 5;

	for (;;) {
		memset(&x, 0, sizeof(x));
		buf4 = 0;
		x.cmd_index = NAND_ECC_STATUS_READ;
		x.columnaddr = 0;
		x.dataen = ENABLE;
		x.datalen = 1;
		x.data_dir = 0u;
		x.buf = (uint8_t *)&buf4;
		if (!sfc_sync_cdt(&x) || tries-- == 0)
			break;
	}
	if (tries < 0)
		return XNAND_EIO;
	*val = (uint8_t)(buf4 & 0xfu);
	return 0;
}

/*
 * Decode the vendor-specific ECC field of the status byte.
 * Returns the corrected-bit count (>= 0) or a negative error; XNAND_EIO
 * stands in for the U-Boot -EBADMSG (uncorrectable page).
 */
static int nand_deal_ecc_status(uint8_t ecc_status)
{
	uint16_t id = g_nand.id_device;
	uint8_t v;
	int ret;

	switch (g_nand.id_manuf) {
	case 0xC8:		/* GigaDevice (gd_nand.c) */
		switch (id) {
		case 0x61:
			switch ((ecc_status >> 4) & 0x7) {
			case 0x0: return 0;
			case 0x1: case 0x2: case 0x3: case 0x4:
				return (int)((ecc_status >> 4) & 0x7);
			case 0x7: return XNAND_EIO;
			default: break;
			}
			break;
		case 0xA1:
		case 0xB1: case 0xB2: case 0xB3: case 0xB4:
		case 0xB468:
			switch ((ecc_status >> 4) & 0x7) {
			case 0x0: return 0;
			case 0x1: case 0x2: case 0x3:
			case 0x4: case 0x5: case 0x6:
				return (int)(((ecc_status >> 4) & 0x7) + 2);
			case 0x7: return XNAND_EIO;
			default: break;
			}
			break;
		case 0xD1: case 0xD2: case 0xD3: case 0xD4:
		case 0x92: case 0x91: case 0x95:
			switch ((ecc_status >> 4) & 0x3) {
			case 0x0: return 0;
			case 0x1:
				v = 0;
				ret = sfc_nand_get_feature(0xf0, &v);
				if (ret < 0)
					return ret;
				return (int)(((v >> 4) & 0x3) + 4);
			case 0x2: return XNAND_EIO;
			case 0x3: return 8;
			default: break;
			}
			break;
		case 0x51: case 0x55: case 0x52: case 0x32:
			switch ((ecc_status >> 4) & 0x3) {
			case 0x0: return 0;
			case 0x1:
				v = 0;
				ret = sfc_nand_get_feature(0xf0, &v);
				if (ret < 0)
					return ret;
				return (int)(((v >> 4) & 0x3) + 1);
			case 0x2: return XNAND_EIO;
			default: break;
			}
			break;
		default:
			break;
		}
		break;

	case 0xEF:		/* Winbond (winbond_nand.c) */
		switch (id) {
		case 0xAA21:
			switch ((ecc_status >> 4) & 0x3) {
			case 0x0: return 0;
			case 0x1: return 4;
			case 0x2: return XNAND_EIO;
			default: break;
			}
			break;
		case 0xAA22:
		case 0xAE21:
			switch ((ecc_status >> 4) & 0x3) {
			case 0x0: return 0;
			case 0x1:
				v = 0;
				ret = sfc_nand_get_feature(0x30, &v);
				if (ret < 0)
					return ret;
				return (int)(v >> 4);
			case 0x2: return XNAND_EIO;
			default: break;
			}
			break;
		default:
			break;
		}
		break;

	case 0xC2:		/* Macronix (mxic_nand.c) */
		switch (id) {
		case 0x12:
		case 0x22:
			switch ((ecc_status >> 4) & 0x3) {
			case 0x0: return 0;
			case 0x1: return 4;
			case 0x2: return XNAND_EIO;
			default: break;
			}
			break;
		case 0x26:
		case 0x37:
		case 0xA6:
			switch ((ecc_status >> 4) & 0x3) {
			case 0x0: return 0;
			case 0x1:
				v = 0;
				ret = mxic_get_ecc_value(&v);
				if (ret < 0)
					return ret;
				if (v > 8)
					return XNAND_EIO;
				return (int)v;
			case 0x2: return XNAND_EIO;
			default: break;
			}
			break;
		default:
			break;
		}
		break;

	case 0xCD:		/* FORESEE (foresee_nand.c) */
		switch (id) {
		case 0xA1:
		case 0xB1:
			switch ((ecc_status >> 4) & 0x7) {
			case 0x0: return 0;
			case 0x1: case 0x2: case 0x3: case 0x4:
				return (int)((ecc_status >> 4) & 0x7);
			case 0x7: return XNAND_EIO;
			default: break;
			}
			break;
		case 0x70: case 0x71: case 0x72: case 0xEB: case 0xEA:
			switch ((ecc_status >> 4) & 0x3) {
			case 0x0: return 0;
			case 0x1: return 4;
			case 0x2: return XNAND_EIO;
			default: break;
			}
			break;
		case 0x53:
			switch ((ecc_status >> 4) & 0x7) {
			case 0x0: return 0;
			case 0x1: case 0x2: case 0x3:
			case 0x4: case 0x5: case 0x6:
				return (int)(((ecc_status >> 4) & 0x7) + 2);
			case 0x7: return XNAND_EIO;
			default: break;
			}
			break;
		default:
			break;
		}
		break;

	case 0xE5:		/* Dosilicon (dosilicon_nand.c) */
		switch (id) {
		case 0x71: case 0x72: case 0x21: case 0x22:
			switch ((ecc_status >> 4) & 0x3) {
			case 0x0: return 0;
			case 0x1: return 4;
			case 0x2: return XNAND_EIO;
			default: break;
			}
			break;
		case 0xF2: case 0xF1:
			switch ((ecc_status >> 4) & 0x7) {
			case 0x0: case 0x1: return 0;
			case 0x2: return XNAND_EIO;
			case 0x3: case 0x5: return 8;
			default: break;
			}
			break;
		default:
			break;
		}
		break;

	case 0xA1:		/* XTX PN (xtx_nand.c) */
		switch ((ecc_status >> 4) & 0x3) {
		case 0x0: case 0x1: return 0;
		case 0x2: return XNAND_EIO;
		case 0x3: return 8;
		default: break;
		}
		break;

	case 0x0B:		/* XTX XT26 mid 0x0B (xtx_mid0b_nand.c) */
		switch (id) {
		case 0xE1:
			switch ((ecc_status >> 2) & 0xf) {
			case 0x0: case 0x1: case 0x2: case 0x3: case 0x4:
				return 0;
			case 0x5: case 0x6: case 0x7: case 0x8:
				return 8;
			case 0xf: return XNAND_EIO;
			default: break;
			}
			break;
		case 0xF2:
			switch ((ecc_status >> 4) & 0x3) {
			case 0x0: return 0;
			case 0x1: case 0x3: return 4;
			case 0x2: return XNAND_EIO;
			default: break;
			}
			break;
		case 0x11:
		case 0x12:
			switch ((ecc_status >> 4) & 0xf) {
			case 0x0: case 0x1: case 0x2: case 0x3: case 0x4:
				return 0;
			case 0x5: case 0x6: case 0x7: case 0x8:
				return 8;
			case 0xf: return XNAND_EIO;
			default: break;
			}
			break;
		case 0x32:
			switch ((ecc_status >> 4) & 0x3) {
			case 0x0: return 0;
			case 0x1:
				return (int)(((ecc_status >> 6) & 0x3) + 4);
			case 0x2: return XNAND_EIO;
			case 0x3: return 8;
			default: break;
			}
			break;
		default:
			break;
		}
		break;

	case 0x2C:		/* XTX XT26G02E (xtx_mid2c_nand.c) */
		switch ((ecc_status >> 4) & 0x7) {
		case 0x0: case 0x1: return 0;
		case 0x2: return XNAND_EIO;
		case 0x3: case 0x5: return 8;
		default: break;
		}
		break;

	case 0x9B:		/* ATO: no ECC reporting (ato_nand.c) */
		return 0;

	default:
		break;
	}

	return XNAND_EINVAL;
}

/* ---- identification (jz_sfc_nand_try_id) ------------------------------------------------ */

static int sfc_nand_try_id(int use_dmy)
{
	static uint32_t id_buf4;
	uint8_t id_buf[3];
	struct sfc_xfer x;
	unsigned v;
	const struct nand_device *d;
	const struct nand_id *id;

	memset(&x, 0, sizeof(x));
	id_buf4 = 0;
	x.cmd_index = use_dmy ? NAND_TRY_ID_DMY : NAND_TRY_ID;
	x.rowaddr = 0;
	x.dataen = ENABLE;
	x.datalen = 3;
	x.data_dir = 0u;
	x.buf = (uint8_t *)&id_buf4;

	if (sfc_sync_cdt(&x))
		return XNAND_EIO;
	memcpy(id_buf, &id_buf4, 3);

	for (v = 0; v < sizeof(nand_devices) / sizeof(nand_devices[0]); v++) {
		unsigned k;

		d = &nand_devices[v];
		if (d->id_manufactory != id_buf[0])
			continue;
		for (k = 0; k < d->id_count; k++) {
			uint16_t dev16 = (uint16_t)(id_buf[2] |
						   ((uint16_t)id_buf[1] << 8));

			id = &d->ids[k];
			if (id->id_device <= 0xffu) {
				if (id->id_device == id_buf[1])
					goto found;
			} else if (id->id_device == dev16) {
				goto found;
			}
		}
	}
	return XNAND_ENODEV;

found:
	g_nand.id_manuf = id_buf[0];
	if (id->id_device <= 0xffu)
		g_nand.id_device = id->id_device;
	else
		g_nand.id_device = (uint16_t)(id_buf[1] << 8) | id_buf[2];
	g_nand.dev = d;
	g_nand.id = id;
	g_nand.param = id->param;
	return 0;
}

/* ---- device init (clear WP, enable on-chip ECC) ------------------------------------------- */

static int sfc_nand_dev_init(void)
{
	uint8_t val = 0;
	int ret;

	ret = sfc_nand_set_feature(SPINAND_ADDR_PROTECT, 0x00);
	if (ret)
		return ret;

	ret = sfc_nand_get_feature(SPINAND_ADDR_FEATURE, &val);
	if (ret)
		return ret;
	val |= (uint8_t)((1u << 4) | (1u << 3) | 0x1);	/* U-Boot enable_ecc */
	return sfc_nand_set_feature(SPINAND_ADDR_FEATURE, val);
}

/* ---- public init ---------------------------------------------------------------------------- */

int x1600_nand_init(void)
{
	struct cdt_params params;
	int ret;

	if (g_nand.ready)
		return 0;

	/* Clock gate; keep the SPL-programmed 100 MHz SFCCDR. */
	x1600_cpm_enable_gate(X1600_GATE_SFC);
	g_nand.rate_hz = sfc_clk_get();

	/* Pins: PC17..PC22, UAE function 0 (stock dts sfc-pin funcsel 0). */
	{
		unsigned p;

		for (p = 17u; p <= 22u; p++)
			x1600_gpio_set_func(X1600_GPIO_PC(p),
					    X1600_GPIO_FUNC_0,
					    X1600_GPIO_PULL_NONE);
	}

	sfc_ctl_init();

	/* Sample delay for >= 200 MHz (U-Boot sfc_clk_set). */
	if (g_nand.rate_hz >= 200000000u)
		sfc_smp_delay(DEV_CONF_SMP_DELAY_180);

	/* Initial conservative timings (U-Boot: 5,5,100,100 ns). */
	sfc_set_flash_timing(5, 5, 100, 100);

	/* Default CDT, then reset the chip. */
	sfc_cdt_default();
	{
		struct sfc_xfer x;

		memset(&x, 0, sizeof(x));
		x.cmd_index = NAND_RESET;
		x.dataen = DISABLE;
		if (sfc_sync_cdt(&x))
			return XNAND_EIO;
	}

	/* Identify: try RDID and the dummy-byte variant, 500 us apart,
	 * exactly like U-Boot jz_sfc_nand_try_id(). */
	{
		int i;

		ret = XNAND_ENODEV;
		for (i = 0; i < 2; i++) {
			ret = sfc_nand_try_id(i);
			if (ret == 0)
				break;
			if (ret != XNAND_ENODEV)
				break;
			{
				uint64_t dl = sfc_deadline(500u);

				while (!sfc_timed_out(dl))
					;
			}
		}
	}
	if (ret)
		return ret;

	/* Chip-specific CDT + final timings. */
	cdt_params_defaults(&params);
	if (g_nand.id_manuf == 0xC8 && gd_col3_id(g_nand.id_device)) {
		params.standard_r.addr_nbyte = 3;
		params.quad_r.addr_nbyte = 3;
	}
	if (g_nand.id_manuf == 0xC2) {
		params.ecc_r.cmd = 0x7c;	/* MXIC_CMD_GET_ECC */
		params.ecc_r.dummy = 8;
		params.ecc_r.addr_nbyte = 0;
		params.ecc_r.tm = TM_STD_SPI;
	}
	sfc_cdt_update(&params);

	sfc_set_flash_timing(g_nand.param->tHOLD, g_nand.param->tSETUP,
			     g_nand.param->tSHSL_R, g_nand.param->tSHSL_W);

	ret = sfc_nand_dev_init();
	if (ret)
		return ret;

	g_nand.pages_per_block =
		g_nand.param->blocksize / g_nand.param->pagesize;
	g_nand.total_pages = g_nand.param->flashsize / g_nand.param->pagesize;
	g_nand.ready = 1;

	SFC_TRACE("sfc nand: detected\n");
	return 0;
}

/* ---- geometry / identity ----------------------------------------------------------------------- */

int x1600_nand_ready(void)
{
	return g_nand.ready;
}

void x1600_nand_info(uint32_t *page_size, uint32_t *pages_per_block,
		     uint32_t *total_pages)
{
	if (page_size)
		*page_size = g_nand.ready ? g_nand.param->pagesize : 0u;
	if (pages_per_block)
		*pages_per_block = g_nand.ready ? g_nand.pages_per_block : 0u;
	if (total_pages)
		*total_pages = g_nand.ready ? g_nand.total_pages : 0u;
}

uint32_t x1600_nand_page_size(void)
{
	return g_nand.ready ? g_nand.param->pagesize : 0u;
}

uint32_t x1600_nand_block_size(void)
{
	return g_nand.ready ? g_nand.param->blocksize : 0u;
}

uint32_t x1600_nand_oob_size(void)
{
	return g_nand.ready ? g_nand.param->oobsize : 0u;
}

uint64_t x1600_nand_total_size(void)
{
	return g_nand.ready ? (uint64_t)g_nand.param->flashsize : 0u;
}

uint32_t x1600_nand_id(void)
{
	return ((uint32_t)g_nand.id_manuf << 16) | g_nand.id_device;
}

const char *x1600_nand_name(void)
{
	return g_nand.ready ? g_nand.id->name : "";
}

/* ---- page read ------------------------------------------------------------------------------------ */

static int sfc_nand_page_read_int(uint32_t pageaddr, uint32_t columnaddr,
				  uint8_t *buf, uint32_t len)
{
	struct sfc_xfer x;
	uint8_t status = 0;
	uint32_t col = columnaddr;
	int ret;

	if (g_nand.param->plane_select) {
		uint32_t plane_flag = (pageaddr >> NAND_PLANE_PAGES_SH) & 0x1;

		if (plane_flag)
			col |= plane_flag << 12;
	}

	memset(&x, 0, sizeof(x));
	if (g_nand.param->need_quad)
		x.cmd_index = NAND_QUAD_READ_TO_CACHE;
	else
		x.cmd_index = NAND_STANDARD_READ_TO_CACHE;
	x.rowaddr = pageaddr;
	x.columnaddr = col;
	x.staaddr0 = SPINAND_ADDR_STATUS;
	x.dataen = ENABLE;
	x.datalen = len;
	x.data_dir = 0u;	/* read */
	x.buf = buf;

	/*
	 * sfc_sync_cdt runs the CDT chain read-to-cache -> poll OIP ->
	 * from-cache; the status check below is the get_feature(ECC) step
	 * of U-Boot jz_sfc_nand_read().
	 */
	if (sfc_sync_cdt(&x))
		return XNAND_EIO;

	ret = sfc_nand_wait_status(&status, 100000u);
	if (ret)
		return ret;
	return nand_deal_ecc_status(status);
}

int x1600_nand_page_read(uint32_t page, void *main, void *oob)
{
	uint32_t pagesize, oobsize;
	int ret;

	if (!g_nand.ready)
		return XNAND_ENODEV;

	pagesize = g_nand.param->pagesize;
	oobsize = g_nand.param->oobsize;
	if (pagesize > SFC_PAGE_MAX || oobsize > SFC_OOB_MAX)
		return XNAND_ENODEV;

	if (main) {
		ret = sfc_nand_page_read_int(page, 0, g_page_buf, pagesize);
		if (ret < 0)
			return ret;
		memcpy(main, g_page_buf, pagesize);
		if (oob) {
			/* OOB raw read at column = pagesize (not ECC covered). */
			ret = sfc_nand_page_read_int(page, pagesize,
						     g_page_buf, oobsize);
			if (ret < 0)
				return ret;
			memcpy(oob, g_page_buf, oobsize);
		}
		return ret;	/* corrected-bit count (>= 0) */
	}
	if (oob) {
		ret = sfc_nand_page_read_int(page, pagesize, g_page_buf,
					     oobsize);
		if (ret < 0)
			return ret;
		memcpy(oob, g_page_buf, oobsize);
		return 0;
	}
	return 0;
}

int x1600_nand_read(uint32_t byte_off, void *buf, size_t len)
{
	uint32_t pagesize;
	uint8_t *out = (uint8_t *)buf;

	if (!g_nand.ready)
		return XNAND_ENODEV;
	if (!buf && len != 0u)
		return XNAND_EINVAL;
	if ((uint64_t)byte_off + (uint64_t)len >
	    (uint64_t)g_nand.param->flashsize)
		return XNAND_EINVAL;

	pagesize = g_nand.param->pagesize;
	while (len > 0) {
		uint32_t pageaddr = byte_off / pagesize;
		uint32_t column = byte_off % pagesize;
		uint32_t rlen = pagesize - column;
		int ret;

		if ((size_t)rlen > len)
			rlen = (uint32_t)len;

		ret = sfc_nand_page_read_int(pageaddr, column, g_page_buf,
					     rlen);
		if (ret < 0)
			return ret;
		memcpy(out, g_page_buf, rlen);

		byte_off += rlen;
		out += rlen;
		len -= rlen;
	}
	return 0;
}

int x1600_nand_block_isbad(uint32_t byte_off)
{
	uint32_t blocksize, page;
	int ret;

	if (!g_nand.ready)
		return XNAND_ENODEV;

	blocksize = g_nand.param->blocksize;
	page = (byte_off - (byte_off % blocksize)) / g_nand.param->pagesize;

	/* Large-page NAND: bad-block marker is OOB byte 0 of page 0. */
	ret = sfc_nand_page_read_int(page, g_nand.param->pagesize, g_page_buf,
				     2u);
	if (ret < 0)
		return 0;	/* unreadable OOB: treat as good */
	return g_page_buf[0] != 0xffu;
}

/* ---- page program / block erase (only for the OTA selector marker) -------- */

static int sfc_nand_write_page_int(uint32_t pageaddr, const uint8_t *buf,
				   uint32_t len)
{
	struct sfc_xfer x;
	uint8_t status = 0;
	uint32_t col = 0;
	int ret;

	if (g_nand.param->plane_select) {
		uint32_t plane_flag = (pageaddr >> NAND_PLANE_PAGES_SH) & 0x1;

		if (plane_flag)
			col |= plane_flag << 12;
	}

	memset(&x, 0, sizeof(x));
	x.cmd_index = g_nand.param->need_quad ? NAND_QUAD_WRITE_ENABLE
					      : NAND_STANDARD_WRITE_ENABLE;
	x.rowaddr = pageaddr;
	x.columnaddr = col;
	x.staaddr0 = SPINAND_ADDR_STATUS;
	x.dataen = ENABLE;
	x.datalen = len;
	x.data_dir = 1u;	/* write */
	x.buf = (uint8_t *)(uintptr_t)buf;

	if (sfc_sync_cdt(&x))
		return XNAND_EIO;
	ret = sfc_nand_wait_status(&status, 200000u);
	if (ret)
		return ret;
	if (status & (1u << 3))		/* program fail */
		return XNAND_EIO;
	return 0;
}

int x1600_nand_write_page(uint32_t byte_off, const void *buf, size_t len)
{
	uint32_t pagesize;

	if (!g_nand.ready)
		return XNAND_ENODEV;
	if (!buf && len != 0u)
		return XNAND_EINVAL;
	pagesize = g_nand.param->pagesize;
	if (pagesize > SFC_PAGE_MAX || (byte_off % pagesize) != 0u ||
	    len > pagesize)
		return XNAND_EINVAL;

	memset(g_page_buf, 0xFF, pagesize);
	if (len)
		memcpy(g_page_buf, buf, len);
	return sfc_nand_write_page_int(byte_off / pagesize, g_page_buf,
				       pagesize);
}

int x1600_nand_erase_block(uint32_t byte_off)
{
	struct sfc_xfer x;
	uint8_t status = 0;
	uint32_t blocksize;
	int ret;

	if (!g_nand.ready)
		return XNAND_ENODEV;
	blocksize = g_nand.param->blocksize;
	if ((byte_off % blocksize) != 0u)
		return XNAND_EINVAL;
	if ((uint64_t)byte_off + blocksize >
	    (uint64_t)g_nand.param->flashsize)
		return XNAND_EINVAL;

	memset(&x, 0, sizeof(x));
	x.cmd_index = NAND_ERASE_WRITE_ENABLE;
	x.rowaddr = byte_off / g_nand.param->pagesize;
	x.staaddr0 = SPINAND_ADDR_STATUS;
	x.dataen = DISABLE;

	if (sfc_sync_cdt(&x))
		return XNAND_EIO;
	ret = sfc_nand_wait_status(&status, 500000u);
	if (ret)
		return ret;
	if (status & (1u << 2))		/* erase fail */
		return XNAND_EIO;
	return 0;
}
