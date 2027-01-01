/*
 * X1600E PDMA (AHB2 programmable DMA controller @ 0x13420000) -- cyclic
 * slave DMA service for the AIC I2S FIFO.
 *
 * Sources: SDK module_drivers/drivers/dma/ingenic/ingenic_dma.{c,h},
 * include/dt-bindings/dma/ingenic-pdma{,-x1600}.h, and the stock device
 * tree (dma@0x13420000: 32 channels, channels 0..2 reserved, IRQ 3
 * "pdma", IRQ 4 "pdmad"; dmas = <... 0x3e 0x3f> for the AIC TX/RX).
 *
 * The controller runs 8-word descriptors (DCS.DES8).  The first
 * descriptor's physical address goes into CH_DDA and a fetch is kicked
 * with DDRS |= BIT(ch); a linked chain is started with DCS = DES8|CTE.
 * Linked descriptors must live in the same 4 KiB block as the first one:
 * the next-descriptor offset carried in DTC[31:24] and DDA[11:4] is an
 * 8-bit offset in 16-byte units (PHY_TO_DESC_DOA in ingenic_dma.h).
 *
 * No interrupt is used.  Progress is tracked through the channel cursor
 * registers CH_DSA (memory->device) / CH_DTA (device->memory), which is
 * what the kernel driver exposes through get_current_trans_addr().
 *
 * Internal API (single definition here; prototypes are duplicated by the
 * AIC driver in aic.c -- there is no shared private header in this
 * phase).  Not part of the public hontoh platform contract.
 */

#include <stdint.h>
#include <stddef.h>
#include "hontoh/platform.h"
#include "x1600_regs.h"

/* ---- Register map (ingenic_dma.h) -------------------------------------- */

#define PDMA_PHYS           0x13420000u

#define PDMA_DMAC           (PDMA_PHYS + 0x1000u) /* global control       */
#define PDMA_DIRQP          (PDMA_PHYS + 0x1004u) /* channel irq pending  */
#define PDMA_DDNS           (PDMA_PHYS + 0x1008u)
#define PDMA_DDRS           (PDMA_PHYS + 0x100Cu) /* descriptor fetch set */
#define PDMA_DIP            (PDMA_PHYS + 0x1010u) /* descriptor irq pend  */
#define PDMA_DIC            (PDMA_PHYS + 0x1014u) /* descriptor irq clear */

#define PDMA_CH_OFF         0x20u

#define PDMA_CH_DSA         0x00u /* current source address */
#define PDMA_CH_DTA         0x04u /* current target address */
#define PDMA_CH_DTC         0x08u /* transfer count (cur. descriptor) */
#define PDMA_CH_DCS         0x10u /* control/status */
#define PDMA_CH_DCM         0x14u /* (descriptor mirrors it) */
#define PDMA_CH_DDA         0x18u /* descriptor address */
#define PDMA_CH_DSD         0x1Cu

/* DMAC */
#define PDMA_DMAC_DMAE      (1u << 0)

/* DCS */
#define PDMA_DCS_DES8       (1u << 30)
#define PDMA_DCS_CDOA_SFT   8u
#define PDMA_DCS_AR         (1u << 4) /* address error   */
#define PDMA_DCS_TT         (1u << 3) /* transfer done   */
#define PDMA_DCS_HLT        (1u << 2) /* halted          */
#define PDMA_DCS_CTE        (1u << 0) /* channel enable  */

/* DCM */
#define PDMA_DCM_SAI        (1u << 23) /* source address increment      */
#define PDMA_DCM_DAI        (1u << 22) /* destination address increment */
#define PDMA_DCM_PORT_MSK   (0xFu << 12)
#define PDMA_DCM_PORT_8     (0x1u << 14 | 0x1u << 12)
#define PDMA_DCM_PORT_16    (0x2u << 14 | 0x2u << 12)
#define PDMA_DCM_PORT_32    (0x0u << 14 | 0x0u << 12)
#define PDMA_DCM_TSZ_SFT    8u
#define PDMA_DCM_TSZ_MSK    (0x7u << 8)
#define PDMA_DCM_TIE        (1u << 1)
#define PDMA_DCM_LINK       (1u << 0)

/* DMA request types (dt-bindings/dma/ingenic-pdma-x1600.h) */
#define PDMA_REQ_AIC_TX     0x3Eu /* 62 */
#define PDMA_REQ_AIC_RX     0x3Fu /* 63 */

/* dcm_tsz[ord] from ingenic_dma.c: TSZ field code per burst order. */
static const uint8_t pdma_tsz_code[8] = { 1, 2, 0, 0, 3, 4, 5, 6 };

/* ---- State -------------------------------------------------------------- */

#define PDMA_NR_CH          32u
#define PDMA_FIRST_CH       3u   /* dts: ingenic,reserved-chs = 3 (0..2) */
#define PDMA_NR_DESC        2u   /* one descriptor per ring period */

struct pdma_chan {
    int used;
    int running;
    int desc_slot;          /* descriptor pair index in the pool */
    uint32_t buf_phys;
    uint32_t buf_len;
    int dev_to_mem;
};

/* One 8-word descriptor (ingenic_dma.h struct hdma_desc).  The pool is
 * 4 KiB aligned so every descriptor shares one 4 KiB block, as required
 * by the 8-bit DOA link field. */
struct pdma_desc {
    volatile uint32_t dcm;
    volatile uint32_t dsa;
    volatile uint32_t dta;
    volatile uint32_t dtc;
    volatile uint32_t sd;
    volatile uint32_t drt;
    volatile uint32_t reserved[2];
};

static struct pdma_chan pdma_ch[PDMA_NR_CH];
/* Two descriptor pairs (one pair per concurrent cyclic stream); the pool
 * is 4 KiB aligned so every descriptor shares one 4 KiB block, as
 * required by the 8-bit DOA link field. */
static struct pdma_desc pdma_desc_pool[PDMA_NR_DESC * 2]
    __attribute__((aligned(0x1000)));
static int pdma_slot_used[2];
static int pdma_inited;

/* Internal API, defined here (see file comment):
 *
 *   int      x1600_pdma_init(void);
 *   int      x1600_pdma_cyclic_start(const struct x1600_pdma_cyclic_cfg *cfg);
 *   void     x1600_pdma_cyclic_stop(int chan);
 *   uint32_t x1600_pdma_cyclic_pos(int chan);
 *
 * struct x1600_pdma_cyclic_cfg is defined below and duplicated in aic.c.
 */
struct x1600_pdma_cyclic_cfg {
    uint32_t req;        /* peripheral request type (PDMA_REQ_AIC_TX/RX) */
    uint32_t fifo_phys;  /* peripheral FIFO physical address */
    int dev_to_mem;      /* 1: device -> memory (capture), 0: mem -> device */
    uint32_t port_width; /* FIFO port width in bytes: 1, 2 or 4 */
    uint32_t burst;      /* burst in bytes: power of two, 1..128, never 8 */
    uint32_t buf_phys;   /* ring physical address (burst aligned) */
    uint32_t buf_len;    /* ring length in bytes (multiple of period_len) */
    uint32_t period_len; /* period length in bytes */
};

/* ---- Helpers ------------------------------------------------------------ */

static void pdma_barrier(void)
{
    __asm__ volatile ("sync" ::: "memory");
}

static volatile uint32_t *pdma_ch_reg(uint32_t ch, uint32_t off)
{
    return x1600_reg32(PDMA_PHYS + ch * PDMA_CH_OFF + off);
}

/* Burst order (log2) and TSZ code, get_max_tsz() semantics: 8-byte bursts
 * are unsupported by the controller and fall back to 4. */
static int pdma_burst_tsz(uint32_t burst, uint32_t *tsz, uint32_t *shift)
{
    uint32_t ord = 0;

    if (burst == 0u || (burst & (burst - 1u)) != 0u || burst > 128u)
        return -1;

    while ((1u << ord) < burst)
        ord++;
    if (ord == 3u)
        ord = 2u;
    *shift = ord;
    *tsz = pdma_tsz_code[ord];
    return 0;
}

static uint32_t pdma_port_dcm(uint32_t width)
{
    if (width == 2u)
        return PDMA_DCM_PORT_16;
    if (width == 1u)
        return PDMA_DCM_PORT_8;
    return PDMA_DCM_PORT_32;
}

/* Offset of a descriptor inside the pool block, in 16-byte units, for the
 * DTC[31:24] link field (PHY_TO_DESC_DOA). */
static uint32_t pdma_desc_doa(const struct pdma_desc *d)
{
    uint32_t phys = ((uint32_t)(uintptr_t)d) & 0x1FFFFFFFu;

    return (phys >> 4) & 0xFFu;
}

static void pdma_desc_clear_irq(uint32_t ch)
{
    /* DIRQP / DIC clear on writing 0 to the channel bit (the kernel
     * driver clears with writel(~pending, DIRQP) -- W0C semantics). */
    x1600_wr32(PDMA_DIRQP, x1600_rd32(PDMA_DIRQP) & ~(1u << ch));
    x1600_wr32(PDMA_DIC, x1600_rd32(PDMA_DIC) & ~(1u << ch));
}

/* ---- API ---------------------------------------------------------------- */

int x1600_pdma_init(void)
{
    if (pdma_inited)
        return 0;

    /* gate_pdma: CLKGR0 bit 21 (clk-x1600.c GATE(CLK_GATE_PDMA, ...)),
     * parent div_ahb2 (already running). */
    x1600_cpm_enable_gate(21u);

    /* Enable the controller, leaving any other DMAC bits alone. */
    x1600_wr32(PDMA_DMAC, x1600_rd32(PDMA_DMAC) | PDMA_DMAC_DMAE);

    for (uint32_t i = 0; i < PDMA_NR_CH; i++) {
        pdma_ch[i].used = 0;
        pdma_ch[i].running = 0;
        /* Make sure nothing is left running from a previous stage. */
        *pdma_ch_reg(i, PDMA_CH_DCS) = 0;
        pdma_desc_clear_irq(i);
    }

    pdma_inited = 1;
    return 0;
}

int x1600_pdma_cyclic_start(const struct x1600_pdma_cyclic_cfg *cfg)
{
    uint32_t tsz, shift, port, doa1;
    struct pdma_desc *d0, *d1;
    struct pdma_chan *c;
    uint32_t ch, phys;
    int desc_slot = -1;

    if (!pdma_inited || cfg == 0)
        return -1;
    if (cfg->buf_len == 0u || cfg->period_len == 0u ||
        cfg->buf_len % cfg->period_len != 0u ||
        cfg->buf_len / cfg->period_len != PDMA_NR_DESC)
        return -1;

    if (pdma_burst_tsz(cfg->burst, &tsz, &shift) != 0)
        return -1;
    if (cfg->port_width != 1u && cfg->port_width != 2u &&
        cfg->port_width != 4u)
        return -1;
    if (cfg->period_len % (1u << shift) != 0u)
        return -1; /* DTC counts bursts; period must be burst aligned */
    if (cfg->buf_len % cfg->burst != 0u ||
        (cfg->buf_phys & (cfg->burst - 1u)) != 0u ||
        (cfg->fifo_phys & (cfg->port_width - 1u)) != 0u)
        return -1;

    /* Allocate the lowest free channel above the reserved block. */
    for (ch = PDMA_FIRST_CH; ch < PDMA_NR_CH; ch++) {
        if (!pdma_ch[ch].used)
            break;
    }
    if (ch >= PDMA_NR_CH)
        return -1;

    /* Allocate a free descriptor pair (slots 0/1 or 2/3). */
    for (uint32_t i = 0; i < 2u; i++) {
        if (!pdma_slot_used[i]) {
            pdma_slot_used[i] = 1;
            desc_slot = i;
            break;
        }
    }
    if (desc_slot < 0)
        return -1;

    /* Stop and clear any previous state of the channel. */
    *pdma_ch_reg(ch, PDMA_CH_DCS) = 0;
    pdma_desc_clear_irq(ch);

    d0 = &pdma_desc_pool[(uint32_t)desc_slot * PDMA_NR_DESC];
    d1 = d0 + 1;
    doa1 = pdma_desc_doa(d1);

    port = pdma_port_dcm(cfg->port_width);

    /* Two linked descriptors, one per ring period; the second one links
     * back to the first (cyclic).  TIE on every descriptor as the kernel
     * driver does; the per-descriptor IRQ is never unmasked at the INTC,
     * DIP bits are cleared on stop. */
    for (uint32_t i = 0; i < PDMA_NR_DESC; i++) {
        struct pdma_desc *d = (i == 0u) ? d0 : d1;
        uint32_t period_phys = cfg->buf_phys + i * cfg->period_len;
        uint32_t next_doa = (i == 0u) ? doa1 : pdma_desc_doa(d0);

        d->dcm = port | (tsz << PDMA_DCM_TSZ_SFT) | PDMA_DCM_TIE |
                 PDMA_DCM_LINK;
        if (cfg->dev_to_mem) {
            d->dsa = cfg->fifo_phys;
            d->dta = period_phys;
            d->dcm |= PDMA_DCM_DAI;
        } else {
            d->dsa = period_phys;
            d->dta = cfg->fifo_phys;
            d->dcm |= PDMA_DCM_SAI;
        }
        d->dtc = (cfg->period_len >> shift) | (next_doa << 24);
        d->sd = 0;
        d->drt = cfg->req;
        d->reserved[0] = 0;
        d->reserved[1] = 0;
    }
    pdma_barrier();

    c = &pdma_ch[ch];
    c->used = 1;
    c->running = 1;
    c->buf_phys = cfg->buf_phys;
    c->buf_len = cfg->buf_len;
    c->dev_to_mem = cfg->dev_to_mem;
    c->desc_slot = desc_slot;

    /* Program and fetch the first descriptor, then start. */
    phys = ((uint32_t)(uintptr_t)d0) & 0x1FFFFFFFu;
    *pdma_ch_reg(ch, PDMA_CH_DDA) = phys;
    x1600_wr32(PDMA_DDRS, 1u << ch);
    pdma_barrier();
    *pdma_ch_reg(ch, PDMA_CH_DCS) = PDMA_DCS_DES8 | PDMA_DCS_CTE;
    pdma_barrier();

    return (int)ch;
}

void x1600_pdma_cyclic_stop(int chan)
{
    struct pdma_chan *c;
    uint32_t dcs;

    if (chan < 0 || (uint32_t)chan >= PDMA_NR_CH)
        return;

    c = &pdma_ch[(uint32_t)chan];
    if (!c->used)
        return;

    /* The kernel audio terminate path just disables the channel. */
    *pdma_ch_reg((uint32_t)chan, PDMA_CH_DCS) = 0;
    pdma_barrier();

    /* Wait briefly for the enable bit to drop (a burst in flight). */
    for (int i = 0; i < 1000; i++) {
        dcs = *pdma_ch_reg((uint32_t)chan, PDMA_CH_DCS);
        if ((dcs & PDMA_DCS_CTE) == 0u)
            break;
        for (volatile int j = 0; j < 32; j++)
            __asm__ volatile ("nop");
    }

    pdma_desc_clear_irq((uint32_t)chan);
    c->running = 0;
    c->used = 0;
    if (c->desc_slot >= 0 && c->desc_slot < 2)
        pdma_slot_used[(uint32_t)c->desc_slot] = 0;
    c->desc_slot = -1;
}

/* Byte offset of the DMA cursor inside the ring [0, buf_len).  The kernel
 * get_current_trans_addr() reads CH_DSA for memory->device and CH_DTA for
 * device->memory; a transient value outside the ring is re-read once
 * before falling back to 0. */
uint32_t x1600_pdma_cyclic_pos(int chan)
{
    struct pdma_chan *c;
    uint32_t addr, off;

    if (chan < 0 || (uint32_t)chan >= PDMA_NR_CH)
        return 0;
    c = &pdma_ch[(uint32_t)chan];
    if (!c->used || !c->running)
        return 0;

    for (int tries = 0; tries < 2; tries++) {
        addr = *pdma_ch_reg((uint32_t)chan,
                            c->dev_to_mem ? PDMA_CH_DTA : PDMA_CH_DSA);
        off = addr - c->buf_phys;
        if (off < c->buf_len)
            return off;
    }
    return 0;
}
