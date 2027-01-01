/*
 * Hontoh RTOS audio API (hontoh/audio.h) for the TempoTec V1.
 *
 * Playback: a static, double-period cyclic DMA ring (2 x period frames,
 * default 2 x 4096) fed by the AIC TX DMA request; x1600_audio_play_write()
 * blocks on the DMA cursor (x1600_aic_playback_pos, polling CH_DSA) paced
 * by x1600_ost_now_us().  Everything the DMA has already played is zeroed
 * behind it, so an underrun (the caller stopping to feed) plays silence.
 *
 * Stream topology (from the stock V1 sound card module):
 *   CPU (AIC, I2S slave)  <-BCLK/LRCLK-  codec side (HBC3000 clock hub +
 *   two CS43198 DACs at I2C bus 3, 0x30 right / 0x33 left).  The AIC is
 *   configured with CBM_CFM (codec master) exactly like the stock card's
 *   snd_soc_dai_set_fmt(cpu_dai, SND_SOC_DAIFMT_I2S | CBM_CFM), and its
 *   soft reset only completes once the codec-side bit clock runs.  The
 *   HBC3000 clock hub itself is outside this phase: playback start
 *   returns -2 while the codec side is not producing a bit clock.
 *
 * Memory: all buffers are static (no malloc).  The DMA and the CPU meet
 * in physical RAM: buffers are described to the PDMA by their physical
 * address and the CPU touches them through the uncached kseg1 alias
 * (0xA0000000 | phys), so no cache maintenance is needed.
 *
 * Return codes: 0 / frames on success; -1 invalid argument or
 * unsupported format/rate; -2 hardware timeout (no codec bit clock, DMA
 * stalled); -3 wrong state.
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "hontoh/platform.h"
#include "hontoh/audio.h"

/* ---- Internal APIs (single definitions elsewhere; the prototypes are
 * duplicated here because this phase deliberately adds no private
 * headers): aic.c (AIC registers/clocks/pins + PDMA use) and
 * cs43198.c (dual DAC I2C control). */

struct x1600_aic_cfg {
    uint32_t rate;
    uint16_t channels;
    uint16_t format;        /* enum hontoh_audio_format */
    int master;             /* 1: AIC generates BCLK/LRCLK */
    uint32_t frame_bytes;   /* out: bytes per interleaved PCM frame */
};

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

int      x1600_aic_init(void);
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

int  x1600_cs43198_init(void);
int  x1600_cs43198_configure(uint32_t rate);
int  x1600_cs43198_set_volume(uint8_t percent);
int  x1600_cs43198_set_mute(int mute);
void x1600_cs43198_set_dsd_mode(int en);

/* ---- Static state -------------------------------------------------------- */

/* V1: codec master / AIC slave (stock card uses I2S | CBM_CFM). */
#define AUDIO_AIC_MASTER    0

#define AUDIO_PERIOD_MAX    4096u  /* frames per period */
#define AUDIO_PERIOD_MIN    64u
#define AUDIO_RING_PERIODS  2u
/* Max ring: 2 periods x 4096 frames x 8 bytes (S24_LE/S32_LE stereo). */
#define AUDIO_RING_MAX      (AUDIO_RING_PERIODS * AUDIO_PERIOD_MAX * 8u)

/* Progress poll interval and stall timeouts. */
#define AUDIO_POLL_US       200u
#define AUDIO_STALL_US      500000u   /* play_write: no DMA progress */
#define AUDIO_CAP_WAIT_US   200000u   /* capture_read: no new data   */

enum audio_state {
    AUDIO_IDLE = 0,
    AUDIO_CONFIGURED,
    AUDIO_RUNNING,
};

struct audio_stream {
    enum audio_state state;
    uint32_t rate;
    uint16_t channels;
    uint16_t format;
    uint32_t frame_bytes;
    uint32_t period_bytes;
    uint32_t ring_len;      /* = AUDIO_RING_PERIODS * period_bytes */
    uint32_t wr_off;        /* ring offset of the writer (playback) or
                               reader (capture), kept modulo ring_len so
                               no 64-bit division is ever needed */
    uint64_t wr_total;      /* playback: bytes handed to the ring
                               capture: bytes consumed by the reader */
    uint64_t done_total;    /* playback: bytes played by the DMA
                               capture: bytes produced by the DMA */
    uint32_t prev_hw;       /* last raw DMA cursor */
    uint32_t overruns;
};

static struct {
    int inited;
    struct audio_stream play;
    struct audio_stream cap;
    uint8_t play_ring[AUDIO_RING_MAX] __attribute__((aligned(32)));
    uint8_t cap_ring[AUDIO_RING_MAX] __attribute__((aligned(32)));
} au;

/* Physical address of a kseg0/kseg1 pointer (64 MiB RAM at 0x0..). */
static uint32_t au_phys(const void *va)
{
    return ((uint32_t)(uintptr_t)va) & 0x1FFFFFFFu;
}

/* Uncached alias of the ring for CPU access. */
static uint8_t *au_uncached(uint8_t *ring)
{
    return (uint8_t *)(0xA0000000u | au_phys(ring));
}

static void au_spin_us(uint32_t us)
{
    uint64_t t0 = x1600_ost_now_us();

    while ((uint64_t)(x1600_ost_now_us() - t0) < us)
        __asm__ volatile ("nop");
}

/* ---- Shared helpers -------------------------------------------------------- */

static int au_rate_supported(uint32_t rate)
{
    switch (rate) {
    case 32000u:
    case 44100u:
    case 48000u:
    case 88200u:
    case 96000u:
    case 176400u:
    case 192000u:
        return 1;
    default:
        return 0;
    }
}

static int au_format_supported(uint16_t format)
{
    /* S24_3LE would need a 3-byte DMA port width the PDMA driver does
     * not implement; the stock stack does not use it either. */
    return format == HONTOH_FMT_S16_LE ||
           format == HONTOH_FMT_S24_LE ||
           format == HONTOH_FMT_S32_LE;
}

static int au_check_config(const struct hontoh_audio_config *cfg)
{
    if (cfg == 0)
        return -1;
    if (!au_rate_supported(cfg->rate))
        return -1;
    if (cfg->channels != 1u && cfg->channels != 2u)
        return -1;
    if (!au_format_supported(cfg->format))
        return -1;
    return 0;
}

/* Normalised period in frames: default 4096, clamped to
 * [AUDIO_PERIOD_MIN, AUDIO_PERIOD_MAX], multiple of 8 (keeps every
 * period byte count burst aligned for all supported formats). */
static uint32_t au_period_frames(uint32_t want)
{
    uint32_t p = want ? want : AUDIO_PERIOD_MAX;

    if (p > AUDIO_PERIOD_MAX)
        p = AUDIO_PERIOD_MAX;
    if (p < AUDIO_PERIOD_MIN)
        p = AUDIO_PERIOD_MIN;
    p &= ~7u;
    if (p == 0u)
        p = 8u;
    return p;
}

/* Advance a stream's consumed/produced accounting from the raw DMA
 * cursor.  For playback the played region is zeroed behind the DMA so a
 * wrap-around plays silence; for capture it only tracks the cursor. */
static void au_update_pos(struct audio_stream *s, uint8_t *ring,
                          uint32_t hw, int zero_behind)
{
    uint32_t delta;
    uint32_t off;

    if (hw >= s->ring_len)
        hw = 0;
    delta = (hw + s->ring_len - s->prev_hw) % s->ring_len;
    if (delta == 0u)
        return;

    if (zero_behind) {
        uint8_t *k1 = au_uncached(ring);

        off = s->prev_hw;
        if (off + delta > s->ring_len) {
            memset(k1 + off, 0, s->ring_len - off);
            memset(k1, 0, delta - (s->ring_len - off));
        } else {
            memset(k1 + off, 0, delta);
        }
    }
    s->prev_hw = hw;
    s->done_total += delta;
}

/* Wait until done_total advances past `since`, or timeout.  0 = progress,
 * -2 = stalled. */
static int au_wait_progress(struct audio_stream *s, uint8_t *ring,
                            uint32_t (*pos_fn)(void), int zero_behind,
                            uint64_t since, uint32_t timeout_us)
{
    uint64_t t0 = x1600_ost_now_us();

    for (;;) {
        au_update_pos(s, ring, pos_fn(), zero_behind);
        if (s->done_total != since)
            return 0;
        if ((uint64_t)(x1600_ost_now_us() - t0) >= timeout_us)
            return -2;
        au_spin_us(AUDIO_POLL_US);
    }
}

/* ---- Lifecycle ------------------------------------------------------------ */

int x1600_audio_init(void)
{
    if (au.inited)
        return 0;

    memset(&au.play, 0, sizeof(au.play));
    memset(&au.cap, 0, sizeof(au.cap));
    au.play.state = AUDIO_IDLE;
    au.cap.state = AUDIO_IDLE;

    if (x1600_aic_init() != 0)
        return -1;
    /* The DACs must acknowledge; without them playback cannot sound. */
    if (x1600_cs43198_init() != 0)
        return -1;

    au.inited = 1;
    return 0;
}

/* ---- Playback --------------------------------------------------------------- */

int x1600_audio_play_config(const struct hontoh_audio_config *cfg)
{
    struct audio_stream *s = &au.play;
    struct x1600_aic_cfg acfg;
    uint32_t period;

    if (x1600_audio_init() != 0)
        return -1;
    if (au_check_config(cfg) != 0)
        return -1;

    if (s->state == AUDIO_RUNNING)
        x1600_aic_playback_stop();

    period = au_period_frames(cfg->period_frames);

    acfg.rate = cfg->rate;
    acfg.channels = cfg->channels;
    acfg.format = cfg->format;
    acfg.master = AUDIO_AIC_MASTER;
    if (x1600_aic_playback_config(&acfg) != 0)
        return -1;

    /* Codec register load for the new rate (PCM mode). */
    if (x1600_cs43198_configure(cfg->rate) != 0)
        return -1;

    s->rate = cfg->rate;
    s->channels = cfg->channels;
    s->format = cfg->format;
    s->frame_bytes = acfg.frame_bytes;
    s->period_bytes = period * acfg.frame_bytes;
    s->ring_len = s->period_bytes * AUDIO_RING_PERIODS;
    s->wr_total = 0;
    s->done_total = 0;
    s->wr_off = 0;
    s->prev_hw = 0;
    s->overruns = 0;
    s->state = AUDIO_CONFIGURED;

    memset(au_uncached(au.play_ring), 0, s->ring_len);
    return 0;
}

/* Start the DMA + AIC on the first write after a configuration.  In the
 * V1 codec-master topology the AIC soft reset only completes when the
 * codec side (HBC3000) is producing the bit clock: -2 means it is not. */
static int au_play_start(void)
{
    struct audio_stream *s = &au.play;
    int ret;

    memset(au_uncached(au.play_ring), 0, s->ring_len);
    ret = x1600_aic_playback_start(au_phys(au.play_ring), s->ring_len,
                                   s->period_bytes);
    if (ret != 0)
        return ret;

    s->wr_total = 0;
    s->done_total = 0;
    s->wr_off = 0;
    s->prev_hw = 0;
    s->state = AUDIO_RUNNING;
    return 0;
}

int x1600_audio_play_write(const void *data, size_t frames)
{
    struct audio_stream *s = &au.play;
    const uint8_t *src = data;
    uint8_t *k1 = au_uncached(au.play_ring);
    uint32_t left, done = 0;

    if (x1600_audio_init() != 0)
        return -1;
    if (s->state == AUDIO_IDLE || data == 0)
        return -3;
    if (frames == 0u)
        return 0;
    if (frames > 0x00FFFFFFu)
        return -1;

    if (s->state == AUDIO_CONFIGURED) {
        if (au_play_start() != 0)
            return -2;
    }

    left = (uint32_t)frames * s->frame_bytes;
    while (left != 0u) {
        uint64_t since = s->done_total;
        uint32_t buffered, avail, n, off;

        au_update_pos(s, au.play_ring, x1600_aic_playback_pos(), 1);

        buffered = (uint32_t)(s->wr_total - s->done_total);
        avail = s->ring_len - buffered;
        if (avail == 0u) {
            /* Ring full: pace on the DMA cursor.  A stall means the AIC
             * stopped (codec clocks gone). */
            if (au_wait_progress(s, au.play_ring, x1600_aic_playback_pos,
                                 1, since, AUDIO_STALL_US) != 0)
                return (done != 0u) ? (int)(done / s->frame_bytes) : -2;
            continue;
        }

        n = (left < avail) ? left : avail;
        off = s->wr_off;
        if (off + n > s->ring_len)
            n = s->ring_len - off;
        memcpy(k1 + off, src, n);
        src += n;
        s->wr_total += n;
        s->wr_off += n;
        if (s->wr_off >= s->ring_len)
            s->wr_off -= s->ring_len;
        left -= n;
        done += n;
    }
    return (int)(done / s->frame_bytes);
}

int x1600_audio_play_stop(void)
{
    struct audio_stream *s = &au.play;

    if (x1600_audio_init() != 0)
        return -1;
    if (s->state != AUDIO_RUNNING)
        return 0;

    x1600_aic_playback_stop();
    s->wr_total = 0;
    s->done_total = 0;
    s->wr_off = 0;
    s->prev_hw = 0;
    s->state = AUDIO_CONFIGURED;
    return 0;
}

int x1600_audio_play_drain(void)
{
    struct audio_stream *s = &au.play;
    uint32_t buffered, bytes_per_ms;
    uint64_t deadline;

    if (x1600_audio_init() != 0)
        return -1;
    if (s->state != AUDIO_RUNNING)
        return 0;

    /* Timeout: buffered bytes' worth of play time plus margin.  Integer
     * math only: rate*frame_bytes >= 64000 > 1000 for every supported
     * configuration, so bytes_per_ms >= 64. */
    buffered = (uint32_t)(s->wr_total - s->done_total);
    bytes_per_ms = s->rate * s->frame_bytes / 1000u;
    if (bytes_per_ms == 0u)
        bytes_per_ms = 1u;
    deadline = x1600_ost_now_us() +
               (uint64_t)(buffered / bytes_per_ms) * 1000u + 200000u;

    while (s->wr_total > s->done_total) {
        au_update_pos(s, au.play_ring, x1600_aic_playback_pos(), 1);
        if (x1600_ost_now_us() > deadline) {
            x1600_aic_playback_stop();
            s->wr_total = 0;
            s->done_total = 0;
            s->wr_off = 0;
            s->prev_hw = 0;
            s->state = AUDIO_CONFIGURED;
            return -2;
        }
        au_spin_us(AUDIO_POLL_US);
    }

    x1600_aic_playback_stop();
    s->wr_total = 0;
    s->done_total = 0;
    s->wr_off = 0;
    s->prev_hw = 0;
    s->state = AUDIO_CONFIGURED;
    return 0;
}

/* ---- Capture ------------------------------------------------------------------
 *
 * The AIC RX section (shared transmit clocks, AICFR.DMODE = 0 like the
 * stock aic_select_clk = 2 setup) into its own cyclic DMA ring.  The V1
 * has no on-board capture source: RX_DATA (PB21) is not driven by the
 * codec, so the path is functional but produces whatever the pin sees,
 * and the start needs the codec-side bit clock like playback (-2).
 */

int x1600_audio_capture_config(const struct hontoh_audio_config *cfg)
{
    struct audio_stream *s = &au.cap;
    struct x1600_aic_cfg acfg;
    uint32_t period;

    if (x1600_audio_init() != 0)
        return -1;
    if (au_check_config(cfg) != 0)
        return -1;

    if (s->state == AUDIO_RUNNING)
        x1600_aic_capture_stop();

    period = au_period_frames(cfg->period_frames);

    acfg.rate = cfg->rate;
    acfg.channels = cfg->channels;
    acfg.format = cfg->format;
    acfg.master = AUDIO_AIC_MASTER;
    if (x1600_aic_capture_config(&acfg) != 0)
        return -1;

    s->rate = cfg->rate;
    s->channels = cfg->channels;
    s->format = cfg->format;
    s->frame_bytes = acfg.frame_bytes;
    s->period_bytes = period * acfg.frame_bytes;
    s->ring_len = s->period_bytes * AUDIO_RING_PERIODS;
    s->wr_total = 0;
    s->done_total = 0;
    s->wr_off = 0;
    s->prev_hw = 0;
    s->overruns = 0;
    s->state = AUDIO_CONFIGURED;

    memset(au_uncached(au.cap_ring), 0, s->ring_len);
    return 0;
}

int x1600_audio_capture_read(void *data, size_t frames)
{
    struct audio_stream *s = &au.cap;
    uint8_t *dst = data;
    uint8_t *k1 = au_uncached(au.cap_ring);
    uint32_t left, done = 0;

    if (x1600_audio_init() != 0)
        return -1;
    if (s->state == AUDIO_IDLE || data == 0)
        return -3;
    if (frames == 0u)
        return 0;
    if (frames > 0x00FFFFFFu)
        return -1;

    if (s->state == AUDIO_CONFIGURED) {
        int ret = x1600_aic_capture_start(au_phys(au.cap_ring),
                                          s->ring_len, s->period_bytes);

        if (ret != 0)
            return (ret < -1) ? -2 : -1;
        s->wr_total = 0;
        s->done_total = 0;
        s->wr_off = 0;
        s->prev_hw = 0;
        s->state = AUDIO_RUNNING;
    }

    left = (uint32_t)frames * s->frame_bytes;
    while (left != 0u) {
        uint64_t since = s->done_total;
        uint32_t avail, n, off;

        au_update_pos(s, au.cap_ring, x1600_aic_capture_pos(), 0);

        avail = (uint32_t)(s->done_total - s->wr_total);
        if (avail > s->ring_len) {
            /* The DMA lapped the reader: drop to half a ring behind the
             * DMA (overrun; data loss is inherent to a cyclic ring). */
            uint32_t adv = (uint32_t)(s->done_total - s->ring_len / 2u -
                                      s->wr_total);

            s->wr_total += adv;
            s->wr_off += adv;
            while (s->wr_off >= s->ring_len)
                s->wr_off -= s->ring_len;
            s->overruns++;
            avail = (uint32_t)(s->done_total - s->wr_total);
        }
        if (avail == 0u) {
            if (au_wait_progress(s, au.cap_ring, x1600_aic_capture_pos,
                                 0, since, AUDIO_CAP_WAIT_US) != 0)
                return (done != 0u) ? (int)(done / s->frame_bytes) : -2;
            continue;
        }

        n = (left < avail) ? left : avail;
        off = s->wr_off;
        if (off + n > s->ring_len)
            n = s->ring_len - off;
        memcpy(dst, k1 + off, n);
        dst += n;
        s->wr_total += n;
        s->wr_off += n;
        if (s->wr_off >= s->ring_len)
            s->wr_off -= s->ring_len;
        left -= n;
        done += n;
    }
    return (int)(done / s->frame_bytes);
}

int x1600_audio_capture_stop(void)
{
    struct audio_stream *s = &au.cap;

    if (x1600_audio_init() != 0)
        return -1;
    if (s->state != AUDIO_RUNNING)
        return 0;

    x1600_aic_capture_stop();
    s->wr_total = 0;
    s->done_total = 0;
    s->wr_off = 0;
    s->prev_hw = 0;
    s->state = AUDIO_CONFIGURED;
    return 0;
}

/* ---- Volume / mute / output ---------------------------------------------------- */

int x1600_audio_set_volume(uint8_t percent)
{
    if (x1600_audio_init() != 0)
        return -1;
    return x1600_cs43198_set_volume(percent);
}

int x1600_audio_set_mute(int mute)
{
    if (x1600_audio_init() != 0)
        return -1;
    return x1600_cs43198_set_mute(mute);
}

/* Stub: on the V1 the headphone/line/balanced/spdif switching is done by
 * the sound card through the HBC3000 (Output Port Switch control and
 * hbc3000_set_gpo / DAC_PWR_EN gpio), which is outside this phase.  The
 * call is accepted and ignored; both CS43198 DACs always receive the
 * stream. */
int x1600_audio_output_select(int lineout)
{
    (void)lineout;
    if (x1600_audio_init() != 0)
        return -1;
    return 0;
}
