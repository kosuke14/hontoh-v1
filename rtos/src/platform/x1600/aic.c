/*
 * X1600E AIC (I2S controller @ 0x10079000) bring-up for the TempoTec V1.
 *
 * Sources: SDK module_drivers/sound/soc/ingenic/as-v1/asoc-{aic,i2s}.{c,h}
 * (register fields), compas-kernel kit/modules/soc_aic/soc_aic.c (the
 * proven register sequencing for this silicon), the stock V1 sound card
 * module (x1600_tempotec_v1_sound_card.ko: cpu_dai set_fmt = I2S |
 * CBM_CFM -> the codec side is the I2S master, the AIC a slave; set_sysclk
 * id 3 = "MCLK output off"), clk-x1600.c + soc/cpm.h (CPM clock tree) and
 * the stock dts (aic@0x10079000, aic-pb pin group PB21..PB28, funcsel 0).
 *
 * Clocks (CPM @ 0x10000000):
 *   gate_audio  CLKGR0  bit 11  (AIC bus clock, parent div_ahb2)
 *   gate_i2s0t  CLKGR1  bit  9  (transmit block clock)
 *   gate_i2s0r  CLKGR1  bit  8  (receive block clock)
 *   i2s0t: CPM_I2S1CDR (0x7c): mux[30] (0=sclka 1=epll), m[28:20],
 *          n[19:0], ce[29]; fractional divider, rate = parent * m / n
 *          (mainline clk_fractional_divider semantics).
 *   i2s0r: CPM_I2S0CDR (0x60), same layout.
 * The div_i2s0t/r MCLK is only consumed by the AIC in master mode (BCLK =
 * MCLK / DV, DV = MCLK/rate/64 rounded down to even, x1600_iris.c); in
 * the V1 codec-master setup the tree is still programmed to a valid MCLK
 * because the i2s0t/i2s0r gates clock the AIC shift registers.
 *
 * Pins (PB21..PB28, global 53..60, I2S0 is function 0 on the X1600):
 *   PB21 RX_DATA, PB22 RX_MCLK, PB23 RX_BCLK, PB24 RX_LRCLK,
 *   PB25 TX_DATA, PB26 TX_MCLK, PB27 TX_BCLK, PB28 TX_LRCLK.
 *
 * Internal API (single definition here; prototypes duplicated in
 * drivers/audio.c).  Not part of the public hontoh platform contract.
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "hontoh/platform.h"
#include "hontoh/audio.h"
#include "x1600_regs.h"

int      x1600_aic_init(void);

/* Internal API, defined here (see file comment). */
struct x1600_aic_cfg {
    uint32_t rate;
    uint16_t channels;      /* 1 or 2 */
    uint16_t format;        /* enum hontoh_audio_format */
    int master;             /* 1: AIC generates BCLK/LRCLK */
    uint32_t frame_bytes;   /* out: bytes per interleaved PCM frame */
};

int      x1600_aic_playback_config(const struct x1600_aic_cfg *cfg);
int      x1600_aic_playback_start(uint32_t buf_phys, uint32_t buf_len,
                                  uint32_t period_len);
void     x1600_aic_playback_stop(void);
uint32_t x1600_aic_playback_pos(void);
int      x1600_aic_capture_config(const struct x1600_aic_cfg *cfg);
int      x1600_aic_capture_start(uint32_t buf_phys, uint32_t buf_len,
                                 uint32_t period_len);
void     x1600_aic_capture_stop(void);
uint32_t x1600_aic_capture_pos(void);

/* ---- AIC registers (asoc-aic.h; X1600 field names) ---------------------- */

#define AIC_PHYS                0x10079000u

#define AIC_AICFR               (AIC_PHYS + 0x00u)
#define AIC_AICCR               (AIC_PHYS + 0x04u)
#define AIC_I2SCR               (AIC_PHYS + 0x10u)
#define AIC_AICSR               (AIC_PHYS + 0x14u)
#define AIC_I2SSR               (AIC_PHYS + 0x1Cu)
#define AIC_I2SDIV              (AIC_PHYS + 0x30u)
#define AIC_AICDR               (AIC_PHYS + 0x34u)

/* AICFR */
#define AICFR_ENB               (1u << 0)
#define AICFR_SYNCD             (1u << 1) /* X1600: RMASTER (capture dir)  */
#define AICFR_BCKD              (1u << 2) /* X1600: TMASTER (playback dir) */
#define AICFR_RST               (1u << 3) /* self-clears on bit clock      */
#define AICFR_AUSEL             (1u << 4) /* 1 = I2S/PCM block selected    */
#define AICFR_LSMP              (1u << 6)
#define AICFR_DMODE             (1u << 8) /* 1 = independent rx/tx clocks  */
#define AICFR_MSB               (1u << 12)
#define AICFR_TFTH_SFT          16u
#define AICFR_TFTH_MSK          (0x1Fu << 16)
#define AICFR_RFTH_SFT          24u
#define AICFR_RFTH_MSK          (0x1Fu << 24)

/* AICCR */
#define AICCR_EREC              (1u << 0)
#define AICCR_ERPL              (1u << 1)
#define AICCR_RFLUSH            (1u << 7)
#define AICCR_TFLUSH            (1u << 8)
#define AICCR_M2S_MSK           (3u << 12) /* mono->stereo select (capture) */
#define AICCR_TDMS              (1u << 14) /* transmit DMA enable           */
#define AICCR_RDMS              (1u << 15) /* receive DMA enable            */
#define AICCR_ISS_SFT           16u
#define AICCR_ISS_MSK           (7u << 16)
#define AICCR_OSS_SFT           19u
#define AICCR_OSS_MSK           (7u << 19)
#define AICCR_CHANNEL_SFT       24u
#define AICCR_CHANNEL_MSK       (7u << 24)
#define AICCR_PACK16            (1u << 28)

/* I2SCR */
#define I2SCR_AMSL              (1u << 0) /* 1 = MSB (left justified) fmt  */

/* AICSR */
#define AICSR_TFL_SFT           8u
#define AICSR_TFL_MSK           (0x3Fu << 8)
#define AICSR_RFL_SFT           24u
#define AICSR_RFL_MSK           (0x3Fu << 24)

/* I2SSR */
#define I2SSR_TBSY              (1u << 4)

/* I2SDIV */
#define I2SDIV_DV_MSK           0x1FFu        /* X1600: TDIV (playback) */
#define I2SDIV_IDV_MSK          (0x1FFu << 16) /* X1600: RDIV (capture) */

/* ---- CPM i2s clock registers (soc/cpm.h, clk-x1600.c) -------------------- */

#define CPM_I2S0CDR             (X1600_CPM_BASE + 0x60u) /* i2s0r */
#define CPM_I2S1CDR             (X1600_CPM_BASE + 0x7Cu) /* i2s0t */
#define CPM_CPEPCR              (X1600_CPM_BASE + 0x18u) /* EPLL  */

#define I2SCDR_N_MSK            0xFFFFFu
#define I2SCDR_M_SFT            20u
#define I2SCDR_M_MSK            (0x1FFu << 20)
#define I2SCDR_CE               (1u << 29)
#define I2SCDR_MUX_SFT          30u /* 0 = sclka, 1 = epll */

/* ---- Clock gate bits (x1600_cpm_enable_gate numbering) ------------------- */

#define CPM_GATE_AUDIO          11u       /* CLKGR0  */
#define CPM_GATE_I2S0R          (32u + 8u) /* CLKGR1 bit 8 */
#define CPM_GATE_I2S0T          (32u + 9u) /* CLKGR1 bit 9 */

/* ---- I2S pins: PB21..PB28 -> global 53..60 ------------------------------- */

#define PIN_RX_DATA             53u /* PB21 */
#define PIN_RX_MCLK             54u /* PB22 */
#define PIN_RX_BCLK             55u /* PB23 */
#define PIN_RX_LRCLK            56u /* PB24 */
#define PIN_TX_DATA             57u /* PB25 */
#define PIN_TX_MCLK             58u /* PB26 */
#define PIN_TX_BCLK             59u /* PB27 */
#define PIN_TX_LRCLK            60u /* PB28 */

/* DMA request types of the AIC on the X1600 PDMA. */
#define AIC_DMA_TX_REQ          0x3Eu
#define AIC_DMA_RX_REQ          0x3Fu

/* FIFO thresholds (compas soc_aic.c common setting). */
#define AIC_TFTH                0x10u
#define AIC_RFTH                0x03u

/* ---- Stream state -------------------------------------------------------- */

struct aic_stream {
    int configured;
    int running;
    int chan;               /* pdma channel or -1 */
    uint32_t rate;
    uint16_t channels;
    uint16_t format;
    uint32_t frame_bytes;
    uint32_t dma_width;     /* FIFO port width for the DMA */
    uint32_t dma_burst;     /* DMA burst in bytes */
};

static struct {
    int inited;
    int master;             /* AIC drives BCLK/LRCLK (V1: 0) */
    uint32_t mclk_hz;       /* CPG i2s clock programmed by the last config */
    struct aic_stream play;
    struct aic_stream cap;
    int enable_cnt;
} aic;

/* Internal API, defined here (see file comment):
 *
 *   int      x1600_aic_init(void);
 *   int      x1600_aic_playback_config(const struct x1600_aic_cfg *cfg);
 *   int      x1600_aic_playback_start(uint32_t buf_phys, uint32_t buf_len,
 *                                     uint32_t period_len);
 *   void     x1600_aic_playback_stop(void);
 *   uint32_t x1600_aic_playback_pos(void);
 *   int      x1600_aic_capture_config(const struct x1600_aic_cfg *cfg);
 *   int      x1600_aic_capture_start(uint32_t buf_phys, uint32_t buf_len,
 *                                    uint32_t period_len);
 *   void     x1600_aic_capture_stop(void);
 *   uint32_t x1600_aic_capture_pos(void);
 *
 * struct x1600_aic_cfg is defined above and duplicated in drivers/audio.c.
 */

/* Internal API, defined in pdma.c (prototypes duplicated here). */
struct x1600_pdma_cyclic_cfg {
    uint32_t req;
    uint32_t fifo_phys;
    int dev_to_mem;
    uint32_t port_width;
    uint32_t burst;
    uint32_t buf_phys;
    uint32_t buf_len;
    uint32_t period_len;
};
int x1600_pdma_init(void);
int x1600_pdma_cyclic_start(const struct x1600_pdma_cyclic_cfg *cfg);
void x1600_pdma_cyclic_stop(int chan);
uint32_t x1600_pdma_cyclic_pos(int chan);

/* ---- Small helpers ------------------------------------------------------- */

static uint32_t aic_rd(uint32_t off)
{
    return x1600_rd32(AIC_PHYS + off);
}

static void aic_wr(uint32_t off, uint32_t v)
{
    x1600_wr32(AIC_PHYS + off, v);
}

static void aic_update(uint32_t off, uint32_t mask, uint32_t v)
{
    aic_wr(off, (aic_rd(off) & ~mask) | (v & mask));
}

static void spin_us(uint32_t us)
{
    uint64_t t0 = x1600_ost_now_us();

    while ((uint64_t)(x1600_ost_now_us() - t0) < us)
        __asm__ volatile ("nop");
}

/* ---- Clock tree ---------------------------------------------------------- */

/* PLL rate from a CPxPCR register (same math as cpm.c: ext * M/N/OD1/OD0
 * on the raw fields). */
static uint32_t aic_pll_hz(uint32_t pcr)
{
    uint32_t m = (pcr >> X1600_PLL_M_SFT) & X1600_PLL_M_MSK;
    uint32_t n = (pcr >> X1600_PLL_N_SFT) & X1600_PLL_N_MSK;
    uint32_t od1 = (pcr >> X1600_PLL_OD1_SFT) & X1600_PLL_OD1_MSK;
    uint32_t od0 = (pcr >> X1600_PLL_OD0_SFT) & X1600_PLL_OD0_MSK;

    if (n == 0u || od1 == 0u || od0 == 0u)
        return 0u;
    return (X1600_EXTAL_HZ / (od1 * od0) / n) * m;
}

/* Rate of the sclka mux parent (CPM_CPCCR SCLKA_SEL: 1 = ext, 2 = apll),
 * 0 when stopped.  U-Boot leaves SCLKA_SEL = 1 (24 MHz ext). */
static uint32_t aic_sclka_hz(void)
{
    uint32_t sel = (x1600_rd32(X1600_CPCCR) >> X1600_CPCCR_SCLKA_SEL_SFT) & 0x3u;

    if (sel == 1u)
        return X1600_EXTAL_HZ;
    if (sel == 2u)
        return aic_pll_hz(x1600_rd32(X1600_CPAPCR));
    return 0u;
}

/* Rate of epll, 0 when powered down (CPxPCR bit 0 = enable). */
static uint32_t aic_epll_hz(void)
{
    uint32_t pcr = x1600_rd32(CPM_CPEPCR);

    if ((pcr & 1u) == 0u)
        return 0u;
    return aic_pll_hz(pcr);
}

/* rational_best_approximation() from lib/rational.c: best m/n for
 * numerator/denominator with m <= max_m and n <= max_n. */
static void aic_best_fraction(uint32_t num, uint32_t den,
                              uint32_t max_m, uint32_t max_n,
                              uint32_t *m, uint32_t *n)
{
    uint32_t nn = num, dd = den, n0 = 0u, d0 = 1u, n1 = 1u, d1 = 0u;

    for (;;) {
        uint32_t t, a;

        if (n1 > max_m || d1 > max_n) {
            n1 = n0;
            d1 = d0;
            break;
        }
        if (dd == 0u)
            break;
        t = dd;
        a = nn / dd;
        dd = nn % dd;
        nn = t;
        t = n0 + a * n1;
        n0 = n1;
        n1 = t;
        t = d0 + a * d1;
        d0 = d1;
        d1 = t;
    }
    *m = n1;
    *n = d1;
}

/* Program one i2s clock tree (mux + fractional divider + CE) for mclk.
 * cdr: CPM_I2S1CDR (i2s0t) or CPM_I2S0CDR (i2s0r).  A fractional divider
 * can only divide down, so a parent above mclk is required; sclka (the
 * 24 MHz crystal, what U-Boot leaves selected) is preferred, epll is the
 * fallback. */
static int aic_cdr_set(uint32_t cdr, uint32_t mclk)
{
    uint32_t sclka = aic_sclka_hz();
    uint32_t epll = aic_epll_hz();
    uint32_t parent, mux, m, n, v;

    if (mclk == 0u)
        return -1;
    if (sclka > mclk) {
        parent = sclka;
        mux = 0u;
    } else if (epll > mclk) {
        parent = epll;
        mux = 1u;
    } else {
        return -1;
    }

    aic_best_fraction(mclk, parent, 0x1FFu, 0xFFFFFu, &m, &n);
    if (m == 0u || n == 0u)
        return -1;

    v = (n & I2SCDR_N_MSK) |
        ((m << I2SCDR_M_SFT) & I2SCDR_M_MSK) |
        I2SCDR_CE |
        (mux << I2SCDR_MUX_SFT);
    x1600_wr32(cdr, v);
    return 0;
}

/* Default MCLK multiple per compas soc_aic.c aic_default_mclk(): the
 * largest of 768/512/384/256 fs that keeps MCLK <= ~50 MHz. */
static uint32_t aic_default_mclk(uint32_t rate)
{
    if (rate <= 16000u)
        return rate * 768u;
    if (rate <= 24000u)
        return rate * 512u;
    if (rate <= 32000u)
        return rate * 384u;
    return rate * 256u;
}

/* Gates + CPG trees for both directions.  The MCLK rate only reaches the
 * pins in master mode; in slave mode the tree just has to be valid (the
 * stock probe leaves it at 12.288 MHz), so a requested MCLK no parent can
 * produce (96k/192k families against a 24 MHz crystal) falls back to the
 * probe default instead of failing the configuration. */
static int aic_clk_start(uint32_t mclk, int master)
{
    uint32_t cpg = mclk;

    if (!master) {
        uint32_t parent = aic_sclka_hz();

        if (parent == 0u)
            parent = aic_epll_hz();
        if (parent != 0u && cpg >= parent)
            cpg = 12288000u; /* compas soc_aic.c AIC_CLK_RATE */
        if (cpg >= aic_sclka_hz() && cpg >= aic_epll_hz())
            return -1;
    }

    if (aic_cdr_set(CPM_I2S1CDR, cpg) != 0)
        return -1;
    if (aic_cdr_set(CPM_I2S0CDR, cpg) != 0)
        return -1;
    aic.mclk_hz = mclk; /* master-mode BCLK math uses the wanted MCLK */
    return 0;
}

/* ---- Pins ----------------------------------------------------------------- */

static void aic_pin(uint32_t pin, uint32_t func, int pull)
{
    x1600_gpio_set_func(pin, func, pull);
}

/* Transmit pins: clocks and data.  In slave mode the MCLK pin is driven
 * low as a plain output (compas: GPIO_OUTPUT0 when MCLK output is off);
 * in master mode it carries the AIC MCLK. */
static void aic_pins_tx(int master)
{
    aic_pin(PIN_TX_DATA, X1600_GPIO_FUNC_0, 0);
    aic_pin(PIN_TX_BCLK, X1600_GPIO_FUNC_0, 0);
    aic_pin(PIN_TX_LRCLK, X1600_GPIO_FUNC_0, 0);
    if (master)
        aic_pin(PIN_TX_MCLK, X1600_GPIO_FUNC_0, 0);
    else {
        aic_pin(PIN_TX_MCLK, X1600_GPIO_OUTPUT0, 0);
        x1600_gpio_set_dir(PIN_TX_MCLK, 1);
        x1600_gpio_set_value(PIN_TX_MCLK, 0);
    }
}

/* Receive pins.  Clock sharing (aic_select_clk = 2, AICFR.DMODE = 0) is
 * the stock configuration, so only the RX data pin is muxed; the RX
 * section samples with the transmit clocks. */
static void aic_pins_rx(void)
{
    aic_pin(PIN_RX_DATA, X1600_GPIO_FUNC_0, 0);
}

/* ---- Format ---------------------------------------------------------------- */

/* OSS/ISS field of AICCR for a PCM format (I2S_SS2REG(): 8->0, 16->1,
 * 18->2, 20->3, 24->4, 32->5). */
static int aic_sample_size(uint16_t format)
{
    switch (format) {
    case HONTOH_FMT_S16_LE:
        return 1;
    case HONTOH_FMT_S24_LE:
        return 4;
    case HONTOH_FMT_S32_LE:
        return 5;
    default:
        return -1; /* S24_3LE: 3-byte port width unsupported by the PDMA */
    }
}

/* Per-stream DMA parameters (compas aic_dma_pcm_hw_params). */
static int aic_fmt_params(const struct x1600_aic_cfg *cfg, int capture,
                          uint32_t *width, uint32_t *burst,
                          uint32_t *frame_bytes)
{
    int stereo = (cfg->channels == 2u);

    if (aic_sample_size(cfg->format) < 0)
        return -1;

    if (!capture && cfg->format == HONTOH_FMT_S16_LE && stereo) {
        /* Two 16-bit samples packed into one 32-bit FIFO word. */
        *width = 4u;
        *burst = 32u;
        *frame_bytes = 4u;
    } else if (!capture && cfg->format == HONTOH_FMT_S16_LE) {
        *width = 2u;
        *burst = 16u;
        *frame_bytes = 2u;
    } else if (cfg->format == HONTOH_FMT_S16_LE) {
        /* Capture: narrow bursts per compas. */
        *width = 2u;
        *burst = 2u;
        *frame_bytes = stereo ? 4u : 2u;
    } else {
        *width = 4u;
        *burst = 32u;
        *frame_bytes = stereo ? 8u : 4u;
    }
    return 0;
}

/* ---- Controller ------------------------------------------------------------ */

static void aic_enable(void)
{
    if (aic.enable_cnt++ == 0)
        aic_update(AIC_AICFR, AICFR_ENB, AICFR_ENB);
}

static void aic_disable(void)
{
    if (aic.enable_cnt > 0 && --aic.enable_cnt == 0)
        aic_update(AIC_AICFR, AICFR_ENB, 0);
}

/* Bits of AICCR cleared at every initialisation of the common settings
 * (compas AICCR_INIT_CLEAR: EREC|ERPL|ENLBF|ETFS|ERFS|ETUR|EROR|ENDSW). */
#define AICCR_INIT_CLEAR        0x47Fu
/* I2SCR bits cleared at init (compas I2SCR_INIT_CLEAR: SWLH|RFIRST). */
#define I2SCR_INIT_CLEAR        (3u << 16)

/* Format, clock directions and FIFO thresholds (compas
 * aic_hal_init_common_setting).  No reset pulse here: AICFR.RST only
 * self-clears when the I2S bit clock is running, which in slave mode is
 * generated by the codec side (HBC3000), so the reset is done at stream
 * start. */
static void aic_common_setting(void)
{
    uint32_t fr = aic_rd(AIC_AICFR);

    fr = (fr & ~AICFR_TFTH_MSK) | (AIC_TFTH << AICFR_TFTH_SFT);
    fr = (fr & ~AICFR_RFTH_MSK) | (AIC_RFTH << AICFR_RFTH_SFT);
    fr &= ~(AICFR_MSB | AICFR_LSMP);
    fr |= AICFR_AUSEL;
    fr &= ~AICFR_DMODE;                    /* shared tx/rx clocks */
    fr = (fr & ~AICFR_BCKD) | (aic.master != 0 ? AICFR_BCKD : 0u);
    fr = (fr & ~AICFR_SYNCD) | (aic.master != 0 ? AICFR_SYNCD : 0u);
    fr &= ~AICFR_ENB;
    aic_wr(AIC_AICFR, fr);

    aic_wr(AIC_AICCR, aic_rd(AIC_AICCR) & ~AICCR_INIT_CLEAR);
    aic_wr(AIC_I2SCR, aic_rd(AIC_I2SCR) & ~(I2SCR_INIT_CLEAR | I2SCR_AMSL));
}

/* Playback sample-format fields of AICCR (compas
 * aic_init_playback_setting); re-applied after the soft reset. */
static void aic_apply_playback_format(void)
{
    const struct aic_stream *s = &aic.play;

    aic_update(AIC_AICCR, AICCR_PACK16,
               (s->format == HONTOH_FMT_S16_LE && s->channels == 2u) ?
                   AICCR_PACK16 : 0u);
    aic_update(AIC_AICCR, AICCR_CHANNEL_MSK,
               (s->channels - 1u) << AICCR_CHANNEL_SFT);
    aic_update(AIC_AICCR, AICCR_OSS_MSK,
               (uint32_t)aic_sample_size(s->format) << AICCR_OSS_SFT);
    /* I2S format, left channel first. */
    aic_update(AIC_I2SCR, I2SCR_AMSL, 0);
    aic_update(AIC_I2SCR, I2SCR_INIT_CLEAR, 0);
}

/* Capture sample-format fields of AICCR (compas
 * aic_init_capture_setting); re-applied after the soft reset. */
static void aic_apply_capture_format(void)
{
    const struct aic_stream *s = &aic.cap;

    aic_update(AIC_AICCR, AICCR_ISS_MSK,
               (uint32_t)aic_sample_size(s->format) << AICCR_ISS_SFT);
    aic_update(AIC_AICCR, AICCR_M2S_MSK,
               (s->channels != 2u) ? (1u << 12) : 0u);
    aic_update(AIC_I2SCR, I2SCR_AMSL, 0);
    aic_update(AIC_I2SCR, I2SCR_INIT_CLEAR, 0);
}

/* Master-mode bit clock divisor (BCLK = MCLK / DV with DV =
 * MCLK/rate/64, rounded down to an even value; x1600_iris.c and compas
 * soc_aic.c).  Returns the value or 0 when it cannot be computed. */
static uint32_t aic_bclk_div(uint32_t rate)
{
    uint32_t div = (aic.mclk_hz / rate) >> 6;

    if (div == 0u)
        return 0u;
    if (div & 1u)
        div--;
    return div;
}

/* Soft reset pulse.  AICFR.RST only self-clears once the I2S bit clock
 * runs (compas soc_aic.c waits up to 100 ms and panics otherwise), so in
 * slave mode this needs the codec-side master active.  Returns 0 or -2
 * on timeout.  The reset hits both directions, so it must not be issued
 * while the other stream is running. */
static int aic_reset_pulse(void)
{
    uint64_t t0 = x1600_ost_now_us();

    aic_update(AIC_AICFR, AICFR_RST, AICFR_RST);
    while (aic_rd(AIC_AICFR) & AICFR_RST) {
        if ((uint64_t)(x1600_ost_now_us() - t0) > 100000u)
            return -2;
    }
    return 0;
}

int x1600_aic_init(void)
{
    if (aic.inited)
        return 0;

    aic.master = 0; /* V1: codec (HBC3000 + CS43198s) is the I2S master */
    aic.play.chan = -1;
    aic.cap.chan = -1;
    aic.enable_cnt = 0;

    memset(&aic.play, 0, sizeof(aic.play));
    memset(&aic.cap, 0, sizeof(aic.cap));
    aic.play.chan = -1;
    aic.cap.chan = -1;

    x1600_cpm_enable_gate(CPM_GATE_AUDIO);
    x1600_cpm_enable_gate(CPM_GATE_I2S0T);
    x1600_cpm_enable_gate(CPM_GATE_I2S0R);

    if (x1600_pdma_init() != 0)
        return -1;

    /* Power-down safe default: AIC off, DMA off, FIFOs flushed. */
    aic_update(AIC_AICFR, AICFR_ENB, 0);
    aic_update(AIC_AICCR, AICCR_TDMS, 0);
    aic_update(AIC_AICCR, AICCR_TFLUSH, AICCR_TFLUSH);
    aic_update(AIC_AICCR, AICCR_ERPL, 0);

    aic.inited = 1;
    return 0;
}

/* ---- Playback --------------------------------------------------------------- */

int x1600_aic_playback_config(const struct x1600_aic_cfg *cfg)
{
    uint32_t width, burst, frame_bytes, mclk;
    struct aic_stream *s = &aic.play;

    if (cfg == 0 || cfg->rate == 0u ||
        (cfg->channels != 1u && cfg->channels != 2u))
        return -1;
    if (aic_fmt_params(cfg, 0, &width, &burst, &frame_bytes) != 0)
        return -1;

    if (s->running)
        x1600_aic_playback_stop();

    aic.master = (cfg->master != 0);
    mclk = aic_default_mclk(cfg->rate);
    if (aic_clk_start(mclk, aic.master) != 0)
        return -1;

    aic_pins_tx(aic.master);
    aic_common_setting();

    /* Master mode: bit clock divisor. */
    if (aic.master) {
        uint32_t div = aic_bclk_div(cfg->rate);

        if (div == 0u)
            return -1;
        aic_update(AIC_I2SDIV, I2SDIV_DV_MSK, div);
    }

    aic_update(AIC_AICCR, AICCR_ERPL, 0);
    aic_update(AIC_AICCR, AICCR_TDMS, 0);

    s->configured = 1;
    s->running = 0;
    s->rate = cfg->rate;
    s->channels = cfg->channels;
    s->format = cfg->format;
    s->frame_bytes = frame_bytes;
    s->dma_width = width;
    s->dma_burst = burst;
    aic_apply_playback_format();
    return 0;
}

int x1600_aic_playback_start(uint32_t buf_phys, uint32_t buf_len,
                             uint32_t period_len)
{
    struct aic_stream *s = &aic.play;
    struct x1600_pdma_cyclic_cfg dcfg;
    uint64_t t0;
    int chan;

    if (!s->configured || s->running)
        return -1;

    dcfg.req = AIC_DMA_TX_REQ;
    dcfg.fifo_phys = AIC_AICDR;
    dcfg.dev_to_mem = 0;
    dcfg.port_width = s->dma_width;
    dcfg.burst = s->dma_burst;
    dcfg.buf_phys = buf_phys;
    dcfg.buf_len = buf_len;
    dcfg.period_len = period_len;

    chan = x1600_pdma_cyclic_start(&dcfg);
    if (chan < 0)
        return -1;
    s->chan = chan;

    /* Soft reset; in slave mode it needs the codec-side bit clock (see
     * soc_aic.c: "Please enable external codec before enable aic").  A
     * running capture stream must not be disturbed: its registers are
     * simply re-applied instead. */
    if (!aic.cap.running) {
        int ret = aic_reset_pulse();

        if (ret != 0)
            goto reset_timeout;
    }

    /* Registers after the reset (a reset clears AICCR/I2SCR). */
    aic_apply_playback_format();
    if (aic.master) {
        uint32_t div = aic_bclk_div(s->rate);

        if (div != 0u)
            aic_update(AIC_I2SDIV, I2SDIV_DV_MSK, div);
    }

    /* Start: drain the FIFO, then DMA + replay + AIC enable
     * (compas aic_hal_start_playback). */
    aic_update(AIC_AICCR, AICCR_TFLUSH, AICCR_TFLUSH);
    t0 = x1600_ost_now_us();
    while (aic_rd(AIC_AICSR) & AICSR_TFL_MSK) {
        aic_update(AIC_AICCR, AICCR_TFLUSH, AICCR_TFLUSH);
        if ((uint64_t)(x1600_ost_now_us() - t0) > 20000u)
            break;
    }
    aic_update(AIC_AICCR, AICCR_TDMS, AICCR_TDMS);
    aic_update(AIC_AICCR, AICCR_ERPL, AICCR_ERPL);
    aic_enable();

    s->running = 1;
    return 0;

reset_timeout:
    x1600_pdma_cyclic_stop(chan);
    s->chan = -1;
    return -2; /* no bit clock: the codec-side master is not running */
}

void x1600_aic_playback_stop(void)
{
    struct aic_stream *s = &aic.play;

    if (!s->configured)
        return;

    if (s->running) {
        aic_disable();
        aic_update(AIC_AICCR, AICCR_TDMS, 0);
        aic_update(AIC_AICCR, AICCR_TFLUSH, AICCR_TFLUSH);
        /* Let the FIFO drain (compas aic_stop_playback; the 64-deep FIFO
         * empties in microseconds once the bit clock runs). */
        for (int i = 0; i < 20 && (aic_rd(AIC_AICSR) & AICSR_TFL_MSK); i++)
            spin_us(1000);
        aic_update(AIC_AICCR, AICCR_ERPL, 0);
        if (s->chan >= 0) {
            x1600_pdma_cyclic_stop(s->chan);
            s->chan = -1;
        }
        s->running = 0;
    }
}

uint32_t x1600_aic_playback_pos(void)
{
    struct aic_stream *s = &aic.play;

    if (!s->running || s->chan < 0)
        return 0;
    return x1600_pdma_cyclic_pos(s->chan);
}

/* ---- Capture ------------------------------------------------------------------ */

int x1600_aic_capture_config(const struct x1600_aic_cfg *cfg)
{
    uint32_t width, burst, frame_bytes, mclk;
    struct aic_stream *s = &aic.cap;

    if (cfg == 0 || cfg->rate == 0u ||
        (cfg->channels != 1u && cfg->channels != 2u))
        return -1;
    if (aic_fmt_params(cfg, 1, &width, &burst, &frame_bytes) != 0)
        return -1;

    if (s->running)
        x1600_aic_capture_stop();

    aic.master = (cfg->master != 0);
    mclk = aic_default_mclk(cfg->rate);
    if (aic_clk_start(mclk, aic.master) != 0)
        return -1;

    aic_pins_tx(aic.master); /* shared clocks: tx pins must be muxed */
    aic_pins_rx();
    aic_common_setting();

    if (aic.master) {
        /* Shared clocks: capture divides the transmit clock. */
        uint32_t div = aic_bclk_div(cfg->rate);

        if (div == 0u)
            return -1;
        aic_update(AIC_I2SDIV, I2SDIV_DV_MSK, div);
    }

    s->configured = 1;
    s->running = 0;
    s->rate = cfg->rate;
    s->channels = cfg->channels;
    s->format = cfg->format;
    s->frame_bytes = frame_bytes;
    s->dma_width = width;
    s->dma_burst = burst;
    aic_apply_capture_format();
    return 0;
}

int x1600_aic_capture_start(uint32_t buf_phys, uint32_t buf_len,
                            uint32_t period_len)
{
    struct aic_stream *s = &aic.cap;
    struct x1600_pdma_cyclic_cfg dcfg;
    uint64_t t0;
    int chan;

    if (!s->configured || s->running)
        return -1;

    dcfg.req = AIC_DMA_RX_REQ;
    dcfg.fifo_phys = AIC_AICDR;
    dcfg.dev_to_mem = 1;
    dcfg.port_width = s->dma_width;
    dcfg.burst = s->dma_burst;
    dcfg.buf_phys = buf_phys;
    dcfg.buf_len = buf_len;
    dcfg.period_len = period_len;

    chan = x1600_pdma_cyclic_start(&dcfg);
    if (chan < 0)
        return -1;
    s->chan = chan;

    /* Same reset policy as playback; a running playback stream keeps its
     * state and only the capture format is (re-)applied. */
    if (!aic.play.running) {
        int ret = aic_reset_pulse();

        if (ret != 0)
            goto reset_timeout;
    }

    /* Registers after the reset (a reset clears AICCR/I2SCR). */
    aic_apply_capture_format();
    if (aic.master) {
        uint32_t div = aic_bclk_div(s->rate);

        if (div != 0u)
            aic_update(AIC_I2SDIV, I2SDIV_DV_MSK, div);
    }

    aic_enable();
    aic_update(AIC_AICCR, AICCR_RFLUSH, AICCR_RFLUSH);
    aic_update(AIC_AICCR, AICCR_EREC, AICCR_EREC);

    /* Wait for the first samples (compas start_work capture branch). */
    t0 = x1600_ost_now_us();
    while ((aic_rd(AIC_AICSR) & AICSR_RFL_MSK) == 0u) {
        if ((uint64_t)(x1600_ost_now_us() - t0) > 10000u)
            break; /* no data yet; reads will time out later */
    }
    aic_update(AIC_AICCR, AICCR_RDMS, AICCR_RDMS);

    s->running = 1;
    return 0;

reset_timeout:
    x1600_pdma_cyclic_stop(chan);
    s->chan = -1;
    return -2;
}

void x1600_aic_capture_stop(void)
{
    struct aic_stream *s = &aic.cap;

    if (!s->configured)
        return;

    if (s->running) {
        if (s->chan >= 0) {
            x1600_pdma_cyclic_stop(s->chan);
            s->chan = -1;
        }
        aic_update(AIC_AICCR, AICCR_RDMS, 0);
        aic_update(AIC_AICCR, AICCR_EREC, 0);
        aic_update(AIC_AICCR, AICCR_RFLUSH, AICCR_RFLUSH);
        aic_disable();
        s->running = 0;
    }
}

uint32_t x1600_aic_capture_pos(void)
{
    struct aic_stream *s = &aic.cap;

    if (!s->running || s->chan < 0)
        return 0;
    return x1600_pdma_cyclic_pos(s->chan);
}
