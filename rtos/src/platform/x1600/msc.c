/*
 * X1600E MSC (MMC/SD/SDIO host) controller, bare-metal PIO driver.
 *
 * Slot 0 = X1600_SD_TF   : MSC1 @ 0x13460000, TF/microSD slot.
 * Slot 1 = X1600_SD_WIFI : MSC0 @ 0x13450000, Wi-Fi SDIO (AIC8800/BRCM),
 *                          left wired but unused by the SD protocol layer.
 *
 * Sources (register map and programming order):
 *   - SDK module_drivers/drivers/mmc/host/ingenic_mmc.{c,h,reg.h}
 *   - compas kit/modules/soc_msc/soc_msc.c (same controller, cleaned up)
 *   - clk-x1600.c: MSC clock = CPM MSCnCDR mux/((div+1)*2), gate CLKGR0
 *     bit 5 (MSC1) / bit 4 (MSC0); CDR CE(29)/busy(28)/stop(27) handshake
 *     per clk-div.c cgu_divider_enable().
 *   - Stock config module_driver/soc_msc.sh: msc1 removable 4-bit 50 MHz,
 *     cd=PB22 active low, pwr=PA13 active high, 3.3 V; msc0 manual detect.
 *   - Stock dts pinmux "msc1-pin": GPD[0..5] func0 (clk, cmd, d0..d3);
 *     "msc0-pin" 4bit_f0: GPB[12..17] func0.
 *
 * PIO only: every command polls MSC_STAT, every data word comes from or
 * goes to the MSC FIFO, all waits bounded by x1600_ost_now_us() deadlines.
 * No interrupts, no DMA, and no CRC work in software: the MSC generates
 * CRC7 on commands and checks CRC7/CRC16 on responses and data in
 * hardware (native mode), so no host-side CRC tables are needed.
 *
 * The internal host API below is consumed by rtos/src/drivers/sd.c (the
 * prototypes are duplicated there; no shared header exists by design).
 */

#include "hontoh/platform.h"
#include "x1600_regs.h"

/* ---- internal host API (also declared in rtos/src/drivers/sd.c) -------- */

#define X1600_MSC_RESP_NONE	0u	/* no response expected        */
#define X1600_MSC_RESP_R1	1u	/* R1/R1b/R6/R7: 32-bit        */
#define X1600_MSC_RESP_R2	2u	/* R2 (CID/CSD): 128-bit       */
#define X1600_MSC_RESP_R3	3u	/* R3/R4 (OCR): 32-bit, no CRC */

#define X1600_MSC_OK		0
#define X1600_MSC_EIO		(-1)	/* CRC/other error             */
#define X1600_MSC_ETIMEOUT	(-2)	/* response or data timeout    */
#define X1600_MSC_ECRC		(-3)	/* CRC error flagged by hw     */
#define X1600_MSC_ENODEV	(-4)	/* bad slot / never set up     */

struct x1600_msc_cmd {
	uint32_t opcode;
	uint32_t arg;
	uint32_t resp_type;	/* X1600_MSC_RESP_*            */
	uint8_t	 init_74;	/* 74/80 clocks first (CMD0)   */
	uint8_t	 busy;		/* R1b: wait DAT0 release      */
	uint8_t	 auto_cmd12;	/* reserved, unused (PIO)      */
	uint8_t	 is_write;
	uint32_t blocks;	/* 0 = command without data    */
	uint32_t blksz;
	void	*buf;
	uint32_t resp[4];	/* response payload            */
};

int x1600_msc_setup(int slot);
int x1600_msc_card_present(int slot);
int x1600_msc_power(int slot, int on);
int x1600_msc_set_clock(int slot, uint32_t hz);
int x1600_msc_set_bus_width(int slot, int bits);
int x1600_msc_cmd(int slot, struct x1600_msc_cmd *c);
int x1600_msc_recovery(int slot);

/* ---- controller registers (ingenic_mmc_reg.h) --------------------------- */

#define X1600_MSC0_BASE		0x13450000u
#define X1600_MSC1_BASE		0x13460000u

/* CPM MSC clock dividers (soc-x1600/include/soc/cpm.h) */
#define X1600_CPM_MSC0CDR	X1600_CPM(0x68u)
#define X1600_CPM_MSC1CDR	X1600_CPM(0xA4u)

/* CLKGR0 gate bits (clk-x1600.c GATE entries; MSC0 lives in x1600_regs.h) */
#define MSC_GATE_MSC1		5u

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
/* CRC_RES_ERR[5], CRC_READ_ERROR[4], CRC_WRITE_ERROR[3:2], TO_RES[1],
 * TO_READ[0] (ingenic_mmc.c ERROR_STAT = 0x3f). */
#define STAT_ERROR_MASK		0x3Fu
#define STAT_TO_RES		(1u << 1)
#define STAT_TO_READ		(1u << 0)

#define CMDAT_BUS_WIDTH_1BIT	(0u << 9)
#define CMDAT_BUS_WIDTH_4BIT	(2u << 9)
#define CMDAT_INIT		(1u << 7)
#define CMDAT_BUSY		(1u << 6)
#define CMDAT_WRITE_READ	(1u << 4)
#define CMDAT_DATA_EN		(1u << 3)
#define CMDAT_RESP_NONE		(0u << 0)
#define CMDAT_RESP_R1		(1u << 0)
#define CMDAT_RESP_R2		(2u << 0)
#define CMDAT_RESP_R3		(3u << 0)

#define LPM_DRV_SEL_RISING	(2u << 30)	/* sample at rising edge  */
#define LPM_LPM			(1u << 0)	/* low power between ops  */

/* ---- slot description ---------------------------------------------------- */

struct msc_cfg {
	uint32_t base;		/* controller register base            */
	uint32_t cdr;		/* CPM MSCnCDR address                 */
	uint32_t gate;		/* CLKGRn bit (active low: 1=stopped)  */
	uint32_t pin_clk;
	uint32_t pin_cmd;
	uint32_t pin_d0;	/* d0..d3 are consecutive              */
	uint32_t nbus;		/* clk + cmd + data pins               */
	int32_t	 cd_pin;	/* card detect GPIO, -1 = none         */
	uint32_t cd_active;	/* pin level meaning "card present"    */
	int32_t	 pwr_pin;	/* slot power GPIO, -1 = none          */
	uint32_t pwr_active;	/* pin level meaning "card powered"    */
};

static const struct msc_cfg msc_slots[2] = {
	/* X1600_SD_TF: MSC1, dts "msc1-pin" = PD0..PD5 func0;
	 * soc_msc.sh: cd PB22 active low, pwr PA13 active high. */
	[0] = {
		.base = X1600_MSC1_BASE, .cdr = X1600_CPM_MSC1CDR,
		.gate = MSC_GATE_MSC1,
		.pin_clk = X1600_GPIO_PD(0), .pin_cmd = X1600_GPIO_PD(1),
		.pin_d0 = X1600_GPIO_PD(2), .nbus = 6u,
		.cd_pin = X1600_GPIO_PB(22), .cd_active = 0u,
		.pwr_pin = X1600_GPIO_PA(13), .pwr_active = 1u,
	},
	/* X1600_SD_WIFI: MSC0, dts "msc0-pin" 4bit_f0 = PB12..PB17 func0;
	 * soc_msc.sh: rm_method=manual (no cd/pwr pin of its own). */
	[1] = {
		.base = X1600_MSC0_BASE, .cdr = X1600_CPM_MSC0CDR,
		.gate = X1600_GATE_MSC0,
		.pin_clk = X1600_GPIO_PB(12), .pin_cmd = X1600_GPIO_PB(13),
		.pin_d0 = X1600_GPIO_PB(14), .nbus = 6u,
		.cd_pin = -1, .cd_active = 0u,
		.pwr_pin = -1, .pwr_active = 0u,
	},
};

struct msc_state {
	uint8_t	 set_up;	/* pins muxed + controller reset done */
	uint8_t	 powered;	/* slot supply applied                */
	uint8_t	 width;		/* 1 or 4 data lines                  */
	uint32_t clk_hz;	/* programmed bus clock               */
	uint64_t off_since;	/* us stamp of the last power cut     */
};

static struct msc_state msc_states[2];

/* ---- timeouts ------------------------------------------------------------ */

/* One-shot command/response wait (the hardware RESTO is the fast path;
 * this is the backstop).  R1b busy can legally take seconds. */
#define MSC_CMD_TIMEOUT_US	200000u		/* 200 ms */
#define MSC_BUSY_TIMEOUT_US	3000000u	/* 3 s    */
#define MSC_DATA_TIMEOUT_US	10000000u	/* 10 s   */
#define MSC_RESET_TIMEOUT_US	10000u		/* 10 ms  */
#define MSC_POWER_OFF_MS	100u		/* supply cut minimum */
#define MSC_POWER_SETTLE_US	10000u		/* after supply ramps */

static uint64_t msc_now(void)
{
	return x1600_ost_now_us();
}

static int msc_expired(uint64_t deadline)
{
	return x1600_ost_now_us() >= deadline;
}

static void msc_delay_us(uint32_t us)
{
	uint64_t dl = msc_now() + us;

	while (!msc_expired(dl))
		;
}

/* ---- register access ------------------------------------------------------ */

static uint32_t msc_rd(const struct msc_cfg *c, uint32_t off)
{
	return x1600_rd32(c->base + off);
}

static void msc_wr(const struct msc_cfg *c, uint32_t off, uint32_t v)
{
	x1600_wr32(c->base + off, v);
}

/* ---- clocking ------------------------------------------------------------- */

/* Raw CPxPCR rate: ext * M / N / OD1 / OD0 (cpm.c x1600_pll_hz). */
static uint32_t msc_pll_hz(uint32_t pcr)
{
	uint32_t m, n, od1, od0;

	m   = (pcr >> X1600_PLL_M_SFT) & X1600_PLL_M_MSK;
	n   = (pcr >> X1600_PLL_N_SFT) & X1600_PLL_N_MSK;
	od1 = (pcr >> X1600_PLL_OD1_SFT) & X1600_PLL_OD1_MSK;
	od0 = (pcr >> X1600_PLL_OD0_SFT) & X1600_PLL_OD0_MSK;

	if (n == 0u || od1 == 0u || od0 == 0u)
		return 0u;

	return (X1600_EXTAL_HZ / (od1 * od0) / n) * m;
}

/* sclka: the CPCCR SCLKA mux output (ext or APLL), 0 when stopped. */
static uint32_t msc_sclka_hz(void)
{
	uint32_t cpccr = x1600_rd32(X1600_CPCCR);

	switch ((cpccr >> X1600_CPCCR_SCLKA_SEL_SFT) & 0x3u) {
	case 1u:
		return X1600_EXTAL_HZ;
	case 2u:
		return msc_pll_hz(x1600_rd32(X1600_CPAPCR));
	default:
		return 0u;
	}
}

static uint32_t msc_mpll_hz(void)
{
	uint32_t pcr = x1600_rd32(X1600_CPMPCR);

	/* CPMPCR bit 0 = PLLEN, bit 3 = on/stable (clk-pll-v2 PLL_DESC). */
	if ((pcr & 0x1u) == 0u || (pcr & 0x8u) == 0u)
		return 0u;
	return msc_pll_hz(pcr);
}

/*
 * Program CDR + CLKRT for the largest bus rate <= hz.  The CDR divides a
 * muxed parent (0 = sclka, 1 = mpll) by (val+1)*2; CLKRT then divides by
 * 2^rt.  CLKRT=0 is preferred (soc_msc.c warns about CLKRT != 0 during
 * normal r/w), so among equal rates the smallest CLKRT wins.
 */
static int msc_program_clock(const struct msc_cfg *c, struct msc_state *st,
			     uint32_t hz)
{
	const uint32_t parent[2][2] = {
		{ 1u, msc_mpll_hz() },	/* mux 1 = mpll */
		{ 0u, msc_sclka_hz() },	/* mux 0 = sclka */
	};
	uint32_t best_val = 0u, best_mux = 0u, best_rt = 0u, best = 0u;
	uint32_t cdr, i, v;
	uint64_t dl;
	int found = 0;

	if (hz == 0u)
		return X1600_MSC_EIO;

	for (i = 0u; i < 2u; i++) {
		uint32_t phz = parent[i][1];

		if (phz == 0u)
			continue;
		for (v = 0u; v < 256u; v++) {
			uint32_t r0 = phz / ((v + 1u) * 2u);
			uint32_t rt_v = 0u, r = r0;

			if (r0 == 0u)
				continue;
			while (r > hz && rt_v < 7u) {
				r >>= 1u;
				rt_v++;
			}
			if (r > hz)
				continue;	/* even /128 too fast */
			if (!found || r > best ||
			    (r == best && rt_v < best_rt)) {
				best = r;
				best_val = v;
				best_mux = parent[i][0];
				best_rt = rt_v;
				found = 1;
			}
		}
	}

	if (!found)
		return X1600_MSC_EIO;

	/* CDR update with the CE/busy/stop handshake (clk-div.c). */
	cdr = x1600_rd32(c->cdr);
	cdr &= ~(0xFFu | (3u << 30) | (1u << 29) | (1u << 27));
	cdr |= (best_mux << 30) | best_val | (1u << 29);	/* CE=1 */
	x1600_wr32(c->cdr, cdr);

	dl = msc_now() + MSC_RESET_TIMEOUT_US;
	while ((x1600_rd32(c->cdr) & (1u << 28)) != 0u) {	/* busy */
		if (msc_expired(dl)) {
			cdr = x1600_rd32(c->cdr) & ~(1u << 29);
			x1600_wr32(c->cdr, cdr);
			return X1600_MSC_ETIMEOUT;
		}
	}
	cdr = x1600_rd32(c->cdr) & ~(1u << 29);			/* CE=0 */
	x1600_wr32(c->cdr, cdr);

	msc_wr(c, MSC_CLKRT, best_rt);

	/* Rising-edge sampling above 25 MHz, LPM otherwise (soc_msc.c). */
	msc_wr(c, MSC_LPM, best > 25000000u ? LPM_DRV_SEL_RISING | LPM_LPM
					    : LPM_LPM);

	st->clk_hz = best;
	return X1600_MSC_OK;
}

/* ---- controller reset ------------------------------------------------------ */

static int msc_reset(const struct msc_cfg *c)
{
	uint32_t clkrt = msc_rd(c, MSC_CLKRT);
	uint64_t dl;

	msc_wr(c, MSC_CTRL, CTRL_RESET);
	msc_wr(c, MSC_CTRL, msc_rd(c, MSC_CTRL) & ~CTRL_RESET);

	dl = msc_now() + MSC_RESET_TIMEOUT_US;
	while ((msc_rd(c, MSC_STAT) & STAT_IS_RESETTING) != 0u) {
		if (msc_expired(dl))
			return X1600_MSC_ETIMEOUT;
	}

	msc_wr(c, MSC_LPM, LPM_LPM);
	msc_wr(c, MSC_IMASK, 0xFFFFFFFFu);	/* polling: no IRQ sources */
	msc_wr(c, MSC_IFLG, 0xFFFFFFFFu);	/* W1C: clear stale flags  */
	msc_wr(c, MSC_RESTO, 0xFFu);		/* response timeout window */
	msc_wr(c, MSC_CLKRT, clkrt);
	return X1600_MSC_OK;
}

/* ---- pins ------------------------------------------------------------------ */

/* func_mode: 1 = MSC device function, 0 = drive the bus low (card off). */
static void msc_pinmux(const struct msc_cfg *c, int func_mode)
{
	uint32_t i;

	for (i = 0u; i < c->nbus && i < 6u; i++) {
		uint32_t pin = (i == 0u) ? c->pin_clk :
			       (i == 1u) ? c->pin_cmd :
					   c->pin_d0 + (i - 2u);

		if (func_mode) {
			/* Pull CMD/DAT idle-high; CLK is driven. */
			x1600_gpio_set_func(pin, X1600_GPIO_FUNC_0,
					    (i == 0u) ? X1600_GPIO_PULL_NONE
						      : X1600_GPIO_PULL_UP);
		} else {
			x1600_gpio_set_func(pin, X1600_GPIO_OUTPUT0,
					    X1600_GPIO_PULL_NONE);
		}
	}
}

/* ---- public host API -------------------------------------------------------- */

int x1600_msc_setup(int slot)
{
	const struct msc_cfg *c;
	struct msc_state *st;

	if (slot < 0 || slot > 1)
		return X1600_MSC_ENODEV;
	c = &msc_slots[slot];
	st = &msc_states[slot];

	x1600_cpm_enable_gate(c->gate);

	if (c->cd_pin >= 0) {
		x1600_gpio_set_func((uint32_t)c->cd_pin, X1600_GPIO_INPUT,
				    X1600_GPIO_PULL_UP);
	}
	if (c->pwr_pin >= 0 && !st->powered) {
		/* Output, inactive: the slot supply starts cut. */
		x1600_gpio_set_func((uint32_t)c->pwr_pin, X1600_GPIO_OUTPUT0,
				    X1600_GPIO_PULL_NONE);
		x1600_gpio_set_value((uint32_t)c->pwr_pin,
				     c->pwr_active ? 0 : 1);
	}

	msc_pinmux(c, 1);
	st->width = 1u;
	if (msc_reset(c) != X1600_MSC_OK)
		return X1600_MSC_EIO;
	if (msc_program_clock(c, st, 400000u) != X1600_MSC_OK)
		return X1600_MSC_EIO;	/* 400 kHz identification clock */

	st->set_up = 1u;
	return X1600_MSC_OK;
}

int x1600_msc_card_present(int slot)
{
	const struct msc_cfg *c;

	if (slot < 0 || slot > 1)
		return 0;
	c = &msc_slots[slot];

	if (c->cd_pin < 0)
		return 1;	/* manual/non-removable host: assume present */

	/* Self-sufficient: stage input + pull even before setup() runs
	 * (idempotent; callers may poll before any init). */
	x1600_gpio_set_func((uint32_t)c->cd_pin, X1600_GPIO_INPUT,
			    X1600_GPIO_PULL_UP);
	return x1600_gpio_get_value((uint32_t)c->cd_pin) ==
	       (int)c->cd_active;
}

int x1600_msc_power(int slot, int on)
{
	const struct msc_cfg *c;
	struct msc_state *st;
	uint32_t pin;

	if (slot < 0 || slot > 1)
		return X1600_MSC_ENODEV;
	c = &msc_slots[slot];
	st = &msc_states[slot];

	if (c->pwr_pin < 0)
		return X1600_MSC_OK;	/* host without a supply switch */
	pin = (uint32_t)c->pwr_pin;

	if (on) {
		if (st->powered)
			return X1600_MSC_OK;

		/* The supply must stay cut >= 100 ms before it returns
		 * (soc_msc.c POWER_OFF_MIN_MS) or the card never fully
		 * resets.  The very first power-on waits too: the boot
		 * chain may have left the card in an unknown state. */
		if (st->off_since != 0u) {
			uint64_t now = msc_now();
			uint64_t off = now - st->off_since;
			uint64_t min = (uint64_t)MSC_POWER_OFF_MS * 1000u;

			if (off < min)
				msc_delay_us((uint32_t)(min - off));
		} else {
			msc_delay_us(MSC_POWER_OFF_MS * 1000u);
		}

		/* Output mode was staged inactive by setup(). */
		x1600_gpio_set_value(pin, c->pwr_active ? 1 : 0);
		st->off_since = 0u;
		msc_delay_us(MSC_POWER_SETTLE_US);

		/* Release the bus-low hold from the power-off path. */
		msc_pinmux(c, 1);
		st->powered = 1u;
		return X1600_MSC_OK;
	}

	if (!st->powered)
		return X1600_MSC_OK;
	x1600_gpio_set_value(pin, c->pwr_active ? 0 : 1);
	st->off_since = msc_now();
	st->powered = 0u;
	/* Hold CMD/DAT/CLK low while unpowered: left pulled up, the card
	 * keeps partial state and can come back wedged (soc_msc.c). */
	msc_pinmux(c, 0);
	return X1600_MSC_OK;
}

int x1600_msc_set_clock(int slot, uint32_t hz)
{
	if (slot < 0 || slot > 1)
		return X1600_MSC_ENODEV;
	if (msc_states[slot].set_up == 0u)
		return X1600_MSC_EIO;
	return msc_program_clock(&msc_slots[slot], &msc_states[slot], hz);
}

int x1600_msc_set_bus_width(int slot, int bits)
{
	if (slot < 0 || slot > 1)
		return X1600_MSC_ENODEV;
	if (bits != 1 && bits != 4)
		return X1600_MSC_EIO;
	msc_states[slot].width = (bits == 4) ? 4u : 1u;
	return X1600_MSC_OK;
}

int x1600_msc_recovery(int slot)
{
	const struct msc_cfg *c;
	struct msc_state *st;

	if (slot < 0 || slot > 1)
		return X1600_MSC_ENODEV;
	c = &msc_slots[slot];
	st = &msc_states[slot];

	if (st->set_up == 0u)
		return X1600_MSC_OK;
	if (msc_reset(c) != X1600_MSC_OK)
		return X1600_MSC_EIO;
	if (st->clk_hz != 0u)
		return msc_program_clock(c, st, st->clk_hz);
	return X1600_MSC_OK;
}

/* ---- command engine --------------------------------------------------------- */

static uint32_t msc_cmdat_resp(uint32_t type)
{
	switch (type) {
	case X1600_MSC_RESP_R1:
		return CMDAT_RESP_R1;
	case X1600_MSC_RESP_R2:
		return CMDAT_RESP_R2;
	case X1600_MSC_RESP_R3:
		return CMDAT_RESP_R3;
	default:
		return CMDAT_RESP_NONE;
	}
}

/* Pull the response out of the 16-bit RES FIFO (ingenic_mmc_command_done). */
static void msc_read_resp(const struct msc_cfg *c, uint32_t type,
			  uint32_t resp[4])
{
	uint32_t res;

	if (type == X1600_MSC_RESP_R2) {
		uint32_t i;

		res = msc_rd(c, MSC_RES);
		for (i = 0u; i < 4u; i++) {
			resp[i] = res << 24;
			res = msc_rd(c, MSC_RES);
			resp[i] |= res << 8;
			res = msc_rd(c, MSC_RES);
			resp[i] |= res >> 8;
		}
	} else if (type != X1600_MSC_RESP_NONE) {
		res = msc_rd(c, MSC_RES);
		resp[0] = res << 24;
		res = msc_rd(c, MSC_RES);
		resp[0] |= res << 8;
		res = msc_rd(c, MSC_RES);
		resp[0] |= res & 0xFFu;
		resp[1] = 0u;
		resp[2] = 0u;
		resp[3] = 0u;
	}
}

/* Classify STAT error bits: timeouts vs CRC. */
static int msc_stat_error(uint32_t stat)
{
	if ((stat & STAT_ERROR_MASK) == 0u)
		return X1600_MSC_OK;
	if (stat & (STAT_TO_RES | STAT_TO_READ))
		return X1600_MSC_ETIMEOUT;
	return X1600_MSC_ECRC;
}

/* Wait for STAT bits with a deadline; returns the error classification. */
static int msc_wait_stat(const struct msc_cfg *c, uint32_t bits,
			 uint32_t timeout_us)
{
	uint64_t dl = msc_now() + timeout_us;

	for (;;) {
		uint32_t stat = msc_rd(c, MSC_STAT);

		if ((stat & STAT_ERROR_MASK) != 0u)
			return msc_stat_error(stat);
		if ((stat & bits) != 0u)
			return X1600_MSC_OK;
		if (msc_expired(dl))
			return X1600_MSC_ETIMEOUT;
	}
}

/* Conservative transfer deadline: us/byte at the current bus clock. */
static uint32_t msc_us_per_byte(const struct msc_state *st)
{
	uint32_t clk = (st->clk_hz != 0u) ? st->clk_hz : 400000u;

	return 8000000u / clk + 1u;
}

/* PIO read of blocks*blksz bytes from the RX FIFO. */
static int msc_pio_read(const struct msc_cfg *c, const struct msc_state *st,
			struct x1600_msc_cmd *k)
{
	uint32_t total = k->blocks * k->blksz;
	uint8_t *p = (uint8_t *)k->buf;
	uint32_t upb = msc_us_per_byte(st);
	uint32_t done = 0u;
	uint64_t dl = msc_now() + (uint64_t)total * upb + MSC_DATA_TIMEOUT_US;

	while (done < total) {
		uint32_t word, n, i;
		uint32_t stat = msc_rd(c, MSC_STAT);

		if ((stat & STAT_ERROR_MASK) != 0u)
			return msc_stat_error(stat);
		if ((stat & STAT_DATA_FIFO_EMPTY) != 0u) {
			if (msc_expired(dl))
				return X1600_MSC_ETIMEOUT;
			continue;
		}

		word = msc_rd(c, MSC_RXFIFO);
		n = total - done;
		if (n > 4u)
			n = 4u;
		/* Wire byte order is the little-endian FIFO word. */
		for (i = 0u; i < n; i++)
			p[done + i] = (uint8_t)(word >> (8u * i));
		done += n;
	}
	return X1600_MSC_OK;
}

/* PIO write of blocks*blksz bytes into the TX FIFO. */
static int msc_pio_write(const struct msc_cfg *c, const struct msc_state *st,
			 struct x1600_msc_cmd *k)
{
	uint32_t total = k->blocks * k->blksz;
	const uint8_t *p = (const uint8_t *)k->buf;
	uint32_t upb = msc_us_per_byte(st);
	uint32_t done = 0u;
	uint64_t dl = msc_now() + (uint64_t)total * upb + MSC_DATA_TIMEOUT_US;

	while (done < total) {
		uint32_t word = 0u, n, i;
		uint32_t stat = msc_rd(c, MSC_STAT);

		if ((stat & STAT_ERROR_MASK) != 0u)
			return msc_stat_error(stat);
		if ((stat & STAT_DATA_FIFO_FULL) != 0u) {
			if (msc_expired(dl))
				return X1600_MSC_ETIMEOUT;
			continue;
		}

		n = total - done;
		if (n > 4u)
			n = 4u;
		for (i = 0u; i < n; i++)
			word |= (uint32_t)p[done + i] << (8u * i);
		msc_wr(c, MSC_TXFIFO, word);
		done += 4u;	/* FIFO is 32-bit wide; our sizes are /4 */
	}
	return X1600_MSC_OK;
}

/* Restore a sane controller state after a failed operation. */
static void msc_after_error(const struct msc_cfg *c, struct msc_state *st)
{
	msc_wr(c, MSC_IFLG, 0xFFFFFFFFu);
	msc_reset(c);
	msc_program_clock(c, st,
			  st->clk_hz != 0u ? st->clk_hz : 400000u);
}

int x1600_msc_cmd(int slot, struct x1600_msc_cmd *k)
{
	const struct msc_cfg *c;
	struct msc_state *st;
	uint32_t cmdat;
	int ret;

	if (slot < 0 || slot > 1)
		return X1600_MSC_ENODEV;
	c = &msc_slots[slot];
	st = &msc_states[slot];

	if (st->set_up == 0u)
		return X1600_MSC_ENODEV;
	if (k == 0)
		return X1600_MSC_EIO;
	if (k->blocks != 0u && (k->blksz == 0u || k->buf == 0))
		return X1600_MSC_EIO;
	/* The FIFO moves 32-bit words: only whole-word totals are exact. */
	if (k->blocks != 0u && ((k->blocks * k->blksz) & 3u) != 0u)
		return X1600_MSC_EIO;

	k->resp[0] = 0u;
	k->resp[1] = 0u;
	k->resp[2] = 0u;
	k->resp[3] = 0u;

	/* Data bookkeeping before the op (stock ingenic_mmc_data_pre). */
	if (k->blocks != 0u) {
		msc_wr(c, MSC_RDTO, 0xFFFFFFu);
		msc_wr(c, MSC_NOB, k->blocks);
		msc_wr(c, MSC_BLKLEN, k->blksz);
	}

	cmdat = msc_cmdat_resp(k->resp_type);
	if (k->busy)
		cmdat |= CMDAT_BUSY;
	if (k->init_74)
		cmdat |= CMDAT_INIT;
	if (k->blocks != 0u) {
		cmdat |= CMDAT_DATA_EN;
		if (k->is_write)
			cmdat |= CMDAT_WRITE_READ;
	}
	cmdat |= (st->width == 4u) ? CMDAT_BUS_WIDTH_4BIT : CMDAT_BUS_WIDTH_1BIT;

	msc_wr(c, MSC_IFLG, 0xFFFFFFFFu);	/* drop stale event flags */
	msc_wr(c, MSC_CMD, k->opcode);
	msc_wr(c, MSC_ARG, k->arg);
	msc_wr(c, MSC_CMDAT, cmdat);
	msc_wr(c, MSC_CTRL, CTRL_START_OP);

	/* Command + response.  With CMDAT_BUSY the flag only rises once
	 * the card releases DAT0, hence the long deadline. */
	ret = msc_wait_stat(c, STAT_END_CMD_RES,
			    k->busy ? MSC_BUSY_TIMEOUT_US : MSC_CMD_TIMEOUT_US);
	if (ret != X1600_MSC_OK) {
		msc_after_error(c, st);
		return ret;
	}

	msc_read_resp(c, k->resp_type, k->resp);
	msc_wr(c, MSC_IFLG, 0xFFFFFFFFu);

	if (k->blocks == 0u)
		return X1600_MSC_OK;

	/* Data phase: move the bytes, then wait for the transfer end. */
	ret = k->is_write ? msc_pio_write(c, st, k) : msc_pio_read(c, st, k);
	if (ret == X1600_MSC_OK) {
		if (k->is_write) {
			/* PRG_DONE: programming finished, DAT0 released. */
			ret = msc_wait_stat(c, STAT_PRG_DONE,
					    MSC_BUSY_TIMEOUT_US);
		} else {
			ret = msc_wait_stat(c, STAT_DATA_TRAN_DONE,
					    MSC_DATA_TIMEOUT_US);
		}
	}

	if (ret != X1600_MSC_OK)
		msc_after_error(c, st);
	else
		msc_wr(c, MSC_IFLG, 0xFFFFFFFFu);

	return ret;
}
