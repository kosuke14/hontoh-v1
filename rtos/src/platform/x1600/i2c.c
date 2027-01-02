/*
 * X1600E hardware I2C masters (DesignWare-style controller):
 *   bus 0: 0x10050000, PB30 SCL / PB31 SDA (AXP2101, CW2015, SGM31324)
 *   bus 1: 0x10051000, PB19 SCL / PB20 SDA (CST8xx touch)
 *   bus 3: bit-banged PB02/PB03, see i2c_gpio.c (CS4313x codec)
 *
 * Register model and programming sequence per SDK
 * module_drivers/drivers/i2c/busses/i2c-ingenic.c ("ingenic,x1600-i2c"):
 *   - the functional clock is the APB clock (gate_i2c0/i2c1 parent
 *     div_apb, clk-x1600.c GATE table), gates CLKGR0 bits 7 / 8;
 *   - speed: standard (<= 100 kHz) via SHCNT/SLCNT, fast mode (400 kHz)
 *     via FHCNT/FLCNT; SDASU setup / SDAHD hold counts;
 *   - transfers: bytes go through the data FIFO (I2C_DC); a byte with
 *     DC_STP ends the transfer with STOP; ending without STOP makes the
 *     controller issue a REPEATED START on the next command (CTRL_REST),
 *     which is how write-reg-then-read combined transfers work;
 *   - error surface: I2C_TXABRT source bits, cleared by reading
 *     I2C_CTXABRT; controller recovered by a disable/enable cycle.
 *
 * This port is polled (INTM = 0): all waits use the OST microsecond
 * clock with per-transfer deadlines.  One transfer at a time per bus;
 * a second caller gets I2C_ERR_BUSY instead of blocking.
 */
#include "hontoh/platform.h"
#include "hontoh/i2c.h"
#include "x1600_regs.h"
#include "i2c_internal.h"

/* ---- registers (i2c-ingenic.c) ---------------------------------------- */

#define I2C_CTRL	0x00u
#define I2C_TAR		0x04u
#define I2C_DC		0x10u
#define I2C_SHCNT	0x14u
#define I2C_SLCNT	0x18u
#define I2C_FHCNT	0x1Cu
#define I2C_FLCNT	0x20u
#define I2C_INTST	0x2Cu
#define I2C_INTM	0x30u
#define I2C_RXTL	0x38u
#define I2C_TXTL	0x3Cu
#define I2C_CTXABRT	0x54u	/* clear tx abort (read to clear) */
#define I2C_CSTP	0x60u	/* clear stop detect	 */
#define I2C_ENB		0x6Cu
#define I2C_STA		0x70u
#define I2C_TXFLR	0x74u
#define I2C_RXFLR	0x78u
#define I2C_SDAHD	0x7Cu
#define I2C_TXABRT	0x80u
#define I2C_SDASU	0x94u
#define I2C_ENSTA	0x9Cu

/* I2C_CTRL */
#define I2C_CTRL_SLVDIS	(1u << 6)	/* slave disabled (master only) */
#define I2C_CTRL_REST	(1u << 5)	/* repeated-start enabled       */
#define I2C_CTRL_SPDF	(2u << 1)	/* fast mode 400 kbps           */
#define I2C_CTRL_SPDS	(1u << 1)	/* standard mode 100 kbps       */
#define I2C_CTRL_MD	(1u << 0)	/* master enable                */

/* I2C_STA */
#define I2C_STA_MSTACT	(1u << 5)
#define I2C_STA_RFNE	(1u << 3)
#define I2C_STA_TFE	(1u << 2)
#define I2C_STA_TFNF	(1u << 1)

/* I2C_DC */
#define I2C_DC_STP	(1u << 9)
#define I2C_DC_READ	(1u << 8)
#define I2C_DC_REST	(1u << 10)

#define I2C_ENB_I2CENB	(1u << 0)

/* Standard/fast mode count adjustments (i2c-ingenic.c). */
#define I2C_HCNT_ADJUST(n)	((((n) - 8u) < 6u) ? 6u : ((n) - 8u))
#define I2C_LCNT_ADJUST(n)	((((n) - 1u) < 8u) ? 8u : ((n) - 1u))

/* Transfer abort sources 0x1f: 7b/10b address, tx data, gcall noack. */
#define I2C_TXABRT_NAK_MSK	0x1fu

#define I2C_FIFO_LEN		64u

/* Timeouts: per-byte budget plus a base slice (SDK scales the same way). */
#define I2C_BYTE_US(hz)		(18000000u / (hz))	/* ~9 bits, x2 */
#define I2C_BASE_TIMEOUT_US	20000u

/* ---- bus state --------------------------------------------------------- */

struct i2c_hw_bus {
	uint32_t base;		/* physical base		 */
	uint32_t gate;		/* CPM gate bit			 */
	uint32_t scl_pin;	/* global pin numbers		 */
	uint32_t sda_pin;
	uint32_t hz;		/* configured bus speed		 */
	uint32_t dev_clk;	/* functional (APB) clock	 */
	int ready;
	volatile uint8_t in_use;
};

static struct i2c_hw_bus g_i2c_hw[X1600_I2C_BUS1 + 1u] = {
	[X1600_I2C_BUS0] = {
		.base = 0x10050000u,
		.gate = X1600_GATE_I2C0,
		.scl_pin = X1600_GPIO_PB(30u),
		.sda_pin = X1600_GPIO_PB(31u),
	},
	[X1600_I2C_BUS1] = {
		.base = 0x10051000u,
		.gate = X1600_GATE_I2C1,
		.scl_pin = X1600_GPIO_PB(19u),
		.sda_pin = X1600_GPIO_PB(20u),
	},
};

static struct i2c_hw_bus *i2c_hw_bus(int bus)
{
	if (bus != X1600_I2C_BUS0 && bus != X1600_I2C_BUS1)
		return 0;
	return &g_i2c_hw[bus];
}

/* ---- low-level helpers -------------------------------------------------- */

static uint32_t i2c_rd(struct i2c_hw_bus *b, uint32_t off)
{
	return x1600_rd32(b->base + off);
}

static void i2c_wr(struct i2c_hw_bus *b, uint32_t off, uint32_t v)
{
	x1600_wr32(b->base + off, v);
}

/* Wait for the ENB/ENSTA sync or a general predicate; 0 ok, -2 timeout. */
static int i2c_wait(struct i2c_hw_bus *b, uint32_t off, uint32_t msk,
		    int want_set, uint32_t timeout_us)
{
	uint64_t start = x1600_ost_now_us();

	for (;;) {
		uint32_t v = i2c_rd(b, off) & msk;

		if (want_set ? v == msk : v == 0u)
			return I2C_OK;
		if (x1600_ost_now_us() - start >= timeout_us)
			return I2C_ERR_TIMEOUT;
	}
}

/* SDK i2c_ingenic_enable(): write ENB, wait for ENSTA to agree. */
static int i2c_hw_enable(struct i2c_hw_bus *b, int enable)
{
	i2c_wr(b, I2C_ENB, enable ? 1u : 0u);
	return i2c_wait(b, I2C_ENSTA, I2C_ENB_I2CENB, enable, 20000u);
}

/* SDK i2c_ingenic_reset(): abort/status flush, disable, 10 us, enable. */
static void i2c_hw_reset(struct i2c_hw_bus *b)
{
	(void)i2c_rd(b, I2C_TXABRT);
	(void)i2c_rd(b, I2C_INTST);
	(void)i2c_hw_enable(b, 0);
	{
		uint64_t t = x1600_ost_now_us();

		while (x1600_ost_now_us() - t < 10u)
			;
	}
	(void)i2c_hw_enable(b, 1);
}

/* SDK i2c_set_speed(): counters, setup/hold, mode. Caller disables. */
static void i2c_hw_set_speed(struct i2c_hw_bus *b, uint32_t hz)
{
	uint32_t dev_clk = b->dev_clk;
	uint32_t setup, hold, cnt_high, cnt_low, ctrl;

	if (hz <= 100000u) {
		ctrl = 0x43u | (1u << 5);	/* standard speed + REST */
		i2c_wr(b, I2C_CTRL, ctrl);
	} else {
		ctrl = 0x45u | (1u << 5);	/* fast speed + REST */
		i2c_wr(b, I2C_CTRL, ctrl);
	}

	setup = dev_clk / (hz * 4u);
	if (setup > 1u)
		setup -= 1u;
	hold = dev_clk / (hz * 4u);

	cnt_high = dev_clk / (hz * 2u);
	cnt_low = dev_clk / (hz * 2u);

	if (setup > 255u)
		setup = 255u;
	if (setup == 0u)
		setup = 1u;
	if (hold > 0xFFFFu)
		hold = 0xFFFFu;

	if (hz <= 100000u) {
		i2c_wr(b, I2C_SHCNT, I2C_HCNT_ADJUST(cnt_high));
		i2c_wr(b, I2C_SLCNT, I2C_LCNT_ADJUST(cnt_low));
	} else {
		i2c_wr(b, I2C_FHCNT, I2C_HCNT_ADJUST(cnt_high));
		i2c_wr(b, I2C_FLCNT, I2C_LCNT_ADJUST(cnt_low));
	}

	i2c_wr(b, I2C_SDASU, setup & 0xffu);
	i2c_wr(b, I2C_SDAHD, hold);
}

/* Decode TXABRT after a failed segment and recover the controller. */
static int i2c_hw_abort(struct i2c_hw_bus *b, uint32_t txabrt)
{
	(void)i2c_rd(b, I2C_CTXABRT);	/* read clears the abort status */
	i2c_hw_reset(b);
	return (txabrt & I2C_TXABRT_NAK_MSK) ? I2C_ERR_NAK : I2C_ERR_IO;
}

/* ---- polled segments -----------------------------------------------------
 * end_stop: 1 = the last byte carries DC_STP (STOP ends the transfer),
 * 0 = keep the bus (the next segment starts with a REPEATED START).
 */

static uint32_t i2c_deadline_us(size_t len, uint32_t hz)
{
	uint32_t per = I2C_BYTE_US(hz);

	if (len > 512u)
		len = 512u;
	return I2C_BASE_TIMEOUT_US + (uint32_t)len * per;
}

static int i2c_hw_write_segment(struct i2c_hw_bus *b, const uint8_t *buf,
				size_t len, int end_stop)
{
	uint32_t timeout = i2c_deadline_us(len, b->hz);
	uint64_t start = x1600_ost_now_us();
	size_t i;
	int ret;

	(void)i2c_rd(b, I2C_CTXABRT);
	i2c_wr(b, I2C_TXTL, 0u);

	/* Fill the TX FIFO, throttling on TFNF (never write it full).  The
	 * whole segment shares one deadline, so a stuck controller cannot
	 * multiply the timeout by the byte count. */
	for (i = 0; i < len; i++) {
		uint32_t dc = buf[i];
		uint32_t remain;
		uint64_t now = x1600_ost_now_us();

		if (end_stop && i + 1u == len)
			dc |= I2C_DC_STP;
		if (now - start >= timeout)
			return I2C_ERR_TIMEOUT;
		remain = timeout - (uint32_t)(now - start);
		ret = i2c_wait(b, I2C_STA, I2C_STA_TFNF, 1, remain);
		if (ret != I2C_OK)
			return I2C_ERR_TIMEOUT;
		i2c_wr(b, I2C_DC, dc);
	}

	/* Drained when the TX FIFO is empty; with STOP also wait for the
	 * master to leave the bus (SDK waits for the stop/tx-emp irqs). */
	for (;;) {
		uint32_t sta, ab;

		sta = i2c_rd(b, I2C_STA);
		ab = i2c_rd(b, I2C_TXABRT);
		if (ab)
			return i2c_hw_abort(b, ab);
		if ((sta & I2C_STA_TFE) &&
		    (!end_stop || (sta & I2C_STA_MSTACT) == 0u))
			break;
		if (x1600_ost_now_us() - start >= timeout)
			return I2C_ERR_TIMEOUT;
	}
	return I2C_OK;
}

static int i2c_hw_read_segment(struct i2c_hw_bus *b, uint8_t *buf,
			       size_t len, int end_stop, int restart)
{
	uint32_t timeout = i2c_deadline_us(len, b->hz);
	uint64_t start;
	size_t queued = 0, got = 0;
	int ret;

	(void)i2c_rd(b, I2C_CTXABRT);
	i2c_wr(b, I2C_RXTL, 0u);

	/* Drop stale RX bytes. */
	while (i2c_rd(b, I2C_STA) & I2C_STA_RFNE)
		(void)i2c_rd(b, I2C_DC);

	/* Queue read commands and drain results in one loop, so reads
	 * longer than the FIFO pair still flow (SDK paces the same way in
	 * i2c_send_rcmd).  The last command carries STOP when asked; the
	 * first command carries RESTART when this read follows a write
	 * segment (combined register write-then-read).  The controller
	 * emits the repeated START for that command. */
	start = x1600_ost_now_us();
	while (got < len) {
		uint32_t sta, ab;

		sta = i2c_rd(b, I2C_STA);
		if (queued < len && (sta & I2C_STA_TFNF)) {
			uint32_t dc = I2C_DC_READ;

			if (restart && queued == 0u)
				dc |= I2C_DC_REST;
			if (end_stop && queued + 1u == len)
				dc |= I2C_DC_STP;
			i2c_wr(b, I2C_DC, dc);
			queued++;
			continue;
		}
		if (sta & I2C_STA_RFNE) {
			buf[got++] = (uint8_t)(i2c_rd(b, I2C_DC) & 0xffu);
			continue;
		}
		ab = i2c_rd(b, I2C_TXABRT);
		if (ab)
			return i2c_hw_abort(b, ab);
		if (x1600_ost_now_us() - start >= timeout)
			return I2C_ERR_TIMEOUT;
	}

	if (end_stop) {
		/* Wait for the master to release the bus. */
		ret = i2c_wait(b, I2C_STA, I2C_STA_MSTACT, 0, timeout);
		if (ret != I2C_OK)
			return I2C_ERR_TIMEOUT;
	}
	{
		uint32_t ab = i2c_rd(b, I2C_TXABRT);

		if (ab)
			return i2c_hw_abort(b, ab);
	}
	return I2C_OK;
}

/* ---- hardware bus API ---------------------------------------------------- */

static int i2c_hw_init(struct i2c_hw_bus *b, uint32_t hz)
{
	int ret;

	if (!b)
		return I2C_ERR_PARAM;
	if (hz == 0u)
		hz = 400000u;			/* task spec: 400 kHz */
	if (hz > 400000u)
		hz = 400000u;
	if (hz < 10000u)
		hz = 10000u;

	x1600_cpm_enable_gate(b->gate);

	b->dev_clk = x1600_cpm_apb_hz();
	if (b->dev_clk == 0u)
		return I2C_ERR_IO;		/* APB clock stopped? */

	/* Pinmux from the stock dts groups i2c0-pb / i2c1-pb_f0
	 * (funcsel 0); the pads have no configurable pull. */
	x1600_gpio_set_func(b->scl_pin, X1600_GPIO_FUNC_0, X1600_GPIO_PULL_NONE);
	x1600_gpio_set_func(b->sda_pin, X1600_GPIO_FUNC_0, X1600_GPIO_PULL_NONE);

	/* Master-only controller: slave disabled, restarts on, all
	 * interrupts masked (polled operation). */
	(void)i2c_hw_enable(b, 0);
	i2c_hw_set_speed(b, hz);
	i2c_wr(b, I2C_INTM, 0u);
	i2c_wr(b, I2C_RXTL, 0u);
	i2c_wr(b, I2C_TXTL, 0u);
	i2c_wr(b, I2C_TAR, 0u);
	ret = i2c_hw_enable(b, 1);
	if (ret != I2C_OK)
		return ret;

	b->hz = hz;
	b->ready = 1;
	return I2C_OK;
}

static int i2c_hw_transfer(struct i2c_hw_bus *b, uint8_t addr7,
			   const uint8_t *tx, size_t txlen,
			   uint8_t *rx, size_t rxlen)
{
	int ret;

	if (!b || addr7 > 0x7fu || (txlen && !tx) || (rxlen && !rx) ||
	    (!txlen && !rxlen))
		return I2C_ERR_PARAM;
	if (!b->ready)
		return I2C_ERR_IO;
	if (b->in_use)
		return I2C_ERR_BUSY;
	b->in_use = 1u;

	/* Target address: program while disabled (DW requirement). */
	(void)i2c_hw_enable(b, 0);
	i2c_wr(b, I2C_TAR, addr7);
	ret = i2c_hw_enable(b, 1);
	if (ret != I2C_OK) {
		b->in_use = 0u;
		return I2C_ERR_TIMEOUT;
	}

	if (txlen) {
		ret = i2c_hw_write_segment(b, tx, txlen, rxlen == 0u);
		if (ret != I2C_OK)
			goto out;
	}
	if (rxlen) {
		ret = i2c_hw_read_segment(b, rx, rxlen, 1, txlen != 0u);
		if (ret != I2C_OK)
			goto out;
	}

out:
	if (ret != I2C_OK)
		i2c_hw_reset(b);
	b->in_use = 0u;
	return ret;
}

/* ---- public API (hontoh/i2c.h) ------------------------------------------- */

int x1600_i2c_init(int bus, uint32_t hz)
{
	if (bus == X1600_I2C_BUS3)
		return i2c_gpio_init(i2c_gpio_bus3(), hz);
	return i2c_hw_init(i2c_hw_bus(bus), hz);
}

int x1600_i2c_transfer(int bus, uint8_t addr7,
		       const uint8_t *tx, size_t txlen,
		       uint8_t *rx, size_t rxlen)
{
	if (bus == X1600_I2C_BUS3)
		return i2c_gpio_transfer(i2c_gpio_bus3(), addr7,
					 tx, txlen, rx, rxlen);
	return i2c_hw_transfer(i2c_hw_bus(bus), addr7, tx, txlen, rx, rxlen);
}

int x1600_i2c_write(int bus, uint8_t addr7, const uint8_t *buf, size_t len)
{
	return x1600_i2c_transfer(bus, addr7, buf, len, 0, 0);
}

int x1600_i2c_read(int bus, uint8_t addr7, uint8_t *buf, size_t len)
{
	return x1600_i2c_transfer(bus, addr7, 0, 0, buf, len);
}

int x1600_i2c_write_reg(int bus, uint8_t addr7, uint8_t reg, uint8_t val)
{
	uint8_t out[2];

	out[0] = reg;
	out[1] = val;
	return x1600_i2c_transfer(bus, addr7, out, 2u, 0, 0);
}

int x1600_i2c_read_reg(int bus, uint8_t addr7, uint8_t reg, uint8_t *val)
{
	return x1600_i2c_read_regs(bus, addr7, reg, val, 1u);
}

/* Write the register offset, then REPEATED START into the read. */
int x1600_i2c_read_regs(int bus, uint8_t addr7, uint8_t reg,
			uint8_t *buf, size_t len)
{
	return x1600_i2c_transfer(bus, addr7, &reg, 1u, buf, len);
}
