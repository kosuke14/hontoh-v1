/*
 * X1600E Synopsys DWC2 USB OTG core, device (gadget) mode - bare metal.
 *
 * Port of the stock Linux dwc2 gadget path (SDK
 * drivers/usb/dwc2/{gadget.c,core.c,hw.h}, "ingenic,dwc2-hsotg") to the
 * Hontoh RTOS platform layer.  Everything register-level is copied from
 * hw.h; the initialisation order follows dwc2_hsotg_core_init_disconnected()
 * (GUSBCFG TOUTCAL/no HNP-SRP, UTMI+ 16-bit, core soft reset, FIFOs,
 * DCFG.DEVSPD_HS|EPMISCNT(1), SFTDISCON until connect, EP0 armed for the
 * first setup packet, global NAK clear) and the interrupt flow follows
 * dwc2_hsotg_irq(): one-shot core events cleared inline, the RX FIFO
 * drained packet-by-packet through GRXSTSP (OUTRX/OUTDONE/SETUPRX/
 * SETUPDONE entries - PIO/"slave" mode, which is what the stock firmware
 * runs, its dts having no "g-use-dma"), per-endpoint flags through
 * DAINT/DxEPINT.
 *
 * Facts (stock dts otg_new@0x13500000 + u-boot x1600 clk.c +
 * module_drivers/clk/ingenic-v2/clk-x1600.c):
 *   - core registers 0x13500000, 256 KiB window; IRQ = INTC flat 1
 *     (interrupt-parent INTC, interrupts = <1>).
 *   - CPM CLKGR0 bit 3 gates the OTG AHB clock (set-to-disable); OPCR
 *     bit 23 gates the PHY APB clock (see usb_phy.c).
 *   - FIFO sizes from the stock dts (g-rx-fifo-size 0x448,
 *     g-np-tx-fifo-size 0x200, g-tx-fifo-size 0x10 0x10 0x10 0x80 0x100
 *     0x100 0x200 0x300 -> dedicated IN-EP FIFO slots 1..8; EP0 shares the
 *     non-periodic FIFO).  Total depth comes from GHWCFG3 at runtime.
 *   - UTMI+ 16-bit PHY (phy_utmi_width = 16 in the SDK dwc2 platform
 *     params), turnaround time left at the core reset default 9, exactly
 *     like the stock gadget (dwc2_hsotg_core_init_disconnected never
 *     rewrites USBTRDTIM in device mode).
 *   - FIFO allocator: an IN endpoint takes the smallest free dedicated
 *     FIFO slot that fits two maxpackets (falls back to one), mirroring
 *     dwc2_hsotg_ep_enable()'s DPTXFSIZN search.
 *
 * Threading: the IRQ handler (INTC level IRQ, EXL = 1) only moves FIFO
 * data between the core and request buffers, records completions in a
 * static ring and flags the USB task.  Class callbacks, EP0 control
 * handling and all slow paths run in task context via hontoh_usb_poll().
 * Every register-poll wait is bounded by x1600_ost_now_us(); there is no
 * malloc, no allocation and no blocking call anywhere near the interrupt.
 * Task-side mutations of shared state (request queue, FIFO map, flags)
 * hold IRQ 1 disabled for the duration.
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "tron/tron.h"
#include "hontoh/platform.h"
#include "hontoh/irq.h"
#include "hontoh/usb.h"
#include "x1600_regs.h"

/*
 * Internal low-level interface provided by rtos/src/platform/x1600/usb_phy.c.
 * Kept as a plain prototype block (no shared private header) so the
 * controller driver stays within its two-file scope, like the lcd/st7789
 * pair.
 */
int  x1600_usb_phy_init(void);
void x1600_usb_phy_shutdown(void);
void x1600_usb_phy_drvvbus(int on);

/* ---- Physical base + register access ------------------------------------ */

#define DWC2_BASE		0x13500000u
#define DWC2_KSEG1		X1600_KSEG1(DWC2_BASE)

static inline uint32_t d2_rd(uint32_t off)
{
	return *(volatile uint32_t *)(DWC2_KSEG1 + off);
}

static inline void d2_wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(DWC2_KSEG1 + off) = v;
}

static inline void d2_set(uint32_t off, uint32_t bits)
{
	d2_wr(off, d2_rd(off) | bits);
}

static inline void d2_clr(uint32_t off, uint32_t bits)
{
	d2_wr(off, d2_rd(off) & ~bits);
}

/* EP data FIFO window: one 4 KiB slot per endpoint. */
static inline volatile uint32_t *d2_fifo(uint32_t ep)
{
	return (volatile uint32_t *)(DWC2_KSEG1 + 0x1000u + ep * 0x1000u);
}

/* ---- Core registers (SDK dwc2/hw.h) -------------------------------------- */

#define GOTGCTL		0x000u
#define GOTGCTL_BSESVLD		(1u << 19)
#define GOTGINT		0x004u
#define GAHBCFG		0x008u
#define GAHBCFG_NP_TXF_EMP_LVL	(1u << 7)
#define GAHBCFG_P_TXF_EMP_LVL	(1u << 8)
#define GAHBCFG_GLBL_INTR_EN	(1u << 0)
#define GUSBCFG		0x00Cu
#define GUSBCFG_FORCEDEVMODE	(1u << 30)
#define GUSBCFG_USBTRDTIM_MSK	(0xFu << 10)
#define GUSBCFG_HNPCAP		(1u << 9)
#define GUSBCFG_SRPCAP		(1u << 8)
#define GUSBCFG_PHYIF16		(1u << 3)
#define GUSBCFG_ULPI_UTMI_SEL	(1u << 4)
#define GUSBCFG_TOUTCAL(x)	((x) << 0)
#define GRSTCTL		0x010u
#define GRSTCTL_AHBIDLE		(1u << 31)
#define GRSTCTL_TXFNUM(x)	((x) << 6)
#define GRSTCTL_TXFFLSH		(1u << 5)
#define GRSTCTL_RXFFLSH		(1u << 4)
#define GRSTCTL_CSFTRST		(1u << 0)
#define GINTSTS		0x014u
#define GINTMSK		0x018u
#define GINTSTS_WKUPINT		(1u << 31)
#define GINTSTS_SESSREQINT	(1u << 30)
#define GINTSTS_RESETDET	(1u << 23)
#define GINTSTS_OEPINT		(1u << 19)
#define GINTSTS_IEPINT		(1u << 18)
#define GINTSTS_ENUMDONE	(1u << 13)
#define GINTSTS_USBRST		(1u << 12)
#define GINTSTS_USBSUSP		(1u << 11)
#define GINTSTS_ERLYSUSP	(1u << 10)
#define GINTSTS_GOUTNAKEFF	(1u << 7)
#define GINTSTS_GINNAKEFF	(1u << 6)
#define GINTSTS_RXFLVL		(1u << 4)
#define GINTSTS_OTGINT		(1u << 2)
#define GRXSTSP		0x020u
#define GRXSTS_PKTSTS_MSK	(0xFu << 17)
#define GRXSTS_PKTSTS_GLOBALOUTNAK 1u
#define GRXSTS_PKTSTS_OUTRX	2u
#define GRXSTS_PKTSTS_OUTDONE	3u
#define GRXSTS_PKTSTS_SETUPDONE	4u
#define GRXSTS_PKTSTS_DATATOGGLEERR 5u
#define GRXSTS_PKTSTS_SETUPRX	6u
#define GRXSTS_BYTECNT_MSK	(0x7FFu << 4)
#define GRXSTS_EPNUM_MSK	(0xFu << 0)
#define GRXFSIZ		0x024u
#define GNPTXFSIZ	0x028u
#define GNPTXSTS	0x02Cu
#define GSNPSID		0x040u
#define GHWCFG2		0x048u
#define GHWCFG2_NUM_DEV_EP_MSK	(0xFu << 10)
#define GHWCFG2_NUM_DEV_EP_SFT	10u
#define GHWCFG3		0x04Cu
#define GHWCFG3_DFIFO_DEPTH_MSK	(0xFFFFu << 16)
#define GHWCFG4		0x050u
#define GHWCFG4_NUM_IN_EPS_MSK	(0xFu << 26)
#define GHWCFG4_NUM_IN_EPS_SFT	26u
#define GHWCFG4_DED_FIFO_EN	(1u << 25)
#define GDFIFOCFG	0x05Cu
#define DPTXFSIZN(n)	(0x104u + ((n) - 1u) * 4u)
#define FIFOSIZE_DEPTH_SFT	16u

#define DCFG		0x800u
#define DCFG_EPMISCNT(x)	((x) << 18)
#define DCFG_DEVADDR_MSK	(0x7Fu << 4)
#define DCFG_DEVADDR_SFT	4u
#define DCFG_DEVSPD_HS		0u
#define DCTL		0x804u
#define DCTL_PWRONPRGDONE	(1u << 11)
#define DCTL_CGOUTNAK		(1u << 10)
#define DCTL_CGNPINNAK		(1u << 8)
#define DCTL_TSTCTL_MSK		(0x7u << 4)
#define DCTL_TSTCTL_SFT		4u
#define DCTL_GOUTNAKSTS		(1u << 3)
#define DCTL_SFTDISCON		(1u << 1)
#define DSTS		0x808u
#define DSTS_ENUMSPD_MSK	(0x3u << 1)
#define DSTS_ENUMSPD_SFT	1u
#define DSTS_ENUMSPD_HS		0u
#define DSTS_ENUMSPD_FS		1u
#define DSTS_ENUMSPD_FS48	3u
#define DIEPMSK		0x810u
#define DIEPMSK_TIMEOUTMSK	(1u << 3)
#define DIEPMSK_INTKNTXFEMPMSK	(1u << 4)
#define DIEPMSK_EPDISBLDMSK	(1u << 1)
#define DIEPMSK_XFERCOMPLMSK	(1u << 0)
#define DOEPMSK		0x814u
#define DOEPMSK_SETUPMSK	(1u << 3)
#define DOEPMSK_EPDISBLDMSK	(1u << 1)
#define DAINT		0x818u
#define DAINTMSK	0x81Cu
#define DAINT_OUT_SFT		16u

#define DIEPCTL0	0x900u
#define DOEPCTL0	0xB00u
#define DIEPCTL(n)	(0x900u + (n) * 0x20u)
#define DOEPCTL(n)	(0xB00u + (n) * 0x20u)
#define DXEPCTL_EPENA		(1u << 31)
#define DXEPCTL_SETD0PID	(1u << 28)
#define DXEPCTL_SNAK		(1u << 27)
#define DXEPCTL_CNAK		(1u << 26)
#define DXEPCTL_TXFNUM_SFT	22u
#define DXEPCTL_STALL		(1u << 21)
#define DXEPCTL_EPTYPE_MSK	(0x3u << 18)
#define DXEPCTL_EPTYPE_BULK	(0x2u << 18)
#define DXEPCTL_EPTYPE_INT	(0x3u << 18)
#define DXEPCTL_USBACTEP	(1u << 15)
#define DXEPCTL_MPS_MSK		(0x7FFu << 0)
/* EP0 MPS encoding (D0EPCTL_MPS_*): 64 bytes = 0. */

#define DIEPINT(n)	(0x908u + (n) * 0x20u)
#define DOEPINT(n)	(0xB08u + (n) * 0x20u)
#define DXEPINT_INTKNTXFEMP	(1u << 4)
#define DXEPINT_TIMEOUT		(1u << 3)
#define DXEPINT_EPDISBLD	(1u << 1)
#define DXEPINT_XFERCOMPL	(1u << 0)

#define DIEPTSIZ0	0x910u
#define DIEPTSIZ(n)	(0x910u + (n) * 0x20u)
#define DOEPTSIZ(n)	(0xB10u + (n) * 0x20u)
#define DOEPTSIZ0_SUPCNT(x)	((x) << 29)
#define DXEPTSIZ_PKTCNT(x)	((x) << 19)
#define DXEPTSIZ_PKTCNT_GET(v)	(((v) >> 19) & 0x3FFu)
#define DXEPTSIZ_XFERSIZE_GET(v) ((v) & 0x7FFFFu)

#define DTXFSTS(n)	(0x918u + (n) * 0x20u)

/* ---- Platform facts ------------------------------------------------------- */

#define X1600_GATE_OTG	3u		/* CPM CLKGR0 bit 3 (u-boot)      */
#define X1600_IRQ_OTG	1u		/* INTC flat IRQ 1 (stock dts)    */

/* Stock dts otg_new FIFO configuration (words). */
#define D2_RXFIFO_WORDS		0x448u
#define D2_NPTXFIFO_WORDS	0x200u
static const uint16_t d2_tx_fifo_words[8] = {	/* dedicated slots 1..8 */
	0x10, 0x10, 0x10, 0x80, 0x100, 0x100, 0x200, 0x300
};
#define D2_TX_FIFO_SLOTS	8u

#define D2_MAX_EPS		16u
#define D2_EP0_MPS		64u
#define D2_EP0_BUF		256u	/* EP0 IN reply copy buffer          */
#define D2_CTRL_OUT_BUF		128u	/* EP0 OUT data stage buffer         */
#define D2_DONE_RING		16u
#define D2_REQ_POOL		16u

/* ---- Internal types -------------------------------------------------------- */

struct d2_ep {
	uint8_t   index;
	uint8_t   dir_in;
	uint8_t   type;
	uint8_t   opened;
	uint16_t  maxpacket;
	uint8_t   halted;
	uint8_t   zlp_needed;		/* IN: req->zero needs a trailing ZLP */
	uint8_t   zlp_armed;		/* IN: the ZLP is in hardware         */
	int8_t    fifo_slot;		/* dedicated IN FIFO, -1 = shared/none */
	uint32_t  fifo_bytes;
	uint32_t  buf_off;		/* IN: buffer offset of current part  */
	uint32_t  fifo_loaded;		/* IN: bytes pushed for current part  */
	struct d2_req *active;		/* request in hardware               */
	struct d2_req *pending;		/* queued behind it (depth 1)        */
};

struct d2_req {
	struct husb_req *req;
	struct d2_ep   *ep;
	struct d2_req  *next;
	uint8_t         in_pool;
};

struct d2_done_entry {
	struct d2_req  *r;
	int             status;
};

/* EP0 control state machine (mirrors the kernel's dwc2_ep0_state). */
enum d2_ep0_state {
	EP0_IDLE = 0,			/* waiting for a setup packet        */
	EP0_SETUP,			/* setup received, pending task      */
	EP0_DATA_IN,			/* sending control data              */
	EP0_DATA_OUT,			/* receiving control data            */
	EP0_STATUS_IN,			/* sending status ZLP                */
	EP0_STATUS_OUT,			/* receiving status ZLP              */
};

/* Bus-state flags handed to the task (masked swap). */
#define D2_BUS_RESET		(1u << 0)
#define D2_BUS_ENUMDONE		(1u << 1)
#define D2_BUS_SUSPEND		(1u << 2)
#define D2_BUS_RESUME		(1u << 3)
#define D2_BUS_DISCONNECT	(1u << 4)
#define D2_BUS_CTRL_OUT		(1u << 5)	/* EP0 OUT data arrived  */

/* Task event bit. */
#define D2_EVT_WORK		1u

static struct {
	int        init;
	int        connected;
	volatile int evented;		/* work was flagged to the task      */
	uint32_t   snpsid;
	uint32_t   num_dev_eps;		/* GHWCFG2, includes EP0             */
	uint32_t   num_in_eps;		/* GHWCFG4                           */
	uint32_t   dfifo_words;		/* GHWCFG3 total depth               */
	int        dedicated_fifos;	/* GHWCFG4.DED_FIFO_EN               */
	uint32_t   fifo_map;		/* allocated dedicated slots         */
	enum husb_state state;
	enum husb_speed speed;
	uint8_t    address;
	uint8_t    test_mode_pending;
	uint8_t    remote_wakeup;

	/* EP0 control transfer state. */
	enum d2_ep0_state ep0_state;
	uint8_t    ep0_armed;		/* a stage was armed for this setup  */
	struct husb_setup setup;
	volatile uint8_t setup_pending;
	uint8_t    ctrl_in_buf[D2_EP0_BUF];
	uint32_t   ctrl_in_len;
	uint32_t   ctrl_in_pos;
	uint32_t   ctrl_in_chunk;	/* bytes programmed in DIEPTSIZ0     */
	uint8_t    ctrl_out_buf[D2_CTRL_OUT_BUF];
	uint32_t   ctrl_out_len;
	uint32_t   ctrl_out_pos;

	struct d2_ep eps_in[D2_MAX_EPS];
	struct d2_ep eps_out[D2_MAX_EPS];

	struct d2_req req_pool[D2_REQ_POOL];
	struct d2_req *req_free;

	/* ISR -> task completion ring (single producer, single consumer). */
	volatile uint8_t done_head;
	volatile uint8_t done_tail;
	struct d2_done_entry done_ring[D2_DONE_RING];

	volatile uint32_t bus_flags;

	int rx_masked;			/* RXFLVL deferred to the task       */

	ID evt;
	ID task;
	int task_created;

	const struct hontoh_usb_class *cls;
} g;

/* forward decls */
static void ep_start_req(struct d2_ep *ep, struct d2_req *r);
static void ep0_arm_setup(void);
static void ep0_program_in(uint32_t len);
static void ep0_stall_now(void);
static void rx_drain(void);

/* ---- Small helpers --------------------------------------------------------- */

static void logc(const char *s)
{
	x1600_uart_puts(s);
}

static void logx(uint32_t v)
{
	static const char hx[] = "0123456789abcdef";
	char b[11];
	int i;

	b[0] = '0';
	b[1] = 'x';
	for (i = 0; i < 8; i++)
		b[2 + i] = hx[(v >> (28 - i * 4)) & 0xFu];
	b[10] = '\0';
	x1600_uart_puts(b);
}

/* Bounded register wait: returns 0 when (rd() & mask) == want, else -ETIME. */
static int wait_reg(uint32_t off, uint32_t mask, int want, uint32_t timeout_us)
{
	uint64_t deadline = x1600_ost_now_us() + timeout_us;

	for (;;) {
		if (!!(d2_rd(off) & mask) == !!want)
			return 0;
		if (x1600_ost_now_us() >= deadline)
			return HUSB_ETIME;
	}
}

static void delay_us(uint32_t us)
{
	uint64_t end = x1600_ost_now_us() + us;

	while (x1600_ost_now_us() < end)
		;
}

/* ---- Request pool (task context only; never touched by the ISR) -------------- */

static struct d2_req *req_get(void)
{
	struct d2_req *r = g.req_free;

	if (!r)
		return NULL;
	g.req_free = r->next;
	r->next = NULL;
	return r;
}

static void req_put(struct d2_req *r)
{
	if (!r)
		return;
	r->in_pool = 0;
	r->ep = NULL;
	r->req = NULL;
	r->next = g.req_free;
	g.req_free = r;
}

/* ---- Completion ring (ISR producer / task consumer) ---------------------------- */

static void done_push_isr(struct d2_req *r, int status)
{
	uint8_t head = g.done_head;
	uint8_t next = (uint8_t)((head + 1u) % D2_DONE_RING);

	if (next == g.done_tail)	/* full: drop the oldest entry */
		g.done_tail = (uint8_t)((g.done_tail + 1u) % D2_DONE_RING);
	g.done_ring[head].r = r;
	g.done_ring[head].status = status;
	g.done_head = next;
	g.evented = 1;
}

/*
 * Complete and dispose of an endpoint's requests.  Runs from the ISR (bus
 * reset) and from the task (close/stall) - the wrapper goes back to the
 * pool only from the task, via the completion ring.
 */
static void kill_ep_reqs(struct d2_ep *ep, int status)
{
	if (ep->active) {
		struct d2_req *r = ep->active;

		ep->active = NULL;
		ep->fifo_loaded = 0;
		ep->zlp_needed = 0;
		ep->zlp_armed = 0;
		if (r->req)
			done_push_isr(r, status);
	}
	if (ep->pending) {
		struct d2_req *r = ep->pending;

		ep->pending = NULL;
		if (r->req)
			done_push_isr(r, status);
	}
}

/* ---- FIFO plumbing -------------------------------------------------------------- */

/* Push `len` bytes of `buf` into an endpoint's data FIFO (word writes). */
static void fifo_push(uint32_t ep, const uint8_t *buf, uint32_t len)
{
	volatile uint32_t *f = d2_fifo(ep);
	uint32_t words = len >> 2;
	uint32_t i;

	if ((((uintptr_t)buf) & 3u) == 0u) {
		const uint32_t *src = (const uint32_t *)(const void *)buf;

		for (i = 0; i < words; i++)
			*f = src[i];
	} else {
		for (i = 0; i < words; i++) {
			uint32_t w = (uint32_t)buf[i * 4] |
				     ((uint32_t)buf[i * 4 + 1] << 8) |
				     ((uint32_t)buf[i * 4 + 2] << 16) |
				     ((uint32_t)buf[i * 4 + 3] << 24);
			*f = w;
		}
	}
	/* Trailing bytes go through one padded word; the core only counts
	 * XFERSIZE bytes, so the padding is ignored. */
	len &= 3u;
	if (len) {
		uint32_t w = 0;

		for (i = 0; i < len; i++)
			w |= (uint32_t)buf[words * 4 + i] << (i * 8);
		*f = w;
	}
}

/* Read `len` bytes from an endpoint's data FIFO into `buf`. */
static void fifo_pull(uint32_t ep, uint8_t *buf, uint32_t len)
{
	volatile uint32_t *f = d2_fifo(ep);
	uint32_t words = len >> 2;
	uint32_t i;

	if ((((uintptr_t)buf) & 3u) == 0u) {
		uint32_t *dst = (uint32_t *)(void *)buf;

		for (i = 0; i < words; i++)
			dst[i] = *f;
	} else {
		for (i = 0; i < words; i++) {
			uint32_t w = *f;

			buf[i * 4] = (uint8_t)w;
			buf[i * 4 + 1] = (uint8_t)(w >> 8);
			buf[i * 4 + 2] = (uint8_t)(w >> 16);
			buf[i * 4 + 3] = (uint8_t)(w >> 24);
		}
	}
	len &= 3u;
	if (len) {
		uint32_t w = *f;

		for (i = 0; i < len; i++)
			buf[words * 4 + i] = (uint8_t)(w >> (i * 8));
	}
}

/* Discard ceil(len/4) words from an endpoint FIFO (no request home). */
static void fifo_drain(uint32_t ep, uint32_t len)
{
	volatile uint32_t *f = d2_fifo(ep);
	uint32_t words = (len + 3u) >> 2;

	while (words--)
		(void)*f;
}

/* Flush one TX FIFO slot (GRSTCTL), bounded wait.  Task context only. */
static void flush_txfifo(uint32_t num)
{
	d2_wr(GRSTCTL, GRSTCTL_TXFNUM(num) | GRSTCTL_TXFFLSH);
	(void)wait_reg(GRSTCTL, GRSTCTL_TXFFLSH, 0, 10000);
}

/* Fire-and-forget flush for the ISR: the bit self-clears; nobody needs to
 * observe it (the endpoint is being disabled). */
static void flush_txfifo_async(uint32_t num)
{
	d2_wr(GRSTCTL, GRSTCTL_TXFNUM(num) | GRSTCTL_TXFFLSH);
}

/* ---- FIFO sizing (stock dts) ------------------------------------------------------- */

static void init_fifos(void)
{
	uint32_t addr = D2_RXFIFO_WORDS + D2_NPTXFIFO_WORDS;
	uint32_t slot;

	d2_wr(GRXFSIZ, D2_RXFIFO_WORDS);
	/* GNPTXFSIZ: start address [15:0] (end of the RX FIFO), depth [31:16]. */
	d2_wr(GNPTXFSIZ, (D2_NPTXFIFO_WORDS << FIFOSIZE_DEPTH_SFT) |
			  D2_RXFIFO_WORDS);

	for (slot = 1; slot <= D2_TX_FIFO_SLOTS; slot++) {
		uint32_t sz = d2_tx_fifo_words[slot - 1u];

		d2_wr(DPTXFSIZN(slot), (sz << FIFOSIZE_DEPTH_SFT) | addr);
		addr += sz;
	}

	/* GDFIFOCFG: [15:0] total depth, [31:16] next free base. */
	d2_wr(GDFIFOCFG, (addr << 16) | (g.dfifo_words & 0xFFFFu));

	/* Flush every FIFO before continuing (dwc2_hsotg_init_fifo). */
	flush_txfifo(0x10);
	d2_wr(GRSTCTL, GRSTCTL_RXFFLSH);
	(void)wait_reg(GRSTCTL, GRSTCTL_RXFFLSH, 0, 10000);
}

/* ---- Core reset / init --------------------------------------------------------------- */

static int core_reset(void)
{
	d2_wr(GRSTCTL, GRSTCTL_CSFTRST);
	if (wait_reg(GRSTCTL, GRSTCTL_CSFTRST, 0, 100000) != 0)
		return HUSB_ETIME;
	if (wait_reg(GRSTCTL, GRSTCTL_AHBIDLE, 1, 100000) != 0)
		return HUSB_ETIME;
	return 0;
}

/*
 * dwc2_hsotg_core_init_disconnected() for device mode, PIO.  The OTG gate
 * and the PHY must already be up.  Leaves the device soft-disconnected.
 */
static int core_init_device(void)
{
	uint32_t usbcfg;
	int rc;

	/* Soft reset with the UTMI+ selection already in place (the stock
	 * dwc2_hs_phy_init resets the core right after writing PHYIF). */
	usbcfg = d2_rd(GUSBCFG);
	usbcfg &= ~(GUSBCFG_ULPI_UTMI_SEL | GUSBCFG_PHYIF16);
	usbcfg |= GUSBCFG_PHYIF16;		/* phy_utmi_width = 16 */
	usbcfg &= ~GUSBCFG_USBTRDTIM_MSK;
	usbcfg |= 9u << 10;			/* reset default, stock value */
	usbcfg &= ~GUSBCFG_TOUTCAL(7);
	usbcfg |= GUSBCFG_TOUTCAL(7);
	usbcfg &= ~(GUSBCFG_HNPCAP | GUSBCFG_SRPCAP);
	usbcfg |= GUSBCFG_FORCEDEVMODE;		/* device-only milestone */
	d2_wr(GUSBCFG, usbcfg);

	rc = core_reset();
	if (rc != 0)
		return rc;

	init_fifos();

	/* Stay disconnected until hontoh_usb_connect(). */
	d2_set(DCTL, DCTL_SFTDISCON);

	/* Device speed high, one packet per (micro)frame for misc EPs. */
	d2_wr(DCFG, DCFG_DEVSPD_HS | DCFG_EPMISCNT(1));

	/* Clear stale OTG + core interrupt state. */
	d2_wr(GOTGINT, 0xFFFFFFFFu);
	d2_wr(GINTSTS, 0xFFFFFFFFu);

	/* Master interrupt mask: everything the ISR wants while connected.
	 * RXFLVL is the OUT data path in PIO mode. */
	d2_wr(GINTMSK, GINTSTS_ERLYSUSP | GINTSTS_SESSREQINT |
		       GINTSTS_GOUTNAKEFF | GINTSTS_GINNAKEFF |
		       GINTSTS_USBRST | GINTSTS_ENUMDONE | GINTSTS_OTGINT |
		       GINTSTS_USBSUSP | GINTSTS_WKUPINT |
		       GINTSTS_OEPINT | GINTSTS_IEPINT | GINTSTS_RXFLVL);

	/* GAHBCFG: global interrupt only (PIO, no DMA); empty-level bits as
	 * the stock dedicated-FIFO PIO setup writes them. */
	d2_wr(GAHBCFG, GAHBCFG_GLBL_INTR_EN | GAHBCFG_NP_TXF_EMP_LVL |
		       GAHBCFG_P_TXF_EMP_LVL);

	/* Endpoint interrupt sources: completion + disable + IN token while
	 * TX FIFO empty (dedicated-FIFO refill), OUT setup + disable. */
	d2_wr(DIEPMSK, DIEPMSK_XFERCOMPLMSK | DIEPMSK_EPDISBLDMSK |
		       DIEPMSK_TIMEOUTMSK | DIEPMSK_INTKNTXFEMPMSK);
	d2_wr(DOEPMSK, DOEPMSK_SETUPMSK | DOEPMSK_EPDISBLDMSK);

	/* EP0 interrupts on both directions. */
	d2_wr(DAINTMSK, (1u << 0) | (1u << (0 + DAINT_OUT_SFT)));

	/* Program-power-done handshake (stock dwc2 / openiboot). */
	d2_set(DCTL, DCTL_PWRONPRGDONE);
	delay_us(10);
	d2_clr(DCTL, DCTL_PWRONPRGDONE);

	/* EP0: IN active, OUT armed to receive the first setup packet. */
	d2_wr(DIEPCTL0, DXEPCTL_USBACTEP);
	ep0_arm_setup();

	/* Clear global NAKs. */
	d2_set(DCTL, DCTL_CGOUTNAK | DCTL_CGNPINNAK);

	return 0;
}

static void ep0_arm_setup(void)
{
	/* DOEPTSIZ0: SUPCNT(1) shares bits [30:29] with MC - the stock
	 * gadget writes MC(1)|PKTCNT(1)|XFERSIZE(8) here. */
	d2_wr(DOEPTSIZ(0), DOEPTSIZ0_SUPCNT(1) | DXEPTSIZ_PKTCNT(1) | 8u);
	d2_wr(DOEPCTL0, DXEPCTL_CNAK | DXEPCTL_EPENA | DXEPCTL_USBACTEP);
	g.ep0_state = EP0_IDLE;
	g.ep0_armed = 0;
}

/* ---- ISR-side data movement --------------------------------------------------------- */

static void in_refill(struct d2_ep *ep)
{
	struct d2_req *r = ep->active;
	struct husb_req *req;
	uint32_t space, remaining, push;

	if (!ep->opened || !r || !r->req)
		return;
	req = r->req;

	remaining = req->length - (ep->buf_off + ep->fifo_loaded);
	if (remaining == 0u || remaining > req->length)
		return;

	if (g.dedicated_fifos && ep->fifo_slot > 0)
		space = (d2_rd(DTXFSTS(ep->index)) & 0xFFFFu) * 4u;
	else
		space = (d2_rd(GNPTXSTS) & 0xFFFFu) * 4u;

	push = remaining;
	if (push > space)
		push = space & ~3u;	/* word granularity */
	if (push == 0u)
		return;

	fifo_push(ep->index, req->buf + ep->buf_off + ep->fifo_loaded, push);
	ep->fifo_loaded += push;
}

static void in_complete(struct d2_ep *ep)
{
	struct d2_req *r = ep->active;
	struct husb_req *req;
	uint32_t left, sent;

	if (!r || !r->req)
		return;
	req = r->req;

	left = DXEPTSIZ_XFERSIZE_GET(d2_rd(DIEPTSIZ(ep->index)));
	sent = (ep->fifo_loaded > left) ? ep->fifo_loaded - left : 0u;

	/* The trailing ZLP just went out: the request is done. */
	if (ep->zlp_armed) {
		ep->zlp_armed = 0;
		ep->active = NULL;
		ep->fifo_loaded = 0;
		req->actual = req->length;
		done_push_isr(r, 0);
		return;
	}

	req->actual = ep->buf_off + sent;

	/* Multi-part continuation (a request larger than the XFERSIZE field
	 * would need it; MSC keeps its chunks below the limit). */
	if (left == 0u && req->actual < req->length) {
		ep_start_req(ep, r);
		return;
	}

	/* All data gone out: arm the required trailing ZLP, complete on the
	 * next completion interrupt. */
	if (left == 0u && ep->zlp_needed) {
		ep->zlp_needed = 0;
		ep->zlp_armed = 1;
		ep->fifo_loaded = 0;
		d2_wr(DIEPTSIZ(ep->index), DXEPTSIZ_PKTCNT(1) | 0u);
		d2_set(DIEPCTL(ep->index),
		       DXEPCTL_EPENA | DXEPCTL_USBACTEP | DXEPCTL_CNAK);
		return;
	}

	ep->active = NULL;
	ep->fifo_loaded = 0;
	if (req->actual > req->length)
		req->actual = req->length;
	done_push_isr(r, 0);
}

/* EP0 IN stage finished a programmed chunk. */
static void ep0_in_done(void)
{
	uint32_t left = DXEPTSIZ_XFERSIZE_GET(d2_rd(DIEPTSIZ0));

	switch (g.ep0_state) {
	case EP0_DATA_IN:
		g.ctrl_in_pos += g.ctrl_in_chunk - left;
		if (g.ctrl_in_pos < g.ctrl_in_len) {
			ep0_program_in(g.ctrl_in_len - g.ctrl_in_pos);
		} else {
			/* Data stage complete: status stage is an OUT ZLP. */
			g.ep0_state = EP0_STATUS_OUT;
			d2_wr(DOEPTSIZ(0), DXEPTSIZ_PKTCNT(1) | 0u);
			d2_wr(DOEPCTL0, DXEPCTL_CNAK | DXEPCTL_EPENA |
					 DXEPCTL_USBACTEP);
			g.ep0_armed = 1;
		}
		break;
	case EP0_STATUS_IN:
		/* Zero-length status packet sent: control transfer over. */
		g.ep0_state = EP0_IDLE;
		ep0_arm_setup();
		if (g.test_mode_pending) {
			uint32_t dctl = d2_rd(DCTL);

			dctl &= ~DCTL_TSTCTL_MSK;
			dctl |= (uint32_t)g.test_mode_pending << DCTL_TSTCTL_SFT;
			d2_wr(DCTL, dctl);
			g.test_mode_pending = 0;
		}
		break;
	default:
		/* Aborted by a new setup / reset: nothing to do. */
		break;
	}
}

static void out_rx_data(uint32_t epnum, uint32_t bcnt)
{
	struct d2_ep *ep = &g.eps_out[epnum];

	if (epnum == 0u) {
		if (g.ep0_state == EP0_DATA_OUT &&
		    g.ctrl_out_pos + bcnt <= g.ctrl_out_len &&
		    g.ctrl_out_pos + bcnt <= D2_CTRL_OUT_BUF) {
			fifo_pull(0, g.ctrl_out_buf + g.ctrl_out_pos, bcnt);
			g.ctrl_out_pos += bcnt;
		} else {
			fifo_drain(0, bcnt);
		}
		return;
	}

	if (ep->active && ep->active->req &&
	    ep->active->req->actual + bcnt <= ep->active->req->length) {
		fifo_pull(epnum, ep->active->req->buf + ep->active->req->actual,
			  bcnt);
		ep->active->req->actual += bcnt;
	} else {
		fifo_drain(epnum, bcnt);
	}
}

static void out_done(uint32_t epnum)
{
	struct d2_ep *ep = &g.eps_out[epnum];

	if (epnum == 0u) {
		switch (g.ep0_state) {
		case EP0_SETUP:
			/* 8-byte setup packet fully received. */
			g.setup_pending = 1;
			g.evented = 1;
			break;
		case EP0_DATA_OUT:
			if (g.ctrl_out_pos < g.ctrl_out_len) {
				/* Re-arm for the rest (never needed for the
				 * current classes; kept for safety). */
				uint32_t rem = g.ctrl_out_len - g.ctrl_out_pos;

				if (rem > D2_EP0_MPS)
					rem = D2_EP0_MPS;
				d2_wr(DOEPTSIZ(0), DXEPTSIZ_PKTCNT(1) | rem);
				d2_wr(DOEPCTL0, DXEPCTL_CNAK | DXEPCTL_EPENA |
						 DXEPCTL_USBACTEP);
			} else {
				/* Data stage done: status IN ZLP; the class
				 * callback runs from the task. */
				g.ep0_state = EP0_STATUS_IN;
				d2_wr(DIEPTSIZ0, DXEPTSIZ_PKTCNT(1) | 0u);
				d2_wr(DIEPCTL0, DXEPCTL_CNAK | DXEPCTL_EPENA |
						 DXEPCTL_USBACTEP);
				g.ep0_armed = 1;
				x1600_irq_disable(X1600_IRQ_OTG);
				g.bus_flags |= D2_BUS_CTRL_OUT;
				x1600_irq_enable(X1600_IRQ_OTG);
				g.evented = 1;
			}
			break;
		case EP0_STATUS_OUT:
			/* Host ACKed our data stage: transfer complete. */
			g.ep0_state = EP0_IDLE;
			ep0_arm_setup();
			break;
		default:
			break;
		}
		return;
	}

	if (ep->active && ep->active->req) {
		struct d2_req *r = ep->active;

		ep->active = NULL;
		done_push_isr(r, 0);
	}
}

/* GRXSTSP drain: the OUT data path in PIO mode. */
static void rx_drain(void)
{
	uint32_t n;

	for (n = 0; n < 24u; n++) {
		uint32_t grxstsp, pktsts, epnum, bcnt;

		if (!(d2_rd(GINTSTS) & GINTSTS_RXFLVL)) {
			if (g.rx_masked) {
				/* fully drained: re-enable the source */
				d2_set(GINTMSK, GINTSTS_RXFLVL);
				g.rx_masked = 0;
			}
			return;
		}

		grxstsp = d2_rd(GRXSTSP);
		epnum = grxstsp & GRXSTS_EPNUM_MSK;
		bcnt = (grxstsp & GRXSTS_BYTECNT_MSK) >> 4;
		pktsts = (grxstsp & GRXSTS_PKTSTS_MSK) >> 17;

		switch (pktsts) {
		case GRXSTS_PKTSTS_OUTRX:
			out_rx_data(epnum, bcnt);
			break;
		case GRXSTS_PKTSTS_OUTDONE:
			out_done(epnum);
			break;
		case GRXSTS_PKTSTS_SETUPRX:
			fifo_pull(0, (uint8_t *)&g.setup, 8);
			break;
		case GRXSTS_PKTSTS_SETUPDONE:
			g.ep0_state = EP0_SETUP;
			g.ep0_armed = 0;
			break;
		case GRXSTS_PKTSTS_GLOBALOUTNAK:
		case GRXSTS_PKTSTS_DATATOGGLEERR:
			break;
		default:
			/* Unknown entry type: stop rather than spin. */
			return;
		}
	}

	/* Still not empty after the budget: defer to the task so the trap
	 * handler cannot livelock on the level RXFLVL flag. */
	if (d2_rd(GINTSTS) & GINTSTS_RXFLVL) {
		d2_clr(GINTMSK, GINTSTS_RXFLVL);
		g.rx_masked = 1;
		g.evented = 1;
	}
}

static void in_epint(struct d2_ep *ep)
{
	uint32_t ints = d2_rd(DIEPINT(ep->index));

	d2_wr(DIEPINT(ep->index), ints);	/* W1C */

	if (ints & DXEPINT_XFERCOMPL) {
		if (ep->index == 0u)
			ep0_in_done();
		else
			in_complete(ep);
	}
	if ((ints & DXEPINT_TIMEOUT) && ep->active) {
		struct d2_req *r = ep->active;

		ep->active = NULL;
		ep->fifo_loaded = 0;
		done_push_isr(r, HUSB_ETIME);
	}
	if (ints & DXEPINT_INTKNTXFEMP)
		in_refill(ep);
	if (ints & DXEPINT_EPDISBLD) {
		if (ep->fifo_slot > 0)
			flush_txfifo_async((uint32_t)ep->fifo_slot);
		if (ep->index == 0u)
			ep0_arm_setup();
	}
}

static void out_epint(struct d2_ep *ep)
{
	uint32_t ints = d2_rd(DOEPINT(ep->index));

	d2_wr(DOEPINT(ep->index), ints);	/* W1C */

	/* In PIO mode the OUT data path is the RX FIFO (SETUP entries);
	 * DOEPINT.SETUP is only meaningful in DMA mode. */
	if (ints & DXEPINT_EPDISBLD) {
		if (d2_rd(DCTL) & DCTL_GOUTNAKSTS)
			d2_set(DCTL, DCTL_CGOUTNAK);
		if (ep->index == 0u)
			ep0_arm_setup();
	}
}

static void handle_ep_interrupts(void)
{
	uint32_t daint = d2_rd(DAINT) & d2_rd(DAINTMSK);
	uint32_t i;

	for (i = 0; i < D2_MAX_EPS; i++) {
		if (daint & (1u << i))
			in_epint(&g.eps_in[i]);
		if (daint & (1u << (i + DAINT_OUT_SFT)))
			out_epint(&g.eps_out[i]);
	}
}

/* ---- The IRQ handler (INTC IRQ 1; runs at EXL = 1) ---------------------------------- */

static void usb_dwc2_isr(void *arg)
{
	(void)arg;
	int budget = 8;

	while (budget-- > 0) {
		uint32_t gintsts = d2_rd(GINTSTS) & d2_rd(GINTMSK);
		uint32_t oneshot;

		if (!gintsts)
			break;

		/* One-shot, clear-on-write core events. */
		oneshot = gintsts & (GINTSTS_USBRST | GINTSTS_ENUMDONE |
				     GINTSTS_OTGINT | GINTSTS_USBSUSP |
				     GINTSTS_ERLYSUSP | GINTSTS_WKUPINT |
				     GINTSTS_SESSREQINT | GINTSTS_GOUTNAKEFF |
				     GINTSTS_GINNAKEFF);
		if (oneshot)
			d2_wr(GINTSTS, oneshot);

		if (oneshot & GINTSTS_USBRST) {
			/* Bus reset: address 0, config gone, EP0 fresh. */
			uint32_t i;

			g.address = 0;
			g.remote_wakeup = 0;
			d2_clr(DCFG, DCFG_DEVADDR_MSK);
			g.state = HUSB_STATE_DEFAULT;
			g.speed = HUSB_SPEED_UNKNOWN;
			g.ep0_state = EP0_IDLE;
			for (i = 1; i < D2_MAX_EPS; i++) {
				kill_ep_reqs(&g.eps_in[i], HUSB_ESHUTDOWN);
				kill_ep_reqs(&g.eps_out[i], HUSB_ESHUTDOWN);
			}
			ep0_arm_setup();
			x1600_irq_disable(X1600_IRQ_OTG);
			g.bus_flags |= D2_BUS_RESET;
			x1600_irq_enable(X1600_IRQ_OTG);
			g.evented = 1;
		}
		if (oneshot & GINTSTS_ENUMDONE) {
			uint32_t spd = (d2_rd(DSTS) & DSTS_ENUMSPD_MSK) >>
				       DSTS_ENUMSPD_SFT;

			if (spd == DSTS_ENUMSPD_FS || spd == DSTS_ENUMSPD_FS48)
				g.speed = HUSB_SPEED_FULL;
			else if (spd == DSTS_ENUMSPD_HS)
				g.speed = HUSB_SPEED_HIGH;
			else
				g.speed = HUSB_SPEED_UNKNOWN;
			if (g.state == HUSB_STATE_CONNECTED)
				g.state = HUSB_STATE_DEFAULT;
			ep0_arm_setup();
			x1600_irq_disable(X1600_IRQ_OTG);
			g.bus_flags |= D2_BUS_ENUMDONE;
			x1600_irq_enable(X1600_IRQ_OTG);
			g.evented = 1;
		}
		if (oneshot & GINTSTS_USBSUSP) {
			if (g.state == HUSB_STATE_CONFIGURED)
				g.state = HUSB_STATE_SUSPENDED;
			x1600_irq_disable(X1600_IRQ_OTG);
			g.bus_flags |= D2_BUS_SUSPEND;
			x1600_irq_enable(X1600_IRQ_OTG);
			g.evented = 1;
		}
		if (oneshot & (GINTSTS_WKUPINT)) {
			if (g.state == HUSB_STATE_SUSPENDED)
				g.state = HUSB_STATE_CONFIGURED;
			x1600_irq_disable(X1600_IRQ_OTG);
			g.bus_flags |= D2_BUS_RESUME;
			x1600_irq_enable(X1600_IRQ_OTG);
			g.evented = 1;
		}
		if (oneshot & GINTSTS_SESSREQINT) {
			/* Session end (VBUS drop) is the one disconnect the
			 * device side can actually observe. */
			if (!(d2_rd(GOTGCTL) & GOTGCTL_BSESVLD)) {
				x1600_irq_disable(X1600_IRQ_OTG);
				g.bus_flags |= D2_BUS_DISCONNECT;
				x1600_irq_enable(X1600_IRQ_OTG);
				g.evented = 1;
			}
		}
		if (oneshot & GINTSTS_GOUTNAKEFF)
			d2_set(DCTL, DCTL_CGOUTNAK);
		if (oneshot & GINTSTS_GINNAKEFF)
			d2_set(DCTL, DCTL_CGNPINNAK);
		if (oneshot & GINTSTS_OTGINT)
			d2_wr(GOTGINT, 0xFFFFFFFFu);

		if (gintsts & GINTSTS_RXFLVL)
			rx_drain();

		if (gintsts & (GINTSTS_OEPINT | GINTSTS_IEPINT))
			handle_ep_interrupts();
	}

	if (g.evented && g.evt > 0)
		tk_set_flg(g.evt, D2_EVT_WORK);
}

/* ---- Request start (task context; also called from the ISR for continuation) ------ */

static void ep_start_req(struct d2_ep *ep, struct d2_req *r)
{
	struct husb_req *req = r->req;
	uint32_t mps = ep->maxpacket;
	uint32_t ctrl_off = ep->dir_in ? DIEPCTL(ep->index) : DOEPCTL(ep->index);
	uint32_t siz_off = ep->dir_in ? DIEPTSIZ(ep->index) : DOEPTSIZ(ep->index);
	uint32_t length, packets;

	if (!req)
		return;

	length = req->length - req->actual;
	packets = (length + mps - 1u) / mps;
	if (packets == 0u)
		packets = 1;

	ep->buf_off = req->actual;
	ep->fifo_loaded = 0;
	ep->zlp_needed = (ep->dir_in && req->zero && req->length != 0u &&
			  (req->length % mps) == 0u) ? 1u : 0u;
	ep->zlp_armed = 0;

	d2_wr(siz_off, DXEPTSIZ_PKTCNT(packets) | length);

	if (ep->dir_in)
		in_refill(ep);

	d2_set(ctrl_off, DXEPCTL_EPENA | DXEPCTL_USBACTEP | DXEPCTL_CNAK);
}

/* ---- EP0 IN programming (task context) --------------------------------------------- */

/* Program (the next chunk of) the EP0 IN data stage. len = bytes to send. */
static void ep0_program_in(uint32_t len)
{
	uint32_t pos = g.ctrl_in_pos;
	uint32_t avail = g.ctrl_in_len - pos;
	uint32_t packets, space;

	if (len > avail)
		len = avail;
	if (len > D2_EP0_MPS * 3u)
		len = D2_EP0_MPS * 3u;	/* EP0 XFERSIZE is 7 bits; 3 packets */

	packets = (len + D2_EP0_MPS - 1u) / D2_EP0_MPS;
	if (packets == 0u)
		packets = 1;

	/* The EP0 IN FIFO is the non-periodic TX FIFO (0x200 words); control
	 * replies never exceed 192 bytes, so the space check cannot fail in
	 * practice - but stay defensive. */
	space = (d2_rd(GNPTXSTS) & 0xFFFFu) * 4u;
	if (space < len) {
		ep0_stall_now();
		return;
	}

	g.ctrl_in_chunk = len;
	d2_wr(DIEPTSIZ0, DXEPTSIZ_PKTCNT(packets) | len);
	fifo_push(0, g.ctrl_in_buf + pos, len);
	d2_wr(DIEPCTL0, DXEPCTL_CNAK | DXEPCTL_EPENA | DXEPCTL_USBACTEP);
	g.ep0_armed = 1;
}

/* ---- EP0 control helpers (task context) --------------------------------------------- */

static void ep0_stall_now(void)
{
	d2_set(DIEPCTL0, DXEPCTL_STALL | DXEPCTL_CNAK);
	d2_set(DOEPCTL0, DXEPCTL_STALL | DXEPCTL_CNAK);
	ep0_arm_setup();
}

static int ep0_reply(const void *data, uint16_t len)
{
	uint32_t n = g.setup.wLength;

	if (len < n)
		n = len;
	if (n > D2_EP0_BUF)
		n = D2_EP0_BUF;

	if (n)
		memcpy(g.ctrl_in_buf, data, n);
	g.ctrl_in_len = n;
	g.ctrl_in_pos = 0;

	if (n == 0u) {
		/* Zero-length reply = status IN ZLP. */
		g.ep0_state = EP0_STATUS_IN;
		g.ctrl_in_chunk = 0;
		d2_wr(DIEPTSIZ0, DXEPTSIZ_PKTCNT(1) | 0u);
		d2_wr(DIEPCTL0, DXEPCTL_CNAK | DXEPCTL_EPENA |
				 DXEPCTL_USBACTEP);
		g.ep0_armed = 1;
		return 0;
	}

	g.ep0_state = EP0_DATA_IN;
	ep0_program_in(n);
	return 0;
}

static int ep0_accept_out(void)
{
	uint32_t len = g.setup.wLength;

	if (len > D2_CTRL_OUT_BUF)
		return HUSB_EINVAL;

	g.ctrl_out_len = len;
	g.ctrl_out_pos = 0;
	g.ep0_state = EP0_DATA_OUT;
	d2_wr(DOEPTSIZ(0), DXEPTSIZ_PKTCNT(1) | (len ? len : D2_EP0_MPS));
	d2_wr(DOEPCTL0, DXEPCTL_CNAK | DXEPCTL_EPENA | DXEPCTL_USBACTEP);
	g.ep0_armed = 1;
	return 0;
}

static int ep_set_halt_state(struct d2_ep *ep, int stall)
{
	uint32_t off = ep->dir_in ? DIEPCTL(ep->index) : DOEPCTL(ep->index);
	uint32_t ctrl = d2_rd(off);

	if (stall) {
		ctrl |= DXEPCTL_STALL;
		/* Killing the active request keeps the class state clean. */
		kill_ep_reqs(ep, HUSB_ECONNRESET);
	} else {
		ctrl &= ~DXEPCTL_STALL;
		if (ep->index != 0u)
			ctrl |= DXEPCTL_SETD0PID;	/* toggle reset */
	}
	d2_wr(off, ctrl);
	ep->halted = stall ? 1u : 0u;

	if (g.cls && g.cls->halt_changed) {
		uint8_t addr = ep->dir_in
			       ? HUSB_EPADDR(ep->index, HUSB_DIR_IN)
			       : HUSB_EPADDR(ep->index, HUSB_DIR_OUT);

		g.cls->halt_changed(addr, stall);
	}
	return 0;
}

static void process_setup(void)
{
	const struct husb_setup *s = &g.setup;
	uint16_t wValue = s->wValue;
	uint16_t wIndex = s->wIndex;
	uint8_t std = (s->bmRequestType & 0x60u) == 0u;	/* USB_TYPE_STANDARD */
	int ret = 0;

	/* Direction / stage classification (dwc2_hsotg_process_control). */
	if (s->wLength == 0u)
		g.ep0_state = EP0_STATUS_IN;
	else if (s->bmRequestType & HUSB_DIR_IN)
		g.ep0_state = EP0_DATA_IN;
	else
		g.ep0_state = EP0_DATA_OUT;
	g.ep0_armed = 0;

	if (std) {
		switch (s->bRequest) {
		case HUSB_REQ_SET_ADDRESS:
			g.address = (uint8_t)(wValue & 0x7Fu);
			d2_clr(DCFG, DCFG_DEVADDR_MSK);
			d2_set(DCFG, (uint32_t)g.address << DCFG_DEVADDR_SFT);
			g.state = HUSB_STATE_ADDRESSED;
			(void)ep0_reply(NULL, 0);
			return;
		case HUSB_REQ_GET_STATUS: {
			static const uint8_t dev_status[2] = { 0x00, 0x00 };
			uint8_t ep_status[2] = { 0x00, 0x00 };

			if (s->bmRequestType & 0x1Fu) {	/* endpoint */
				uint32_t idx = wIndex & 0xFu;
				struct d2_ep *ep =
					(wIndex & 0x80u) ? &g.eps_in[idx]
							 : &g.eps_out[idx];

				if (idx >= g.num_dev_eps || !ep->opened) {
					ep0_stall_now();
					return;
				}
				ep_status[0] = ep->halted ? 0x01u : 0x00u;
				(void)ep0_reply(ep_status, 2);
			} else {
				(void)ep0_reply(dev_status, 2);
			}
			return;
		}
		case HUSB_REQ_SET_FEATURE:
			if (wValue == HUSB_FEAT_DEVICE_REMOTE_WAKEUP) {
				g.remote_wakeup = 1;
				(void)ep0_reply(NULL, 0);
				return;
			}
			if (wValue == HUSB_FEAT_TEST_MODE &&
			    (wIndex & 0xFFu) == 0u) {
				g.test_mode_pending = (uint8_t)(wValue >> 8);
				(void)ep0_reply(NULL, 0);
				return;
			}
			if (wValue == HUSB_FEAT_ENDPOINT_HALT) {
				uint32_t idx = wIndex & 0xFu;
				struct d2_ep *ep =
					(wIndex & 0x80u) ? &g.eps_in[idx]
							 : &g.eps_out[idx];

				if (idx == 0u || idx >= g.num_dev_eps ||
				    !ep->opened) {
					ep0_stall_now();
					return;
				}
				(void)ep_set_halt_state(ep, 1);
				(void)ep0_reply(NULL, 0);
				return;
			}
			ret = HUSB_EINVAL;
			break;
		case HUSB_REQ_CLEAR_FEATURE:
			if (wValue == HUSB_FEAT_ENDPOINT_HALT) {
				uint32_t idx = wIndex & 0xFu;
				struct d2_ep *ep =
					(wIndex & 0x80u) ? &g.eps_in[idx]
							 : &g.eps_out[idx];

				if (idx == 0u || idx >= g.num_dev_eps ||
				    !ep->opened) {
					ep0_stall_now();
					return;
				}
				(void)ep_set_halt_state(ep, 0);
				(void)ep0_reply(NULL, 0);
				return;
			}
			if (wValue == HUSB_FEAT_DEVICE_REMOTE_WAKEUP) {
				g.remote_wakeup = 0;
				(void)ep0_reply(NULL, 0);
				return;
			}
			ret = HUSB_EINVAL;
			break;
		default:
			break;
		}
	}

	/* Everything else belongs to the class. */
	if (ret == 0 && g.cls && g.cls->setup)
		ret = g.cls->setup(s);

	if (ret < 0) {
		ep0_stall_now();
		return;
	}

	/* Forgive classes that handled a request without queueing the
	 * obvious reply themselves. */
	if (!g.ep0_armed) {
		if (g.ep0_state == EP0_STATUS_IN && g.setup.wLength == 0u) {
			(void)ep0_reply(NULL, 0);
		} else if (g.ep0_state == EP0_DATA_OUT) {
			if (ep0_accept_out() != 0)
				ep0_stall_now();
		} else {
			ep0_stall_now();
		}
	}
}

static void run_class_callbacks(void)
{
	uint32_t flags;

	x1600_irq_disable(X1600_IRQ_OTG);
	flags = g.bus_flags;
	g.bus_flags = 0;
	x1600_irq_enable(X1600_IRQ_OTG);

	if (!g.cls)
		return;

	if (flags & D2_BUS_RESET && g.cls->reset)
		g.cls->reset();
	if (flags & D2_BUS_ENUMDONE && g.cls->speed_changed)
		g.cls->speed_changed(g.speed);
	if (flags & D2_BUS_SUSPEND && g.cls->suspend)
		g.cls->suspend();
	if (flags & D2_BUS_RESUME && g.cls->resume)
		g.cls->resume();
	if (flags & D2_BUS_CTRL_OUT && g.cls->control_out &&
	    g.ctrl_out_pos >= g.ctrl_out_len)
		g.cls->control_out(&g.setup, g.ctrl_out_buf,
				   (uint16_t)g.ctrl_out_pos);
	if (flags & D2_BUS_DISCONNECT && g.cls->disconnect)
		g.cls->disconnect();
}

/* ---- The task-side event pump --------------------------------------------------------- */

static void usb_work(void)
{
	int loops = 32;

	while (loops-- > 0) {
		struct d2_done_entry work[D2_DONE_RING];
		uint8_t n = 0, i;
		int have_setup, more;

		/* Snapshot everything the ISR left, under the IRQ mask. */
		x1600_irq_disable(X1600_IRQ_OTG);
		while (g.done_tail != g.done_head && n < D2_DONE_RING) {
			work[n++] = g.done_ring[g.done_tail];
			g.done_tail = (uint8_t)((g.done_tail + 1u) %
						D2_DONE_RING);
		}
		have_setup = g.setup_pending;
		g.setup_pending = 0;
		x1600_irq_enable(X1600_IRQ_OTG);

		if (have_setup)
			process_setup();

		for (i = 0; i < n; i++) {
			struct d2_req *r = work[i].r;
			struct husb_req *req = r ? r->req : NULL;

			if (req) {
				req->status = work[i].status;
				if (req->done)
					req->done(req->ctx, work[i].status);
			}
			req_put(r);
		}

		run_class_callbacks();

		/* Deferred RX drain (the ISR masked RXFLVL). */
		if (g.rx_masked) {
			x1600_irq_disable(X1600_IRQ_OTG);
			rx_drain();
			x1600_irq_enable(X1600_IRQ_OTG);
		}

		x1600_irq_disable(X1600_IRQ_OTG);
		more = (g.done_tail != g.done_head) || g.setup_pending ||
		       g.bus_flags || g.rx_masked;
		x1600_irq_enable(X1600_IRQ_OTG);
		if (!more)
			break;
	}

	g.evented = 0;
}

void hontoh_usb_poll(void)
{
	if (!g.init)
		return;
	usb_work();
}

/* ---- Built-in USB task ------------------------------------------------------------------ */

static void usb_task_entry(VP_INT exinf)
{
	(void)exinf;
	for (;;) {
		UINT p;

		/* Wake on the IRQ flag, or self-poll every 100 ms so one
		 * lost interrupt cannot strand a completion forever. */
		if (g.evt > 0)
			(void)tk_wai_flg(g.evt, D2_EVT_WORK, TWF_ORW | TWF_CLR,
					 &p, 100);
		else
			tk_dly_tsk(100);
		hontoh_usb_poll();
	}
}

/* ---- Public API: lifecycle ---------------------------------------------------------------- */

static int probe_hw(void)
{
	uint32_t hwcfg2 = d2_rd(GHWCFG2);
	uint32_t hwcfg3 = d2_rd(GHWCFG3);
	uint32_t hwcfg4 = d2_rd(GHWCFG4);

	g.snpsid = d2_rd(GSNPSID);
	g.num_dev_eps = ((hwcfg2 & GHWCFG2_NUM_DEV_EP_MSK) >>
			 GHWCFG2_NUM_DEV_EP_SFT) + 1u;
	g.num_in_eps = (hwcfg4 & GHWCFG4_NUM_IN_EPS_MSK) >>
		       GHWCFG4_NUM_IN_EPS_SFT;
	g.dfifo_words = (hwcfg3 & GHWCFG3_DFIFO_DEPTH_MSK) >> 16;
	g.dedicated_fifos = (hwcfg4 & GHWCFG4_DED_FIFO_EN) ? 1 : 0;

	if (g.snpsid == 0u || g.snpsid == 0xFFFFFFFFu) {
		logc("usb: no DWC2 core at 0x13500000 (GSNPSID=");
		logx(g.snpsid);
		logc(")\n");
		return HUSB_ENODEV;
	}

	logc("usb: dwc2 snpsid=");
	logx(g.snpsid);
	logc(" dev_eps=");
	logx(g.num_dev_eps);
	logc(" in_eps=");
	logx(g.num_in_eps);
	logc(" dfifo=");
	logx(g.dfifo_words);
	logc(" ded_fifo=");
	logx((uint32_t)g.dedicated_fifos);
	logc("\n");
	return 0;
}

int hontoh_usb_init(void)
{
	int rc;
	uint32_t i;

	if (g.init)
		return 0;

	/* Controller AHB clock (u-boot otg_phy_init: CLKGR0 bit 3). */
	x1600_cpm_enable_gate(X1600_GATE_OTG);

	rc = x1600_usb_phy_init();
	if (rc != 0)
		return rc;

	rc = probe_hw();
	if (rc != 0)
		return rc;

	for (i = 0; i < D2_MAX_EPS; i++) {
		g.eps_in[i].index = (uint8_t)i;
		g.eps_in[i].dir_in = 1;
		g.eps_in[i].fifo_slot = -1;
		g.eps_out[i].index = (uint8_t)i;
		g.eps_out[i].dir_in = 0;
		g.eps_out[i].fifo_slot = -1;
	}

	for (i = 0; i < D2_REQ_POOL; i++) {
		g.req_pool[i].in_pool = 1;
		req_put(&g.req_pool[i]);
	}

	rc = core_init_device();
	if (rc != 0) {
		logc("usb: core init failed\n");
		return rc;
	}

	/* INTC IRQ 1; stays masked until hontoh_usb_connect(). */
	rc = x1600_irq_register(X1600_IRQ_OTG, usb_dwc2_isr, NULL);
	if (rc != 0)
		return rc;

	g.init = 1;
	g.state = HUSB_STATE_DISCONNECTED;
	g.speed = HUSB_SPEED_UNKNOWN;
	g.address = 0;

	logc("usb: dwc2 gadget core initialised (soft-disconnected)\n");
	return 0;
}

static int usb_start_task(void)
{
	T_CTSK ct;
	T_CFLG cf;

	if (g.task_created || !tron_kernel_ready())
		return 0;

	memset(&cf, 0, sizeof(cf));
	cf.flgatr = TA_WMUL;
	cf.iflgptn = 0;
	g.evt = tk_cre_flg(&cf);

	memset(&ct, 0, sizeof(ct));
	ct.tskatr = TA_HLNG;
	ct.task = usb_task_entry;
	ct.itskpri = 25;
	ct.stksz = 8192;
	ct.name = "usb";
	g.task = tk_cre_tsk(&ct);
	if (g.task > 0) {
		tk_sta_tsk(g.task, 0);
		g.task_created = 1;
	}
	return 0;
}

int hontoh_usb_connect(void)
{
	if (!g.init)
		return HUSB_ENODEV;

	d2_set(GINTSTS, 0xFFFFFFFFu);		/* drop stale events */
	x1600_irq_enable(X1600_IRQ_OTG);
	d2_clr(DCTL, DCTL_SFTDISCON);		/* pull-up on D+ */
	g.connected = 1;
	g.state = HUSB_STATE_CONNECTED;

	/* Built-in event pump task (only when the kernel is running; a
	 * caller without the kernel drives hontoh_usb_poll() itself). */
	(void)usb_start_task();
	return 0;
}

int hontoh_usb_disconnect(void)
{
	if (!g.init)
		return HUSB_ENODEV;

	d2_set(DCTL, DCTL_SFTDISCON);
	g.connected = 0;
	g.state = HUSB_STATE_DISCONNECTED;
	return 0;
}

int hontoh_usb_register_class(const struct hontoh_usb_class *cls)
{
	if (g.state >= HUSB_STATE_DEFAULT)
		hontoh_usb_disconnect();
	g.cls = cls;
	return 0;
}

int hontoh_usb_shutdown(void)
{
	if (!g.init)
		return 0;

	x1600_irq_disable(X1600_IRQ_OTG);
	d2_set(DCTL, DCTL_SFTDISCON);
	d2_wr(GINTMSK, 0);
	g.connected = 0;
	g.init = 0;
	g.state = HUSB_STATE_DOWN;
	x1600_irq_enable(X1600_IRQ_OTG);
	x1600_usb_phy_shutdown();
	return 0;
}

/* ---- Public API: endpoints -------------------------------------------------------------------- */

struct husb_ep *hontoh_usb_ep_open(uint8_t epaddr, uint8_t type,
				   uint16_t maxpacket)
{
	uint32_t idx = epaddr & 0x0Fu;
	int dir_in = (epaddr & HUSB_DIR_IN) ? 1 : 0;
	struct d2_ep *ep;
	uint32_t off, ctrl;

	if (!g.init || idx == 0u || idx >= D2_MAX_EPS)
		return NULL;
	if (type != HUSB_XFER_BULK && type != HUSB_XFER_INT)
		return NULL;
	if (maxpacket == 0u || maxpacket > 1024u)
		return NULL;

	ep = dir_in ? &g.eps_in[idx] : &g.eps_out[idx];
	if (ep->opened)
		return NULL;

	/* Full-speed hosts only ever move 64-byte bulk/interrupt packets. */
	if (g.speed == HUSB_SPEED_FULL && maxpacket > 64u)
		maxpacket = 64u;

	x1600_irq_disable(X1600_IRQ_OTG);

	if (dir_in && g.dedicated_fifos) {
		uint32_t slot, best = 0, best_bytes = 0;
		uint32_t pass, need2 = maxpacket * 2u;

		/* Smallest free FIFO that fits two packets; fall back to
		 * one packet (dwc2_hsotg_ep_enable FIFO search). */
		for (pass = 0; pass < 2u && best == 0u; pass++) {
			uint32_t need = (pass == 0u) ? need2 : maxpacket;

			for (slot = 1; slot <= D2_TX_FIFO_SLOTS; slot++) {
				uint32_t sz = d2_rd(DPTXFSIZN(slot)) >>
					      FIFOSIZE_DEPTH_SFT;
				uint32_t bytes = sz * 4u;

				if (g.fifo_map & (1u << slot))
					continue;
				if (bytes < need)
					continue;
				if (best == 0u || bytes < best_bytes) {
					best = slot;
					best_bytes = bytes;
				}
			}
		}
		if (best == 0u) {
			x1600_irq_enable(X1600_IRQ_OTG);
			return NULL;	/* no FIFO fits */
		}
		g.fifo_map |= 1u << best;
		ep->fifo_slot = (int8_t)best;
		ep->fifo_bytes = best_bytes;
	}

	x1600_irq_enable(X1600_IRQ_OTG);

	off = dir_in ? DIEPCTL(idx) : DOEPCTL(idx);
	ctrl = d2_rd(off);
	ctrl &= ~DXEPCTL_EPTYPE_MSK;
	ctrl &= ~DXEPCTL_MPS_MSK;
	ctrl |= (uint32_t)maxpacket;
	ctrl |= (type == HUSB_XFER_BULK) ? DXEPCTL_EPTYPE_BULK
					 : DXEPCTL_EPTYPE_INT;
	if (dir_in && ep->fifo_slot > 0)
		ctrl |= (uint32_t)ep->fifo_slot << DXEPCTL_TXFNUM_SFT;
	ctrl |= DXEPCTL_USBACTEP | DXEPCTL_SNAK | DXEPCTL_SETD0PID;
	d2_wr(off, ctrl);

	/* Per-endpoint interrupt mask. */
	d2_set(DAINTMSK, 1u << (idx + (dir_in ? 0u : DAINT_OUT_SFT)));

	ep->opened = 1;
	ep->type = type;
	ep->maxpacket = maxpacket;
	ep->halted = 0;
	ep->active = NULL;
	ep->pending = NULL;
	ep->buf_off = 0;
	ep->fifo_loaded = 0;
	ep->zlp_needed = 0;
	ep->zlp_armed = 0;
	return (struct husb_ep *)ep;
}

int hontoh_usb_ep_close(struct husb_ep *hep)
{
	struct d2_ep *ep = (struct d2_ep *)hep;
	uint32_t off;

	if (!g.init || !ep || !ep->opened)
		return HUSB_EINVAL;

	x1600_irq_disable(X1600_IRQ_OTG);
	kill_ep_reqs(ep, HUSB_ESHUTDOWN);
	x1600_irq_enable(X1600_IRQ_OTG);

	off = ep->dir_in ? DIEPCTL(ep->index) : DOEPCTL(ep->index);
	d2_clr(off, DXEPCTL_EPENA | DXEPCTL_USBACTEP);
	d2_set(off, DXEPCTL_SNAK);
	if (ep->dir_in && ep->fifo_slot > 0)
		flush_txfifo((uint32_t)ep->fifo_slot);

	d2_clr(DAINTMSK, 1u << (ep->index + (ep->dir_in ? 0u : DAINT_OUT_SFT)));

	x1600_irq_disable(X1600_IRQ_OTG);
	if (ep->fifo_slot > 0)
		g.fifo_map &= ~(1u << (uint32_t)ep->fifo_slot);
	ep->fifo_slot = -1;
	ep->fifo_bytes = 0;
	ep->opened = 0;
	x1600_irq_enable(X1600_IRQ_OTG);
	return 0;
}

int hontoh_usb_ep_queue(struct husb_ep *hep, struct husb_req *req)
{
	struct d2_ep *ep = (struct d2_ep *)hep;
	struct d2_req *r;

	if (!g.init || !ep || !ep->opened || !req ||
	    (!req->buf && req->length != 0u))
		return HUSB_EINVAL;

	r = req_get();
	if (!r)
		return HUSB_EBUSY;
	r->ep = ep;
	r->req = req;
	req->actual = 0;
	req->status = -1;		/* "in progress" sentinel */

	x1600_irq_disable(X1600_IRQ_OTG);
	if (!ep->active) {
		ep->active = r;
		x1600_irq_enable(X1600_IRQ_OTG);
		ep_start_req(ep, r);
	} else if (!ep->pending) {
		ep->pending = r;
		x1600_irq_enable(X1600_IRQ_OTG);
	} else {
		x1600_irq_enable(X1600_IRQ_OTG);
		req_put(r);
		return HUSB_EBUSY;
	}
	return 0;
}

int hontoh_usb_ep_stall(struct husb_ep *hep, int stall)
{
	struct d2_ep *ep = (struct d2_ep *)hep;

	if (!g.init || !ep || !ep->opened || ep->index == 0u)
		return HUSB_EINVAL;
	x1600_irq_disable(X1600_IRQ_OTG);
	(void)ep_set_halt_state(ep, stall);
	x1600_irq_enable(X1600_IRQ_OTG);
	return 0;
}

int hontoh_usb_ep_halted(struct husb_ep *hep)
{
	struct d2_ep *ep = (struct d2_ep *)hep;

	if (!ep || !ep->opened)
		return 0;
	return ep->halted;
}

int hontoh_usb_ep_cancel(struct husb_ep *hep, struct husb_req *req)
{
	struct d2_ep *ep = (struct d2_ep *)hep;
	struct d2_req *r;
	int found = 0;

	if (!g.init || !ep || !req)
		return HUSB_EINVAL;

	x1600_irq_disable(X1600_IRQ_OTG);
	r = ep->pending;
	if (r && r->req == req) {
		ep->pending = NULL;
		found = 1;
	}
	x1600_irq_enable(X1600_IRQ_OTG);

	if (!found)
		return HUSB_EBUSY;	/* active requests finish on their own */

	req->status = HUSB_ECONNRESET;
	if (req->done)
		req->done(req->ctx, req->status);
	req_put(r);
	return 0;
}

/* ---- Public API: EP0 helpers ---------------------------------------------------------------- */

int hontoh_usb_control_reply(const void *data, uint16_t len)
{
	if (!g.init)
		return HUSB_ENODEV;
	return ep0_reply(data, len);
}

int hontoh_usb_control_accept(void)
{
	if (!g.init)
		return HUSB_ENODEV;
	return ep0_accept_out();
}

int hontoh_usb_control_stall(void)
{
	if (!g.init)
		return HUSB_ENODEV;
	ep0_stall_now();
	return 0;
}

int hontoh_usb_control_status_zlp(void)
{
	if (!g.init)
		return HUSB_ENODEV;
	return ep0_reply(NULL, 0);
}

/* ---- Public API: introspection ---------------------------------------------------------------- */

enum husb_state hontoh_usb_state(void)
{
	return g.state;
}

enum husb_speed hontoh_usb_speed(void)
{
	return g.speed;
}

uint8_t hontoh_usb_address(void)
{
	return g.address;
}

int hontoh_usb_vbus_present(void)
{
	if (!g.init)
		return 0;
	return (d2_rd(GOTGCTL) & GOTGCTL_BSESVLD) ? 1 : 0;
}

int hontoh_usb_hw_info(uint32_t *snpsid, uint32_t *num_in_eps,
		       uint32_t *num_out_eps, uint32_t *dfifo_words,
		       int *dedicated_fifos)
{
	if (!g.init)
		return HUSB_ENODEV;
	if (snpsid)
		*snpsid = g.snpsid;
	if (num_in_eps)
		*num_in_eps = g.num_in_eps;
	if (num_out_eps)
		*num_out_eps = g.num_dev_eps - g.num_in_eps;
	if (dfifo_words)
		*dfifo_words = g.dfifo_words;
	if (dedicated_fifos)
		*dedicated_fifos = g.dedicated_fifos;
	return 0;
}
