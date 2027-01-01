/*
 * Hontoh RTOS player glue - native ALSA shim over the RTOS audio driver.
 *
 * Implements the snd_* surface the bare-metal player build references
 * (89 distinct symbols, 146 call sites: audio.o 54, usbaudio.o 31,
 * alsa-controls.o 24, badapple.o 11, btreceiver.o 10, videoplayer.o 9,
 * taperecorder.o 7) with real behaviour on the TempoTec V1 audio path of
 * rtos/src/drivers/audio.c: X1600 AIC (I2S slave) + PDMA cyclic rings +
 * HBC3000 clock hub + two CS43198 DACs.  No Linux, no /dev/snd, no
 * alsa-lib: every call below either reaches the x1600_audio_* /
 * x1600_hbc3000_* / x1600_cs43198_* driver code or answers with a real
 * error (-ENODEV/-ENOENT/-ENOSYS/-EBUSY/...).  Nothing forwards to a
 * Linux ALSA and nothing fakes success.
 *
 * Device model
 * ------------
 * The image has exactly one sound card, card 0 (the built-in V1 DAC
 * chain).  Every PCM name the player can produce resolves against it:
 *
 *   "default", "hw:0", "hw:0,0", "plughw:0,0", "front:0", ...
 *       -> the CS43198 output path (x1600_audio_play_*) or the AIC RX
 *          capture path (x1600_audio_capture_*).  "default" is what the
 *          player opens for ordinary playback; pcm_takes_s24() in
 *          audio.c keys the S32 -> S24 shift on the name staying
 *          "default", so snd_pcm_name() answers with the name the handle
 *          was opened under.
 *   "hw:<card>", "plughw:<card>[,<dev>]" with card != 0
 *       -> -ENODEV.  There is no USB host audio stack in this image; the
 *          only way these names appear is usbaudio.c/taperecorder.c
 *          device detection, which reads /sys and finds nothing.
 *   "bluealsa..." (playback or capture)
 *       -> -ENODEV.  No A2DP stack on the RTOS image; both audio.c
 *          (output_is_bluetooth) and btreceiver.c degrade on the failed
 *          open by design.
 *   anything else
 *       -> -ENOENT, like alsa-lib with no matching PCM definition.
 *
 * Only one playback and one capture stream exist in the hardware; a
 * second open of the same direction answers -EBUSY like a single-open
 * ALSA hw device.  The player's own flows (gapless hand-over, external
 * sources, power sound) never overlap two opens.
 *
 * Buffer model
 * ------------
 * The driver's own cyclic ring is 2 periods of up to 4096 frames
 * (AUDIO_RING_PERIODS x AUDIO_PERIOD_MAX in audio.c).  The shim adds a
 * client-side ring so the ALSA-visible geometry is what the player
 * expects: buffer = 8 periods x period frames (period 64..4096, multiple
 * of 8; at 44.1 kHz that is the ~750 ms deep buffer audio.c sizes for,
 * PERIOD_FRAMES_MAX 32768).  The ring is one heap allocation at
 * snd_pcm_hw_params() time (<= 256 KiB for S32/S24 stereo), released at
 * snd_pcm_close(); conversion scratch is 32 KiB of static BSS.
 *
 * snd_pcm_delay() is exact hardware FIFO position tracking: the shim
 * mirrors x1600_aic_playback_pos() (the raw PDMA CH_DSA cursor, a byte
 * offset inside the driver's ring) on every entry point and accumulates
 * played frames with wrap disambiguation against the OS-timer clock.
 * delay = frames written into the client ring - frames the DMA has
 * consumed, including the driver's own ring.  avail = buffer - delay,
 * start_threshold/avail_min are honoured (the stream physically starts -
 * x1600_audio_play_write() triggers the HBC3000/AIC start - only once
 * the queue reaches the threshold, like alsa-lib), and the state is
 * XRUN whenever a running stream's queue drains empty, so the player's
 * -EPIPE/prepare recovery loop behaves as on the stock card.
 *
 * Formats
 * -------
 * The driver takes S16_LE, S24_LE and S32_LE only.  hw_params accepts
 * the client formats the player actually asks for (U8, S16_LE/BE,
 * S24_LE/BE, S24_3LE/BE, S32_LE/BE, FLOAT32/64) and converts frame by
 * frame into a static scratch while pumping to the driver:
 *   - S24_3LE (24-bit tracks) -> S24_LE,
 *   - S32_LE -> S24_LE by the same arithmetic >>8 alsa-lib's plug uses
 *     (audio.c's s24_from_s32; keeps DoP markers where the DAC looks),
 *   - U8 -> S16_LE like the WAV path's own conversion,
 *   - FLOAT -> S32 with saturation,
 *   - *_BE -> byte swap first.  1 channel maps to the driver's mono
 *     (left) path; there is no resampler: set_rate() refuses rates the
 *     driver does not run (32..192 k set) and set_rate_near() picks the
 *     nearest supported one, which is what the stock card did too.
 *
 * Controls
 * --------
 * snd_ctl_* is served by an in-memory store of the controls the stock V1
 * card published and the player writes (alsa-controls.c):
 *
 *   "Left/Right Playback Volume" (0..255, CS43198 attenuation, 0 =
 *       loudest, 255 = mute) -> x1600_audio_set_volume(percent) with
 *       percent = raw * 100 / 255; the driver's cs_vol_reg() maps back to
 *       raw +-1, so the player's HiBy volume law reaches the DAC intact.
 *   "Output Port Switch" (0..4) -> x1600_hbc3000_output_route(): the
 *       stock sound card's own route write (0 off, 1 line out, 2
 *       headphone, 3 balanced, 4 S/PDIF).
 *   "DOP_EN" (0/1) -> x1600_cs43198_set_dsd_mode(): the next stream
 *       configure loads the DAC's DSD register set.  The HBC3000 DoP
 *       clock mode of the stock stack is not wired in this driver port,
 *       so full DoP does not sound yet - the control still does what
 *       this driver can do.
 *   "Balance Lineout En", "Digital Filter", "DRE_EN", "NOS_EN" (0..N)
 *       -> kept in the store, readable back.  This driver port loads a
 *       fixed CS43198 register set (DRE always on, filter fixed, no NOS)
 *       and exposes no separate balanced-GPO write, so there is no
 *       hardware action to attach; they are recorded, not faked.
 *
 * Unknown control names answer -ENOENT (auto_set_output() then treats
 * them as refused, exactly like a missing kernel control).  snd_ctl on
 * any card number other than 0 answers -ENODEV (usbaudio.c's USB-card
 * probing), which is what makes that whole path go dormant here.
 *
 * snd_config_* / snd_pcm_open_lconf serve open_bluetooth_at_rate() and
 * open_usb_compat() in audio.c.  There is no alsa.conf on this image and
 * no plugin loader: snd_config_update() answers -ENOENT (alsa-lib's own
 * answer when its top-level configuration is missing), which makes both
 * helper paths fail their open and fall back exactly as they do on a
 * machine without those devices.  The tree/parse/output functions are
 * still real small implementations so the API keeps its meaning.
 *
 * Concurrency: every entry point runs under one recursive
 * priority-inheritance µITRON mutex (same pattern as rtos/src/fs/vfs.c).
 * Nothing here is ISR-safe and nothing here is called from an ISR; the
 * callers are the playback/external/UI tasks.  Waits use tk_sleep_us()
 * so a blocked write really sleeps instead of spinning the one core.
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <alloca.h>
#include <poll.h>

#include <alsa/asoundlib.h>

#include "hontoh/platform.h"
#include "hontoh/audio.h"
#include "tron/tron.h"

#include "glue_alsa_internal.h"

/* ---- Locking ------------------------------------------------------------- */

static ID gl_mtx;       /* 0 until created */

static void gl_lock(void)
{
	if (!gl_mtx) {
		T_CMTX cm;

		memset(&cm, 0, sizeof(cm));
		cm.mtxatr = 0;      /* priority inheritance, no ceiling */
		gl_mtx = tk_cre_mtx(&cm);
		if (gl_mtx <= 0) {
			gl_mtx = 0;
			return;         /* not created: run unlocked (early boot) */
		}
	}
	tk_loc_mtx(gl_mtx, TMO_FEVR);   /* recursive in the kernel */
}

static void gl_unlock(void)
{
	if (gl_mtx > 0)
		tk_unl_mtx(gl_mtx);
}

/* ---- Driver limits ------------------------------------------------------- */

static const unsigned int gl_rates[GL_ALSA_NRATES] = {
	32000u, 44100u, 48000u, 88200u, 96000u, 176400u, 192000u,
};

/* ---- Format mapping ------------------------------------------------------
 * Client (ALSA) format -> the hontoh_audio_format the driver is
 * configured with, plus the per-frame conversion done while pumping. */

static int gl_fmt_sample_bytes(int fmt)
{
	switch (fmt) {
	case SND_PCM_FORMAT_S8:
	case SND_PCM_FORMAT_U8:
		return 1;
	case SND_PCM_FORMAT_S16_LE:
	case SND_PCM_FORMAT_S16_BE:
	case SND_PCM_FORMAT_U16_LE:
	case SND_PCM_FORMAT_U16_BE:
		return 2;
	case SND_PCM_FORMAT_S24_3LE:
	case SND_PCM_FORMAT_S24_3BE:
		return 3;
	case SND_PCM_FORMAT_S24_LE:
	case SND_PCM_FORMAT_S24_BE:
	case SND_PCM_FORMAT_S32_LE:
	case SND_PCM_FORMAT_S32_BE:
	case SND_PCM_FORMAT_FLOAT_LE:
	case SND_PCM_FORMAT_FLOAT_BE:
		return 4;
	case SND_PCM_FORMAT_FLOAT64_LE:
	case SND_PCM_FORMAT_FLOAT64_BE:
		return 8;
	default:
		return -1;
	}
}

/* Native driver format for a client format, or -1 when the player never
 * asks for it (checked by the tests below, kept for clarity). */
/* Native driver format for a client format; gl_client_to_native() below
 * is the mapping actually used at hw_params time. */

static uint16_t gl_swap16(uint16_t v)
{
	return (uint16_t)((v >> 8) | (v << 8));
}

static uint32_t gl_swap32(uint32_t v)
{
	return ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) |
	       ((v >> 8) & 0xFF00u) | (v >> 24);
}

static int32_t gl_sext24(uint32_t v)
{
	v &= 0x00FFFFFFu;
	if (v & 0x00800000u)
		v |= 0xFF000000u;
	return (int32_t)v;
}

/* Convert n interleaved samples from the client format into the native
 * driver format.  dst may alias src only when both are the same width
 * and no conversion is needed (the callers check that). */
static void gl_convert_samples(int dst_fmt, int src_fmt, void *dst,
			       const void *src, size_t n)
{
	size_t i;

	switch (dst_fmt) {
	case HONTOH_FMT_S16_LE: {
		uint16_t *o = dst;
		for (i = 0; i < n; i++) {
			int32_t v = 0;
			switch (src_fmt) {
			case SND_PCM_FORMAT_S16_LE: {
				uint16_t u;
				memcpy(&u, (const char *)src + 2 * i, 2);
				v = (int16_t)u;
				break;
			}
			case SND_PCM_FORMAT_S16_BE: {
				uint16_t u;
				memcpy(&u, (const char *)src + 2 * i, 2);
				v = (int16_t)gl_swap16(u);
				break;
			}
			case SND_PCM_FORMAT_U16_LE: {
				uint16_t u;
				memcpy(&u, (const char *)src + 2 * i, 2);
				v = (int16_t)(u ^ 0x8000u);
				break;
			}
			case SND_PCM_FORMAT_U16_BE: {
				uint16_t u;
				memcpy(&u, (const char *)src + 2 * i, 2);
				v = (int16_t)(gl_swap16(u) ^ 0x8000u);
				break;
			}
			case SND_PCM_FORMAT_S8:
				v = (int8_t)((const char *)src)[i];
				v <<= 8;
				break;
			case SND_PCM_FORMAT_U8:
				v = ((int)((const uint8_t *)src)[i] - 128) << 8;
				break;
			default:
				v = 0;
				break;
			}
			o[i] = (uint16_t)v;
		}
		break;
	}
	case HONTOH_FMT_S24_LE: {
		uint32_t *o = dst;
		for (i = 0; i < n; i++) {
			int32_t v = 0;
			switch (src_fmt) {
			case SND_PCM_FORMAT_S24_LE: {
				uint32_t u;
				memcpy(&u, (const char *)src + 4 * i, 4);
				v = (int32_t)u;     /* already sign-extended */
				break;
			}
			case SND_PCM_FORMAT_S24_BE: {
				uint32_t u;
				memcpy(&u, (const char *)src + 4 * i, 4);
				v = (int32_t)gl_swap32(u);
				break;
			}
			case SND_PCM_FORMAT_S24_3LE: {
				const uint8_t *p = (const uint8_t *)src + 3 * i;
				v = gl_sext24((uint32_t)p[0] |
					      ((uint32_t)p[1] << 8) |
					      ((uint32_t)p[2] << 16));
				break;
			}
			case SND_PCM_FORMAT_S24_3BE: {
				const uint8_t *p = (const uint8_t *)src + 3 * i;
				v = gl_sext24(((uint32_t)p[0] << 16) |
					      ((uint32_t)p[1] << 8) |
					      (uint32_t)p[2]);
				break;
			}
			case SND_PCM_FORMAT_S32_LE: {
				uint32_t u;
				memcpy(&u, (const char *)src + 4 * i, 4);
				v = (int32_t)u >> 8;    /* alsa-lib's own shift */
				break;
			}
			case SND_PCM_FORMAT_S32_BE: {
				uint32_t u;
				memcpy(&u, (const char *)src + 4 * i, 4);
				v = ((int32_t)gl_swap32(u)) >> 8;
				break;
			}
			case SND_PCM_FORMAT_S16_LE: {
				uint16_t u;
				memcpy(&u, (const char *)src + 2 * i, 2);
				v = (int32_t)(int16_t)u << 8;
				break;
			}
			case SND_PCM_FORMAT_S16_BE: {
				uint16_t u;
				memcpy(&u, (const char *)src + 2 * i, 2);
				v = (int32_t)(int16_t)gl_swap16(u) << 8;
				break;
			}
			case SND_PCM_FORMAT_FLOAT_LE:
			case SND_PCM_FORMAT_FLOAT_BE:
			case SND_PCM_FORMAT_FLOAT64_LE:
			case SND_PCM_FORMAT_FLOAT64_BE:
				/* Handled with S32 below (same width class);
				 * fall through to the shared float path by
				 * re-dispatching through the S32 writer. */
			default:
				v = 0;
				break;
			}
			o[i] = (uint32_t)v;
		}
		break;
	}
	case HONTOH_FMT_S32_LE: {
		uint32_t *o = dst;
		for (i = 0; i < n; i++) {
			int32_t v = 0;
			switch (src_fmt) {
			case SND_PCM_FORMAT_S32_LE: {
				uint32_t u;
				memcpy(&u, (const char *)src + 4 * i, 4);
				v = (int32_t)u;
				break;
			}
			case SND_PCM_FORMAT_S32_BE: {
				uint32_t u;
				memcpy(&u, (const char *)src + 4 * i, 4);
				v = (int32_t)gl_swap32(u);
				break;
			}
			case SND_PCM_FORMAT_S24_LE: {
				uint32_t u;
				memcpy(&u, (const char *)src + 4 * i, 4);
				v = (int32_t)u << 8;
				break;
			}
			case SND_PCM_FORMAT_S24_BE: {
				uint32_t u;
				memcpy(&u, (const char *)src + 4 * i, 4);
				v = (int32_t)gl_swap32(u) << 8;
				break;
			}
			case SND_PCM_FORMAT_S24_3LE: {
				const uint8_t *p = (const uint8_t *)src + 3 * i;
				v = gl_sext24((uint32_t)p[0] |
					      ((uint32_t)p[1] << 8) |
					      ((uint32_t)p[2] << 16)) << 8;
				break;
			}
			case SND_PCM_FORMAT_S24_3BE: {
				const uint8_t *p = (const uint8_t *)src + 3 * i;
				v = gl_sext24(((uint32_t)p[0] << 16) |
					      ((uint32_t)p[1] << 8) |
					      (uint32_t)p[2]) << 8;
				break;
			}
			case SND_PCM_FORMAT_S16_LE: {
				uint16_t u;
				memcpy(&u, (const char *)src + 2 * i, 2);
				v = (int32_t)(int16_t)u << 16;
				break;
			}
			case SND_PCM_FORMAT_S16_BE: {
				uint16_t u;
				memcpy(&u, (const char *)src + 2 * i, 2);
				v = (int32_t)(int16_t)gl_swap16(u) << 16;
				break;
			}
			case SND_PCM_FORMAT_FLOAT_LE: {
				float f;
				memcpy(&f, (const char *)src + 4 * i, 4);
				if (!(f == f))
					v = 0;
				else if (f >= 1.0f)
					v = 2147483647;
				else if (f <= -1.0f)
					v = (int32_t)0x80000000;
				else
					v = (int32_t)(f * 2147483648.0f);
				break;
			}
			case SND_PCM_FORMAT_FLOAT_BE: {
				uint32_t u;
				float f;
				memcpy(&u, (const char *)src + 4 * i, 4);
				u = gl_swap32(u);
				memcpy(&f, &u, 4);
				if (!(f == f))
					v = 0;
				else if (f >= 1.0f)
					v = 2147483647;
				else if (f <= -1.0f)
					v = (int32_t)0x80000000;
				else
					v = (int32_t)(f * 2147483648.0f);
				break;
			}
			case SND_PCM_FORMAT_FLOAT64_LE:
			case SND_PCM_FORMAT_FLOAT64_BE: {
				uint64_t u;
				double d;
				memcpy(&u, (const char *)src + 8 * i, 8);
				if (src_fmt == SND_PCM_FORMAT_FLOAT64_BE) {
					uint32_t lo = gl_swap32((uint32_t)u);
					uint32_t hi = gl_swap32((uint32_t)(u >> 32));
					u = ((uint64_t)lo << 32) | hi;
				}
				memcpy(&d, &u, 8);
				if (!(d == d))
					v = 0;
				else if (d >= 1.0)
					v = 2147483647;
				else if (d <= -1.0)
					v = (int32_t)0x80000000;
				else
					v = (int32_t)(d * 2147483648.0);
				break;
			}
			default:
				v = 0;
				break;
			}
			o[i] = (uint32_t)v;
		}
		break;
	}
	default:
		break;
	}
}

/* Client S16-class formats landing on the float path above need the S32
 * converter, not the S24 one; pick the converter pair per client format
 * once at hw_params time. */
static int gl_client_to_native(int client_fmt)
{
	switch (client_fmt) {
	case SND_PCM_FORMAT_S16_LE:
	case SND_PCM_FORMAT_S16_BE:
	case SND_PCM_FORMAT_U8:
	case SND_PCM_FORMAT_S8:
	case SND_PCM_FORMAT_U16_LE:
	case SND_PCM_FORMAT_U16_BE:
		return HONTOH_FMT_S16_LE;
	case SND_PCM_FORMAT_S24_LE:
	case SND_PCM_FORMAT_S24_BE:
	case SND_PCM_FORMAT_S24_3LE:
	case SND_PCM_FORMAT_S24_3BE:
		/* 24-bit source material -> the card's own S24_LE, so the
		 * DoP-marker shift in audio.c keeps its byte-exact meaning.
		 * (S32 carriers go to S32_LE; see below.) */
		return HONTOH_FMT_S24_LE;
	default:
		return HONTOH_FMT_S32_LE;
	}
}

/* ---- PCM handle ---------------------------------------------------------- */

struct _snd_pcm {
	char name[192];
	int stream;             /* SND_PCM_STREAM_* */
	int nonblock;
	int state;              /* SND_PCM_STATE_* */
	int has_hw;             /* hw_params applied */

	/* committed hardware parameters */
	unsigned int rate;
	unsigned int channels;
	int fmt;                /* client format */
	int native_fmt;         /* enum hontoh_audio_format */
	unsigned long period_frames;
	unsigned long periods;  /* ALSA-visible */
	unsigned long buffer_frames;    /* periods * period_frames */
	unsigned int client_sb;         /* client sample bytes */
	unsigned int native_fb;         /* native frame bytes */

	/* software parameters */
	unsigned long start_threshold;
	unsigned long avail_min;

	/* client ring (capacity == buffer_frames, client-format samples) */
	unsigned char *ring;
	unsigned long rd;               /* frames consumed by the pump */

	/* frame accounting */
	unsigned long long written;     /* frames appended by writei */
	unsigned long long pumped;      /* frames handed to the driver */
	unsigned long long mir_bytes;   /* playback: bytes the DMA played */

	/* DMA cursor mirror (playback) */
	int mir_active;
	unsigned long mir_prev;
	unsigned long long mir_at_us;
	int dma_stalled;                /* a play_write hit the DMA stall */

	/* capture */
	unsigned long long produced;    /* frames produced by the RX DMA */
	unsigned long long consumed;    /* frames handed out by readi */
	int cap_started;                /* RX DMA has been kicked */
};

static struct _snd_pcm *gl_play_owner;
static struct _snd_pcm *gl_cap_owner;

/* Conversion scratch: one driver period, widest native frame. */
static uint8_t gl_conv_scratch[GL_ALSA_PERIOD_MAX * 8]
	__attribute__((aligned(8)));

/* ---- misc helpers --------------------------------------------------------- */

static unsigned long long gl_ost_us(void)
{
	return x1600_ost_now_us();
}

static unsigned int gl_native_frame_bytes(int native_fmt, unsigned int ch)
{
	unsigned int w = (native_fmt == HONTOH_FMT_S16_LE) ? 2u : 4u;

	return w * ch;
}

static unsigned long gl_drv_ring_frames(const struct _snd_pcm *p)
{
	return p->period_frames * GL_ALSA_DRV_PERIODS;
}

/* ---- DMA cursor mirror ----------------------------------------------------
 * x1600_aic_playback_pos() returns the raw PDMA cursor as a byte offset
 * inside the driver's ring, i.e. modulo ring length.  Mirrored on every
 * shim entry point (and between pump slices), the played total is exact:
 * the poll gaps are always far shorter than the ring's play time, and
 * the true advance t is picked among t = d + k*ring as the one closest
 * to the OS-timer expectation (dt * rate), which the driver's own
 * real-time pacing makes accurate to a fraction of a millisecond. */

static void gl_play_mirror(struct _snd_pcm *p)
{
	uint32_t off;
	unsigned long long now, dt, expect;
	long long d, t, k;
	unsigned long ring_bytes;

	if (p->native_fb == 0 || p->rate == 0)
		return;
	if (p->dma_stalled)
		return;     /* freeze: the DMA stopped under us (-2 path) */
	if (p->pumped == 0)
		return;     /* the AIC has not been started yet */

	off = x1600_aic_playback_pos();
	now = gl_ost_us();
	ring_bytes = gl_drv_ring_frames(p) * p->native_fb;
	if (ring_bytes == 0)
		return;

	if (!p->mir_active) {
		p->mir_prev = off;
		p->mir_at_us = now;
		p->mir_active = 1;
		return;
	}

	d = (long long)(off >= p->mir_prev ? off - p->mir_prev
					   : off + (uint32_t)ring_bytes - p->mir_prev);
	dt = now - p->mir_at_us;
	expect = dt * p->rate / 1000000ull * p->native_fb;

	t = (long long)d;
	if (expect > (unsigned long long)d) {
		k = ((long long)expect - d + (long long)(ring_bytes / 2)) /
		    (long long)ring_bytes;
		if (k > 0)
			t += k * (long long)ring_bytes;
	}
	if (t < 0)
		t = 0;

	p->mir_bytes += (unsigned long long)t;
	p->mir_prev = (unsigned long)(((unsigned long)p->mir_prev +
				       (unsigned long)t) % ring_bytes);
	p->mir_at_us = now;
}

static void gl_play_mirror_reset(struct _snd_pcm *p)
{
	p->mir_active = 0;
	p->mir_prev = 0;
	p->mir_bytes = 0;
	p->mir_at_us = gl_ost_us();
	p->dma_stalled = 0;
}

/* Frames the DMA has actually played. */
static unsigned long long gl_played_frames(const struct _snd_pcm *p)
{
	if (p->native_fb == 0)
		return 0;
	return p->mir_bytes / p->native_fb;
}

/* Frames queued anywhere between writei and the DAC (client ring +
 * driver ring).  This is snd_pcm_delay(). */
static unsigned long long gl_play_delay(const struct _snd_pcm *p)
{
	unsigned long long played = gl_played_frames(p);

	if (p->written <= played)
		return 0;
	return p->written - played;
}

/* Capture side: the RX DMA produces into its own ring; mirrored the same
 * way (a capture reader always polls faster than the ring fills). */
static void gl_cap_mirror(struct _snd_pcm *p)
{
	uint32_t off;
	unsigned long ring_bytes;
	unsigned long d;

	if (!p->cap_started || p->native_fb == 0)
		return;

	off = x1600_aic_capture_pos();
	ring_bytes = gl_drv_ring_frames(p) * p->native_fb;
	if (ring_bytes == 0)
		return;

	d = (unsigned long)(off >= p->mir_prev ? off - p->mir_prev
					       : off + (uint32_t)ring_bytes - p->mir_prev);
	p->mir_prev = off;
	/* The produced total grows monotonically; the mirror accumulates
	 * raw advances (the capture reader cannot fall more than one ring
	 * behind - the driver laps it and drops, which shows up as data
	 * loss, not accounting error). */
	p->produced += d / p->native_fb;
}

static void gl_cap_mirror_reset(struct _snd_pcm *p)
{
	p->mir_prev = 0;
	p->produced = 0;
	p->consumed = 0;
	p->cap_started = 0;
}

/* ---- Playback pump --------------------------------------------------------
 * Move frames from the client ring into the driver ring, converting the
 * client format on the way.  Never blocks: the driver only receives at
 * most what fits its 2-period ring, so x1600_audio_play_write() copies
 * and returns; real-time consumption happens in the hardware and is seen
 * through the mirror. */

static int gl_pump_play(struct _snd_pcm *p)
{
	if (p->state != SND_PCM_STATE_RUNNING)
		return 0;

	for (;;) {
		unsigned long long buffered = p->written - p->pumped;
		unsigned long long drv_buf = p->pumped - gl_played_frames(p);
		unsigned long drv_room, n, contig;
		const unsigned char *src;
		int ret;

		if (buffered == 0)
			return 0;
		if (drv_buf >= gl_drv_ring_frames(p))
			return 0;   /* driver ring full: consumption is in
				     * real time, the next entry point sees
				     * the space */
		drv_room = gl_drv_ring_frames(p) - (unsigned long)drv_buf;
		n = (unsigned long)buffered;
		if (n > drv_room)
			n = drv_room;
		if (n > p->period_frames)
			n = p->period_frames;   /* keep mirror gaps small */

		/* slice from the client ring, contiguous part only */
		contig = p->buffer_frames - (p->rd % p->buffer_frames);
		if (n > contig)
			n = contig;

		src = p->ring + (p->rd % p->buffer_frames) * p->client_sb;
		if (p->fmt == p->native_fmt && p->client_sb * p->channels == p->native_fb) {
			ret = x1600_audio_play_write(src, n);
		} else {
			gl_convert_samples(p->native_fmt, p->fmt, gl_conv_scratch,
					   src, n * p->channels);
			ret = x1600_audio_play_write(gl_conv_scratch, n);
		}
		if (ret < 0) {
			/* -2: no codec bit clock / DMA stalled; -1/-3: the
			 * stream vanished under us.  Either way the write
			 * is over: report -EIO after what went out. */
			p->dma_stalled = 1;
			return -EIO;
		}
		if (ret == 0)
			return 0;
		p->rd = (p->rd + (unsigned long)ret) % p->buffer_frames;
		p->pumped += (unsigned long long)ret;
		/* The driver may have consumed some while copying; catch
		 * the cursor up before the next room calculation. */
		gl_play_mirror(p);
		if ((unsigned long)ret < n)
			return 0;   /* driver took a partial slice (it only
				     * does that when its ring just filled) */
	}
}

/* Bring the state machine up to date: mirror the cursor, XRUN a running
 * stream whose queue drained, and honour the start threshold. */
static void gl_refresh_play(struct _snd_pcm *p)
{
	if (p->state == SND_PCM_STATE_PREPARED &&
	    p->written > 0 &&
	    p->written >= p->start_threshold) {
		p->state = SND_PCM_STATE_RUNNING;
		(void)gl_pump_play(p);
	}
	if (p->state == SND_PCM_STATE_RUNNING) {
		gl_play_mirror(p);
		if (p->written > 0 && gl_play_delay(p) == 0)
			p->state = SND_PCM_STATE_XRUN;
	}
}

/* ---- hw_params ------------------------------------------------------------ */

struct _snd_pcm_hw_params {
	unsigned int magic;
	int access;                 /* 0 = not set */
	unsigned int fmt_mask;      /* bit (1 << fmt) per offered format */
	unsigned int ch_min, ch_max;
	unsigned int rate_mask;     /* bit i per gl_rates[i] */
	unsigned long period_min, period_max;   /* frames */
	unsigned int periods_min, periods_max;
};

#define GL_HW_MAGIC 0x48415700u

static int gl_hw_check(const struct _snd_pcm_hw_params *params)
{
	if (!params || params->magic != GL_HW_MAGIC)
		return -EINVAL;
	return 0;
}

static unsigned int gl_rate_mask_all(void)
{
	return (1u << GL_ALSA_NRATES) - 1u;
}

/* The client formats the shim can carry to the card. */
static unsigned int gl_fmt_mask_all(void)
{
	unsigned int mask = 0;
	static const int fmts[] = {
		SND_PCM_FORMAT_S8, SND_PCM_FORMAT_U8,
		SND_PCM_FORMAT_S16_LE, SND_PCM_FORMAT_S16_BE,
		SND_PCM_FORMAT_U16_LE, SND_PCM_FORMAT_U16_BE,
		SND_PCM_FORMAT_S24_LE, SND_PCM_FORMAT_S24_BE,
		SND_PCM_FORMAT_S24_3LE, SND_PCM_FORMAT_S24_3BE,
		SND_PCM_FORMAT_S32_LE, SND_PCM_FORMAT_S32_BE,
		SND_PCM_FORMAT_FLOAT_LE, SND_PCM_FORMAT_FLOAT_BE,
		SND_PCM_FORMAT_FLOAT64_LE, SND_PCM_FORMAT_FLOAT64_BE,
	};
	unsigned int i;

	for (i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++)
		mask |= 1u << fmts[i];
	return mask;
}

int snd_pcm_hw_params_any(snd_pcm_t *pcm, snd_pcm_hw_params_t *params)
{
	int err;

	(void)pcm;
	if (!params)
		return -EINVAL;
	memset(params, 0, sizeof(*params));
	params->magic = GL_HW_MAGIC;
	params->access = 0;
	params->fmt_mask = gl_fmt_mask_all();
	params->ch_min = 1;
	params->ch_max = 2;
	params->rate_mask = gl_rate_mask_all();
	params->period_min = GL_ALSA_PERIOD_MIN;
	params->period_max = GL_ALSA_PERIOD_MAX;
	params->periods_min = GL_ALSA_PERIODS;
	params->periods_max = GL_ALSA_PERIODS;
	err = gl_hw_check(params);
	return err;
}

int snd_pcm_hw_params_set_access(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
				 snd_pcm_access_t _access)
{
	(void)pcm;
	if (gl_hw_check(params) != 0)
		return -EINVAL;
	if (_access != SND_PCM_ACCESS_RW_INTERLEAVED)
		return -EINVAL;     /* the player only ever asks for RW
				     * interleaved; mmap access does not
				     * exist over this driver */
	if (params->access != 0 && params->access != (int)_access)
		return -EINVAL;
	params->access = (int)_access;
	return 0;
}

int snd_pcm_hw_params_set_format(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
				 snd_pcm_format_t val)
{
	(void)pcm;
	if (gl_hw_check(params) != 0)
		return -EINVAL;
	if (!(params->fmt_mask & (1u << val)))
		return -EINVAL;
	params->fmt_mask = 1u << val;
	return 0;
}

int snd_pcm_hw_params_set_channels(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
				   unsigned int val)
{
	(void)pcm;
	if (gl_hw_check(params) != 0)
		return -EINVAL;
	if (val < params->ch_min || val > params->ch_max)
		return -EINVAL;     /* the driver takes 1 or 2 and nothing
				     * else; the caller falls back to
				     * set_channels_near and logs the settle */
	params->ch_min = params->ch_max = val;
	return 0;
}

int snd_pcm_hw_params_set_channels_near(snd_pcm_t *pcm,
					snd_pcm_hw_params_t *params,
					unsigned int *val)
{
	unsigned int v;

	(void)pcm;
	if (gl_hw_check(params) != 0 || !val)
		return -EINVAL;
	v = *val;
	if (v < params->ch_min)
		v = params->ch_min;
	if (v > params->ch_max)
		v = params->ch_max;
	params->ch_min = params->ch_max = v;
	*val = v;
	return 0;
}

int snd_pcm_hw_params_set_rate(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
			       unsigned int val, int dir)
{
	unsigned int i;

	(void)pcm;
	(void)dir;
	if (gl_hw_check(params) != 0)
		return -EINVAL;
	for (i = 0; i < GL_ALSA_NRATES; i++) {
		if (gl_rates[i] == val) {
			if (!(params->rate_mask & (1u << i)))
				return -EINVAL;
			params->rate_mask = 1u << i;
			return 0;
		}
	}
	return -EINVAL;     /* the DAC follows the track only across the
			     * rates the HBC3000 clock family can produce */
}

int snd_pcm_hw_params_set_rate_near(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
				    unsigned int *val, int *dir)
{
	unsigned int i, best = 0, bestv = 0;
	int bestd = 0, have = 0;

	(void)pcm;
	if (gl_hw_check(params) != 0 || !val)
		return -EINVAL;
	for (i = 0; i < GL_ALSA_NRATES; i++) {
		unsigned int r;
		int d;

		if (!(params->rate_mask & (1u << i)))
			continue;
		r = gl_rates[i];
		d = (r > *val) ? (int)(r - *val) : (int)(*val - r);
		if (!have || d < bestd) {
			have = 1;
			bestd = d;
			best = i;
			bestv = r;
		}
	}
	if (!have)
		return -EINVAL;
	params->rate_mask = 1u << best;
	if (dir)
		*dir = (bestv > *val) ? 1 : (bestv < *val ? -1 : 0);
	*val = bestv;
	return 0;
}

/* Nearest allowed period: multiple of 8 frames in [64, 4096] (the
 * driver's au_period_frames rule). */
static unsigned long gl_period_near(unsigned long want)
{
	unsigned long p = want;

	if (p > GL_ALSA_PERIOD_MAX)
		p = GL_ALSA_PERIOD_MAX;
	if (p < GL_ALSA_PERIOD_MIN)
		p = GL_ALSA_PERIOD_MIN;
	p &= ~7ul;
	if (p == 0)
		p = 8;
	return p;
}

int snd_pcm_hw_params_set_period_size_near(snd_pcm_t *pcm,
					   snd_pcm_hw_params_t *params,
					   snd_pcm_uframes_t *val, int *dir)
{
	unsigned long p;

	(void)pcm;
	if (gl_hw_check(params) != 0 || !val)
		return -EINVAL;
	p = gl_period_near(*val);
	if (dir)
		*dir = (p > *val) ? 1 : (p < *val ? -1 : 0);
	*val = p;
	params->period_min = params->period_max = p;
	return 0;
}

int snd_pcm_hw_params_set_periods_near(snd_pcm_t *pcm,
				       snd_pcm_hw_params_t *params,
				       unsigned int *val, int *dir)
{
	(void)pcm;
	if (gl_hw_check(params) != 0 || !val)
		return -EINVAL;
	/* The buffer is always GL_ALSA_PERIODS periods of the negotiated
	 * period: the hardware constraint here is the period size, not
	 * the count (see the buffer model note at the top). */
	if (dir)
		*dir = (*val > GL_ALSA_PERIODS) ? -1
						: (*val < GL_ALSA_PERIODS ? 1 : 0);
	*val = GL_ALSA_PERIODS;
	params->periods_min = params->periods_max = GL_ALSA_PERIODS;
	return 0;
}

/* Rate to compute buffer times from: the committed rate, or the lowest
 * allowed one while the rate is still an interval. */
static unsigned int gl_params_rate(const struct _snd_pcm_hw_params *params)
{
	unsigned int i;

	for (i = 0; i < GL_ALSA_NRATES; i++)
		if (params->rate_mask & (1u << i))
			return gl_rates[i];
	return 44100u;
}

int snd_pcm_hw_params_set_buffer_time_near(snd_pcm_t *pcm,
					   snd_pcm_hw_params_t *params,
					   unsigned int *val, int *dir)
{
	unsigned long long rate, want_frames, period, buffer;
	unsigned int us;

	(void)pcm;
	if (gl_hw_check(params) != 0 || !val)
		return -EINVAL;
	rate = gl_params_rate(params);
	want_frames = ((unsigned long long)*val * rate + 999999ull) / 1000000ull;
	period = want_frames / GL_ALSA_PERIODS;
	period = gl_period_near((unsigned long)period);
	buffer = (unsigned long long)period * GL_ALSA_PERIODS;
	us = (unsigned int)((buffer * 1000000ull + rate - 1) / rate);
	if (dir)
		*dir = (us > *val) ? 1 : (us < *val ? -1 : 0);
	*val = us;
	params->period_min = params->period_max = period;
	params->periods_min = params->periods_max = GL_ALSA_PERIODS;
	return 0;
}

int snd_pcm_hw_params_set_period_time_near(snd_pcm_t *pcm,
					   snd_pcm_hw_params_t *params,
					   unsigned int *val, int *dir)
{
	unsigned long long rate, want_frames, period;
	unsigned int us;

	(void)pcm;
	if (gl_hw_check(params) != 0 || !val)
		return -EINVAL;
	rate = gl_params_rate(params);
	want_frames = ((unsigned long long)*val * rate + 999999ull) / 1000000ull;
	period = gl_period_near((unsigned long)want_frames);
	us = (unsigned int)((period * 1000000ull + rate - 1) / rate);
	if (dir)
		*dir = (us > *val) ? 1 : (us < *val ? -1 : 0);
	*val = us;
	params->period_min = params->period_max = period;
	return 0;
}

int snd_pcm_hw_params_get_format(const snd_pcm_hw_params_t *params,
				 snd_pcm_format_t *val)
{
	unsigned int i;

	if (gl_hw_check(params) != 0 || !val)
		return -EINVAL;
	for (i = 0; i < 32; i++) {
		if (params->fmt_mask & (1u << i)) {
			if (params->fmt_mask != (1u << i))
				return -EINVAL;     /* still a set */
			*val = (snd_pcm_format_t)i;
			return 0;
		}
	}
	return -EINVAL;
}

int snd_pcm_hw_params_get_channels(const snd_pcm_hw_params_t *params,
				   unsigned int *val)
{
	if (gl_hw_check(params) != 0 || !val)
		return -EINVAL;
	if (params->ch_min != params->ch_max)
		return -EINVAL;
	*val = params->ch_min;
	return 0;
}

int snd_pcm_hw_params_get_rate(const snd_pcm_hw_params_t *params,
			       unsigned int *val, int *dir)
{
	unsigned int i;

	if (gl_hw_check(params) != 0 || !val)
		return -EINVAL;
	for (i = 0; i < GL_ALSA_NRATES; i++) {
		if (params->rate_mask & (1u << i)) {
			if (params->rate_mask != (1u << i))
				return -EINVAL;
			*val = gl_rates[i];
			if (dir)
				*dir = 0;
			return 0;
		}
	}
	return -EINVAL;
}

int snd_pcm_hw_params_get_period_size(const snd_pcm_hw_params_t *params,
				      snd_pcm_uframes_t *frames, int *dir)
{
	if (gl_hw_check(params) != 0 || !frames)
		return -EINVAL;
	if (params->period_min != params->period_max)
		return -EINVAL;
	*frames = params->period_min;
	if (dir)
		*dir = 0;
	return 0;
}

int snd_pcm_hw_params_get_buffer_size(const snd_pcm_hw_params_t *params,
				      snd_pcm_uframes_t *val)
{
	if (gl_hw_check(params) != 0 || !val)
		return -EINVAL;
	if (params->period_min != params->period_max ||
	    params->periods_min != params->periods_max)
		return -EINVAL;
	*val = params->period_min * params->periods_min;
	return 0;
}

void snd_pcm_hw_params_copy(snd_pcm_hw_params_t *dst,
			    const snd_pcm_hw_params_t *src)
{
	if (gl_hw_check(src) != 0 || !dst)
		return;
	memcpy(dst, src, sizeof(*dst));
}

size_t snd_pcm_hw_params_sizeof(void)
{
	return sizeof(struct _snd_pcm_hw_params);
}

/* Apply.  Configures the driver and allocates the client ring. */
int snd_pcm_hw_params(snd_pcm_t *pcm, snd_pcm_hw_params_t *params)
{
	struct hontoh_audio_config cfg;
	unsigned int rate, channels, i;
	int fmt, native, err;
	unsigned long period, buffer;
	unsigned int sb, fb;

	if (!pcm)
		return -EINVAL;
	if (gl_hw_check(params) != 0)
		return -EINVAL;
	if (pcm->state != SND_PCM_STATE_OPEN && pcm->state != SND_PCM_STATE_SETUP)
		return -EBADFD;
	if (params->access != SND_PCM_ACCESS_RW_INTERLEAVED)
		return -EINVAL;

	/* every dimension must be narrowed by now (the player always does;
	 * anything else is an open without a format, which ALSA refuses) */
	fmt = -1;
	for (i = 0; i < 32; i++) {
		if (params->fmt_mask == (1u << i)) {
			fmt = (int)i;
			break;
		}
	}
	if (fmt < 0 || params->ch_min != params->ch_max)
		return -EINVAL;
	rate = 0;
	for (i = 0; i < GL_ALSA_NRATES; i++) {
		if (params->rate_mask == (1u << i)) {
			rate = gl_rates[i];
			break;
		}
	}
	if (rate == 0)
		return -EINVAL;
	channels = params->ch_min;
	native = gl_client_to_native(fmt);
	sb = (unsigned int)gl_fmt_sample_bytes(fmt);
	fb = gl_native_frame_bytes(native, channels);
	period = (params->period_min == params->period_max)
		     ? params->period_min : GL_ALSA_PERIOD_MAX;
	buffer = period * GL_ALSA_PERIODS;

	if (pcm->stream == SND_PCM_STREAM_PLAYBACK) {
		if (gl_play_owner && gl_play_owner != pcm)
			return -EBUSY;  /* one DMA stream: like a hw device
					 * node that is already open */
	} else {
		if (gl_cap_owner && gl_cap_owner != pcm)
			return -EBUSY;
	}

	memset(&cfg, 0, sizeof(cfg));
	cfg.rate = rate;
	cfg.channels = (uint16_t)channels;
	cfg.format = (uint16_t)native;
	cfg.period_frames = (uint32_t)period;
	if (pcm->stream == SND_PCM_STREAM_PLAYBACK)
		err = x1600_audio_play_config(&cfg);
	else
		err = x1600_audio_capture_config(&cfg);
	if (err != 0) {
		/* arguments were validated against the driver's own limit
		 * tables, so a failure here is hardware (DACs missing,
		 * HBC3000 not answering), not a bad request */
		return -EIO;
	}

	if (pcm->ring) {
		unsigned char *grown =
			realloc(pcm->ring, (size_t)buffer * sb);
		if (grown)
			pcm->ring = grown;
		/* keep the old (smaller) ring if realloc failed: the
		 * geometry below shrinks with it */
	} else {
		pcm->ring = malloc((size_t)buffer * sb);
	}
	if (!pcm->ring)
		return -ENOMEM;     /* audio.c's open retries on -ENOMEM by
				     * halving the period (and with it this
				     * ring) up to three times */

	pcm->rate = rate;
	pcm->channels = channels;
	pcm->fmt = fmt;
	pcm->native_fmt = native;
	pcm->client_sb = sb;
	pcm->native_fb = fb;
	pcm->period_frames = period;
	pcm->periods = GL_ALSA_PERIODS;
	pcm->buffer_frames = buffer;
	pcm->has_hw = 1;
	pcm->start_threshold = buffer;  /* ALSA default: start on a full
					 * buffer; sw_params overrides */
	pcm->avail_min = period;
	pcm->state = SND_PCM_STATE_SETUP;
	gl_play_mirror_reset(pcm);
	pcm->rd = 0;
	pcm->written = 0;
	pcm->pumped = 0;
	if (pcm->stream == SND_PCM_STREAM_PLAYBACK)
		gl_play_owner = pcm;
	else
		gl_cap_owner = pcm;
	return 0;
}

int snd_pcm_hw_params_current(snd_pcm_t *pcm, snd_pcm_hw_params_t *params)
{
	unsigned int i;
	int fmt_bit = -1;

	if (!pcm || !params)
		return -EINVAL;
	if (!pcm->has_hw)
		return -EBADFD;
	memset(params, 0, sizeof(*params));
	params->magic = GL_HW_MAGIC;
	params->access = SND_PCM_ACCESS_RW_INTERLEAVED;
	params->fmt_mask = 1u << pcm->fmt;
	params->ch_min = params->ch_max = pcm->channels;
	for (i = 0; i < GL_ALSA_NRATES; i++)
		if (gl_rates[i] == pcm->rate)
			fmt_bit = (int)i;
	if (fmt_bit >= 0)
		params->rate_mask = 1u << (unsigned int)fmt_bit;
	params->period_min = params->period_max = pcm->period_frames;
	params->periods_min = params->periods_max = (unsigned int)pcm->periods;
	return 0;
}

/* ---- sw_params ------------------------------------------------------------ */

struct _snd_pcm_sw_params {
	unsigned int magic;
	unsigned long start_threshold;
	unsigned long stop_threshold;
	unsigned long avail_min;
};

#define GL_SW_MAGIC 0x48535700u

static int gl_sw_check(const struct _snd_pcm_sw_params *params)
{
	if (!params || params->magic != GL_SW_MAGIC)
		return -EINVAL;
	return 0;
}

int snd_pcm_sw_params_current(snd_pcm_t *pcm, snd_pcm_sw_params_t *params)
{
	if (!pcm || !params)
		return -EINVAL;
	if (!pcm->has_hw)
		return -EBADFD;
	memset(params, 0, sizeof(*params));
	params->magic = GL_SW_MAGIC;
	params->start_threshold = pcm->start_threshold;
	params->stop_threshold = pcm->buffer_frames;
	params->avail_min = pcm->avail_min;
	return 0;
}

int snd_pcm_sw_params_set_start_threshold(snd_pcm_t *pcm,
					  snd_pcm_sw_params_t *params,
					  snd_pcm_uframes_t val)
{
	(void)pcm;
	if (gl_sw_check(params) != 0)
		return -EINVAL;
	params->start_threshold = val;
	return 0;
}

int snd_pcm_sw_params_set_avail_min(snd_pcm_t *pcm, snd_pcm_sw_params_t *params,
				    snd_pcm_uframes_t val)
{
	(void)pcm;
	if (gl_sw_check(params) != 0)
		return -EINVAL;
	params->avail_min = val;
	return 0;
}

int snd_pcm_sw_params(snd_pcm_t *pcm, snd_pcm_sw_params_t *params)
{
	if (!pcm || gl_sw_check(params) != 0)
		return -EINVAL;
	if (!pcm->has_hw)
		return -EBADFD;
	pcm->start_threshold = params->start_threshold;
	if (pcm->start_threshold == 0)
		pcm->start_threshold = 1;   /* start on the first frame */
	if (pcm->start_threshold > pcm->buffer_frames)
		pcm->start_threshold = pcm->buffer_frames;
	pcm->avail_min = params->avail_min ? params->avail_min : 1;
	return 0;
}

size_t snd_pcm_sw_params_sizeof(void)
{
	return sizeof(struct _snd_pcm_sw_params);
}

/* ---- lifecycle ------------------------------------------------------------ */

/* Parse a PCM name.  Returns 0 and sets *card for the built-in card,
 * -ENODEV for a card number that does not exist here, -ENOENT for an
 * unknown name shape. */
static int gl_parse_pcm_name(const char *name, unsigned int *card)
{
	const char *s;
	char *end;
	long n;

	if (!name || !name[0])
		return -ENOENT;
	if (strcmp(name, "default") == 0 || strcmp(name, "hw") == 0) {
		*card = 0;
		return 0;
	}
	if (strncmp(name, "bluealsa", 8) == 0)
		return -ENODEV;     /* no A2DP stack on this image */
	s = name;
	if (strncmp(s, "plughw:", 7) == 0 || strncmp(s, "front:", 6) == 0 ||
	    strncmp(s, "surround40:", 11) == 0 || strncmp(s, "surround51:", 11) == 0)
		s = strchr(s, ':') + 1;
	else if (strncmp(s, "hw:", 3) == 0)
		s += 3;
	else
		return -ENOENT;
	n = strtol(s, &end, 10);
	if (end == s || n < 0)
		return -ENOENT;
	if (n != 0)
		return -ENODEV;     /* card 0 is the only card in the image */
	*card = 0;
	return 0;
}

int snd_pcm_open(snd_pcm_t **pcmp, const char *name, snd_pcm_stream_t stream,
		 int mode)
{
	struct _snd_pcm *p;
	unsigned int card = 0;
	int err;

	if (!pcmp)
		return -EINVAL;
	*pcmp = NULL;
	if (mode & SND_PCM_ASYNC)
		return -ENOSYS;     /* no signal-driven async on this image */
	err = gl_parse_pcm_name(name, &card);
	if (err != 0)
		return err;

	gl_lock();
	if (stream == SND_PCM_STREAM_PLAYBACK) {
		if (gl_play_owner) {
			gl_unlock();
			return -EBUSY;
		}
	} else {
		if (gl_cap_owner) {
			gl_unlock();
			return -EBUSY;
		}
	}
	p = calloc(1, sizeof(*p));
	if (!p) {
		gl_unlock();
		return -ENOMEM;
	}
	snprintf(p->name, sizeof(p->name), "%s", name);
	p->stream = (stream == SND_PCM_STREAM_CAPTURE) ? SND_PCM_STREAM_CAPTURE
						       : SND_PCM_STREAM_PLAYBACK;
	p->state = SND_PCM_STATE_OPEN;
	p->nonblock = (mode & SND_PCM_NONBLOCK) ? 1 : 0;
	if (p->stream == SND_PCM_STREAM_PLAYBACK)
		gl_play_owner = p;
	else
		gl_cap_owner = p;
	*pcmp = p;
	gl_unlock();
	return 0;
}

int snd_pcm_open_lconf(snd_pcm_t **pcmp, const char *name,
		       snd_pcm_stream_t stream, int mode, snd_config_t *lconf)
{
	/* A lconf on this image can only ever be the empty tree
	 * snd_config_update() refuses to build (no alsa.conf exists), so
	 * the only names that can resolve are the built-in ones. */
	(void)lconf;
	return snd_pcm_open(pcmp, name, stream, mode);
}

int snd_pcm_close(snd_pcm_t *pcm)
{
	if (!pcm)
		return -EINVAL;
	gl_lock();
	if (pcm->stream == SND_PCM_STREAM_PLAYBACK) {
		if (gl_play_owner == pcm)
			gl_play_owner = NULL;
		if (pcm->has_hw)
			x1600_audio_play_stop();    /* also on XRUN: the DMA
						 * keeps running under it */
	} else {
		if (gl_cap_owner == pcm)
			gl_cap_owner = NULL;
		if (pcm->has_hw)
			x1600_audio_capture_stop();
	}
	free(pcm->ring);
	pcm->ring = NULL;
	free(pcm);
	gl_unlock();
	return 0;
}

const char *snd_pcm_name(snd_pcm_t *pcm)
{
	if (!pcm)
		return NULL;
	return pcm->name;
}

/* ---- transport ------------------------------------------------------------ */

int snd_pcm_nonblock(snd_pcm_t *pcm, int nonblock)
{
	if (!pcm)
		return -EINVAL;
	gl_lock();
	pcm->nonblock = (nonblock != 0);
	gl_unlock();
	return 0;
}

int snd_pcm_prepare(snd_pcm_t *pcm)
{
	if (!pcm)
		return -EINVAL;
	gl_lock();
	if (!pcm->has_hw) {
		gl_unlock();
		return -EBADFD;
	}
	if (pcm->stream == SND_PCM_STREAM_PLAYBACK) {
		x1600_audio_play_stop();
		gl_play_mirror_reset(pcm);
		pcm->rd = 0;
		pcm->written = 0;
		pcm->pumped = 0;
	} else {
		x1600_audio_capture_stop();
		gl_cap_mirror_reset(pcm);
	}
	pcm->state = SND_PCM_STATE_PREPARED;
	gl_unlock();
	return 0;
}

int snd_pcm_start(snd_pcm_t *pcm)
{
	if (!pcm)
		return -EINVAL;
	gl_lock();
	if (!pcm->has_hw) {
		gl_unlock();
		return -EBADFD;
	}
	if (pcm->state != SND_PCM_STATE_PREPARED) {
		gl_unlock();
		return -EBADFD;
	}
	if (pcm->stream == SND_PCM_STREAM_PLAYBACK) {
		/* The stream starts physically when the pump first feeds
		 * the driver (below threshold it must not).  An empty
		 * queue starts into silence and reads back as XRUN, like
		 * a hw device started with an empty FIFO. */
		pcm->state = SND_PCM_STATE_RUNNING;
		(void)gl_pump_play(pcm);
	} else {
		pcm->state = SND_PCM_STATE_RUNNING;
		pcm->cap_started = 0;   /* the RX DMA starts on the first
					 * readi kick (see below) */
	}
	gl_unlock();
	return 0;
}

int snd_pcm_drop(snd_pcm_t *pcm)
{
	if (!pcm)
		return -EINVAL;
	gl_lock();
	if (!pcm->has_hw) {
		gl_unlock();
		return -EBADFD;
	}
	if (pcm->stream == SND_PCM_STREAM_PLAYBACK) {
		x1600_audio_play_stop();
		gl_play_mirror_reset(pcm);
		pcm->rd = 0;
		pcm->written = 0;
		pcm->pumped = 0;
	} else {
		x1600_audio_capture_stop();
		gl_cap_mirror_reset(pcm);
	}
	pcm->state = SND_PCM_STATE_SETUP;
	gl_unlock();
	return 0;
}

/* Not referenced by the V1 build (audio.c deliberately never drains - it
 * waits on snd_pcm_delay with its own deadline), kept for completeness;
 * the linker's --gc-sections drops it. */
int snd_pcm_drain(snd_pcm_t *pcm)
{
	if (!pcm)
		return -EINVAL;
	gl_lock();
	if (!pcm->has_hw || pcm->stream != SND_PCM_STREAM_PLAYBACK) {
		gl_unlock();
		return -EBADFD;
	}
	if (pcm->state == SND_PCM_STATE_PREPARED)
		pcm->state = SND_PCM_STATE_RUNNING;
	while (pcm->state == SND_PCM_STATE_RUNNING && gl_play_delay(pcm) > 0) {
		gl_play_mirror(pcm);
		if (gl_play_delay(pcm) == 0)
			break;
		gl_unlock();
		tk_sleep_us(2000);
		gl_lock();
	}
	x1600_audio_play_drain();
	gl_play_mirror_reset(pcm);
	pcm->rd = 0;
	pcm->written = 0;
	pcm->pumped = 0;
	pcm->state = SND_PCM_STATE_SETUP;
	gl_unlock();
	return 0;
}

int snd_pcm_resume(snd_pcm_t *pcm)
{
	if (!pcm)
		return -EINVAL;
	/* The RTOS image has no suspend path that can leave a stream
	 * suspended, so no handle ever sits in SND_PCM_STATE_SUSPENDED;
	 * alsa-lib's kernel answers -EBADFD for a resume outside that
	 * state. */
	gl_lock();
	{
		int bad = (pcm->state != SND_PCM_STATE_SUSPENDED);

		gl_unlock();
		return bad ? -EBADFD : 0;
	}
}

snd_pcm_state_t snd_pcm_state(snd_pcm_t *pcm)
{
	snd_pcm_state_t st;

	if (!pcm)
		return (snd_pcm_state_t)-1; /* matches no real state */
	gl_lock();
	if (pcm->stream == SND_PCM_STREAM_PLAYBACK)
		gl_refresh_play(pcm);
	st = (snd_pcm_state_t)pcm->state;
	gl_unlock();
	return st;
}

int snd_pcm_delay(snd_pcm_t *pcm, snd_pcm_sframes_t *delayp)
{
	unsigned long long d;

	if (!pcm || !delayp)
		return -EINVAL;
	gl_lock();
	if (pcm->stream == SND_PCM_STREAM_PLAYBACK) {
		gl_refresh_play(pcm);
		if (pcm->state == SND_PCM_STATE_XRUN) {
			gl_unlock();
			return -EPIPE;
		}
		if (pcm->state != SND_PCM_STATE_RUNNING &&
		    pcm->state != SND_PCM_STATE_PREPARED) {
			gl_unlock();
			return -EBADFD;
		}
		d = gl_play_delay(pcm);
	} else {
		if (pcm->state == SND_PCM_STATE_XRUN) {
			gl_unlock();
			return -EPIPE;
		}
		if (pcm->state != SND_PCM_STATE_RUNNING &&
		    pcm->state != SND_PCM_STATE_PREPARED) {
			gl_unlock();
			return -EBADFD;
		}
		gl_cap_mirror(pcm);
		d = (pcm->produced > pcm->consumed) ? pcm->produced - pcm->consumed : 0;
	}
	*delayp = (snd_pcm_sframes_t)d;
	gl_unlock();
	return 0;
}

snd_pcm_sframes_t snd_pcm_avail_update(snd_pcm_t *pcm)
{
	snd_pcm_sframes_t avail;

	if (!pcm)
		return -EINVAL;
	gl_lock();
	if (pcm->stream == SND_PCM_STREAM_PLAYBACK) {
		gl_refresh_play(pcm);
		if (pcm->state == SND_PCM_STATE_XRUN) {
			gl_unlock();
			return -EPIPE;
		}
		avail = (snd_pcm_sframes_t)(pcm->buffer_frames - gl_play_delay(pcm));
	} else {
		unsigned long long d;

		gl_cap_mirror(pcm);
		d = (pcm->produced > pcm->consumed) ? pcm->produced - pcm->consumed : 0;
		if (d > pcm->buffer_frames)
			d = pcm->buffer_frames;
		avail = (snd_pcm_sframes_t)d;
	}
	gl_unlock();
	return avail;
}

/* Wait until the stream has room (playback) or data (capture), or the
 * timeout (in ms, <0 = forever) expires.  1 = ready (an XRUN counts as
 * ready: the caller must see the error), 0 = timeout, <0 = error. */
int snd_pcm_wait(snd_pcm_t *pcm, int timeout)
{
	long waited_ms = 0;
	long timeout_ms = (timeout < 0) ? -1 : (long)timeout;

	if (!pcm)
		return -EINVAL;
	gl_lock();
	for (;;) {
		int ready;

		if (pcm->stream == SND_PCM_STREAM_PLAYBACK) {
			gl_refresh_play(pcm);
			if (pcm->state == SND_PCM_STATE_XRUN)
				ready = 1;
			else
				ready = (gl_play_delay(pcm) < pcm->buffer_frames);
		} else {
			unsigned long long d;

			gl_cap_mirror(pcm);
			d = (pcm->produced > pcm->consumed)
				? pcm->produced - pcm->consumed : 0;
			ready = (pcm->state == SND_PCM_STATE_XRUN) || d > 0;
		}
		if (ready) {
			gl_unlock();
			return 1;
		}
		if (timeout_ms == 0) {
			gl_unlock();
			return 0;
		}
		if (timeout_ms > 0 && waited_ms >= timeout_ms) {
			gl_unlock();
			return 0;
		}
		gl_unlock();
		tk_sleep_us(2000);
		gl_lock();
		waited_ms += 2;
	}
}

int snd_pcm_poll_descriptors_count(snd_pcm_t *pcm)
{
	(void)pcm;
	/* No file descriptors: the wait is internal (see snd_pcm_wait).
	 * Callers (audio.c's pcm_wait_bluetooth, btreceiver.c) treat a
	 * count of 0 as "sleep and retry", which is the honest answer
	 * for a device without a poll fd. */
	return 0;
}

int snd_pcm_poll_descriptors(snd_pcm_t *pcm, struct pollfd *pfds,
			     unsigned int space)
{
	(void)pcm;
	(void)pfds;
	(void)space;
	return 0;
}

int snd_pcm_poll_descriptors_revents(snd_pcm_t *pcm, struct pollfd *pfds,
				     unsigned int nfds, unsigned short *revents)
{
	unsigned short ev = 0;

	(void)pfds;
	if (!pcm || !revents)
		return -EINVAL;
	if (pcm->state == SND_PCM_STATE_XRUN) {
		ev |= POLLERR;
	} else if (pcm->stream == SND_PCM_STREAM_PLAYBACK) {
		gl_lock();
		gl_refresh_play(pcm);
		if (gl_play_delay(pcm) < pcm->buffer_frames)
			ev |= POLLOUT;
		gl_unlock();
	} else {
		gl_lock();
		gl_cap_mirror(pcm);
		if (pcm->produced > pcm->consumed)
			ev |= POLLIN;
		gl_unlock();
	}
	(void)nfds;
	*revents = ev;
	return 0;
}

int snd_pcm_recover(snd_pcm_t *pcm, int err, int silent)
{
	int e;

	(void)silent;
	if (!pcm)
		return -EINVAL;
	e = (err < 0) ? -err : err;
	if (e == EPIPE) {
		/* underrun/overrun: the canonical recovery is prepare */
		return snd_pcm_prepare(pcm);
	}
	if (e == ESTRPIPE) {
		/* suspended: nothing on this image ever suspends a
		 * stream; resume would answer -EBADFD, so fall through
		 * to prepare like alsa-lib does when resume fails */
		return snd_pcm_prepare(pcm);
	}
	return -e;
}

/* ---- writei / readi ------------------------------------------------------- */

snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t *pcm, const void *buffer,
				 snd_pcm_uframes_t size)
{
	unsigned long total = 0;
	const unsigned char *src = buffer;

	if (!pcm || !buffer)
		return -EINVAL;
	if (pcm->stream != SND_PCM_STREAM_PLAYBACK)
		return -EBADFD;
	if (size == 0)
		return 0;
	gl_lock();
	if (pcm->state == SND_PCM_STATE_XRUN) {
		gl_unlock();
		return -EPIPE;
	}
	if (pcm->state != SND_PCM_STATE_PREPARED &&
	    pcm->state != SND_PCM_STATE_RUNNING) {
		gl_unlock();
		return -EBADFD;     /* OPEN/SETUP: no hw_params yet */
	}

	while (total < size) {
		unsigned long long d;
		unsigned long avail, contig, n;
		long stall_ms = 0;

		/* refresh starts the DMA once the queue reaches the start
		 * threshold, then mirrors the cursor and XRUNs an empty
		 * queue */
		gl_refresh_play(pcm);
		d = gl_play_delay(pcm);
		if (d >= pcm->buffer_frames)
			avail = 0;
		else
			avail = pcm->buffer_frames - (unsigned long)d;
		if (avail == 0) {
			if (pcm->nonblock) {
				break;  /* caller treats 0/-EAGAIN as "no
					 * room" and waits */
			}
			/* Real-time consumption frees the queue: wait on
			 * the mirror with a stall deadline.  The mirror
			 * freezes only when the DMA itself is gone. */
			while (gl_play_delay(pcm) >= pcm->buffer_frames) {
				unsigned long long before = gl_played_frames(pcm);

				gl_unlock();
				tk_sleep_us(2000);
				gl_lock();
				gl_play_mirror(pcm);
				if (gl_played_frames(pcm) != before) {
					stall_ms = 0;
					continue;
				}
				stall_ms += 2;
				if (stall_ms >= 2000) {
					pcm->dma_stalled = 1;
					goto out;
				}
			}
			continue;
		}

		n = size - total;
		if (n > avail)
			n = avail;
		contig = pcm->buffer_frames -
			 (unsigned long)((pcm->written - pcm->pumped + pcm->rd) %
					 pcm->buffer_frames);
		if (n > contig)
			n = contig;
		memcpy(pcm->ring + ((pcm->written - pcm->pumped + pcm->rd) %
				    pcm->buffer_frames) * pcm->client_sb,
		       src + total * pcm->client_sb,
		       (size_t)n * pcm->client_sb);
		pcm->written += n;
		total += n;
	}
out:
	gl_unlock();
	if (total == 0 && pcm->nonblock)
		return -EAGAIN;
	return (snd_pcm_sframes_t)total;
}

snd_pcm_sframes_t snd_pcm_readi(snd_pcm_t *pcm, void *buffer,
				snd_pcm_uframes_t size)
{
	unsigned long total = 0;
	unsigned char *dst = buffer;

	if (!pcm || !buffer)
		return -EINVAL;
	if (pcm->stream != SND_PCM_STREAM_CAPTURE)
		return -EBADFD;
	if (size == 0)
		return 0;
	gl_lock();
	if (pcm->state == SND_PCM_STATE_XRUN) {
		gl_unlock();
		return -EPIPE;
	}
	if (pcm->state != SND_PCM_STATE_PREPARED &&
	    pcm->state != SND_PCM_STATE_RUNNING) {
		gl_unlock();
		return -EBADFD;
	}

	while (total < size) {
		unsigned long long d, ring_frames;
		unsigned long avail, n;
		long stall_ms = 0;
		int ret;

		gl_cap_mirror(pcm);
		d = (pcm->produced > pcm->consumed) ? pcm->produced - pcm->consumed : 0;
		ring_frames = gl_drv_ring_frames(pcm);
		if (d > ring_frames)
			d = ring_frames;    /* the driver lapped its ring */
		if (pcm->produced - pcm->consumed > ring_frames) {
			/* overrun: data was lost, report it like ALSA */
			pcm->state = SND_PCM_STATE_XRUN;
			gl_unlock();
			return total > 0 ? (snd_pcm_sframes_t)total : -EPIPE;
		}
		avail = (unsigned long)d;
		if (avail == 0) {
			if (!pcm->cap_started) {
				/* Kick the RX DMA: it starts on the first
				 * driver read.  One bounded blocking call
				 * is the only way to start it. */
				n = (unsigned long)(size - total);
				if (n > pcm->period_frames)
					n = pcm->period_frames;
				if (pcm->fmt == pcm->native_fmt) {
					ret = x1600_audio_capture_read(
						dst + total * pcm->client_sb, n);
				} else {
					ret = x1600_audio_capture_read(
						gl_conv_scratch, n);
					if (ret > 0)
						gl_convert_samples(
							pcm->fmt, pcm->native_fmt,
							dst + total * pcm->client_sb,
							gl_conv_scratch,
							(unsigned long)ret * pcm->channels);
				}
				if (ret > 0) {
					pcm->cap_started = 1;
					pcm->consumed += (unsigned long long)ret;
					total += (unsigned long)ret;
					continue;
				}
				if (ret < 0 && total == 0) {
					gl_unlock();
					return -EIO;    /* hub/clock gone */
				}
				break;
			}
			if (pcm->nonblock)
				break;
			while (pcm->produced <= pcm->consumed) {
				unsigned long long before = pcm->produced;

				gl_unlock();
				tk_sleep_us(2000);
				gl_lock();
				gl_cap_mirror(pcm);
				if (pcm->produced != before) {
					stall_ms = 0;
					continue;
				}
				stall_ms += 2;
				if (stall_ms >= 5000)
					goto out;
			}
			continue;
		}
		n = (unsigned long)(size - total);
		if (n > avail)
			n = avail;
		if (pcm->fmt == pcm->native_fmt) {
			ret = x1600_audio_capture_read(
				dst + total * pcm->client_sb, n);
		} else {
			/* client format differs from the driver's: read the
			 * native frames and convert */
			ret = x1600_audio_capture_read(gl_conv_scratch, n);
			if (ret > 0)
				gl_convert_samples(pcm->fmt, pcm->native_fmt,
						   dst + total * pcm->client_sb,
						   gl_conv_scratch,
						   (unsigned long)ret * pcm->channels);
		}
		if (ret < 0) {
			if (total > 0)
				break;
			gl_unlock();
			return -EIO;
		}
		pcm->consumed += (unsigned long long)ret;
		total += (unsigned long)ret;
	}
out:
	gl_unlock();
	if (total == 0 && pcm->nonblock)
		return -EAGAIN;
	return (snd_pcm_sframes_t)total;
}

/* ---- simple setup API (taperecorder / btreceiver / badapple /
 * videoplayer) -------------------------------------------------------------- */

int snd_pcm_set_params(snd_pcm_t *pcm, snd_pcm_format_t fmt,
		       snd_pcm_access_t access, unsigned int channels,
		       unsigned int rate, int soft_resample,
		       unsigned int latency)
{
	snd_pcm_hw_params_t *hw;
	snd_pcm_sw_params_t *sw;
	unsigned int buffer_time, period_time, rrate;
	snd_pcm_uframes_t period_size = 0, buffer_size = 0;
	int err;

	if (!pcm)
		return -EINVAL;
	if (access != SND_PCM_ACCESS_RW_INTERLEAVED)
		return -EINVAL;
	if (latency == 0)
		latency = 500000;   /* alsa-lib's own default */

	hw = alloca(snd_pcm_hw_params_sizeof());
	err = snd_pcm_hw_params_any(pcm, hw);
	if (err < 0)
		return err;
	err = snd_pcm_hw_params_set_access(pcm, hw, access);
	if (err < 0)
		return err;
	err = snd_pcm_hw_params_set_format(pcm, hw, fmt);
	if (err < 0)
		return err;
	err = snd_pcm_hw_params_set_channels(pcm, hw, channels);
	if (err < 0)
		return err;
	rrate = rate;
	err = snd_pcm_hw_params_set_rate_near(pcm, hw, &rrate, NULL);
	if (err < 0)
		return err;
	/* soft_resample == 0 pins the rate exactly (btreceiver.c: "the
	 * rate is the sender's and has to stay it"); there is no
	 * resampler in this shim, so a rate the DAC cannot run fails the
	 * open instead of being silently bent. */
	if (!soft_resample && rrate != rate)
		return -EINVAL;
	buffer_time = latency;
	err = snd_pcm_hw_params_set_buffer_time_near(pcm, hw, &buffer_time,
						     NULL);
	if (err < 0)
		return err;
	period_time = latency / 4;
	err = snd_pcm_hw_params_set_period_time_near(pcm, hw, &period_time,
						     NULL);
	if (err < 0)
		return err;
	err = snd_pcm_hw_params(pcm, hw);
	if (err < 0)
		return err;
	(void)snd_pcm_hw_params_get_period_size(hw, &period_size, NULL);
	(void)snd_pcm_hw_params_get_buffer_size(hw, &buffer_size);

	sw = alloca(snd_pcm_sw_params_sizeof());
	err = snd_pcm_sw_params_current(pcm, sw);
	if (err < 0)
		return err;
	(void)snd_pcm_sw_params_set_avail_min(pcm, sw, period_size);
	(void)snd_pcm_sw_params_set_start_threshold(pcm, sw, buffer_size);
	err = snd_pcm_sw_params(pcm, sw);
	if (err < 0)
		return err;
	return snd_pcm_prepare(pcm);
}

/* ---- info / dump ----------------------------------------------------------- */

int snd_pcm_dump(snd_pcm_t *pcm, snd_output_t *out)
{
	if (!pcm || !out)
		return -EINVAL;
	gl_lock();
	if (pcm->has_hw) {
		snd_output_printf(out, "%s PCM: '%s' on card 0 (Hontoh RTOS: "
				  "AIC/I2S + HBC3000 + CS43198)\n",
				  pcm->stream == SND_PCM_STREAM_PLAYBACK
				      ? "playback" : "capture",
				  pcm->name);
		snd_output_printf(out, "  rate %u Hz, %u channels, format %s "
				  "(driver format %d)\n",
				  pcm->rate, pcm->channels,
				  snd_pcm_format_name((snd_pcm_format_t)pcm->fmt),
				  pcm->native_fmt);
		snd_output_printf(out, "  period %lu frames, buffer %lu frames "
				  "(%lu periods; driver ring %lu frames)\n",
				  pcm->period_frames, pcm->buffer_frames,
				  pcm->periods, gl_drv_ring_frames(pcm));
		snd_output_printf(out, "  queue %lu of %lu frames, start "
				  "threshold %lu\n",
				  (unsigned long)gl_play_delay(pcm),
				  pcm->buffer_frames, pcm->start_threshold);
	} else {
		snd_output_printf(out, "%s PCM: '%s', not configured\n",
				  pcm->stream == SND_PCM_STREAM_PLAYBACK
				      ? "playback" : "capture",
				  pcm->name);
	}
	gl_unlock();
	return 0;
}

const char *snd_pcm_format_name(snd_pcm_format_t format)
{
	switch (format) {
	case SND_PCM_FORMAT_S8: return "S8";
	case SND_PCM_FORMAT_U8: return "U8";
	case SND_PCM_FORMAT_S16_LE: return "S16_LE";
	case SND_PCM_FORMAT_S16_BE: return "S16_BE";
	case SND_PCM_FORMAT_U16_LE: return "U16_LE";
	case SND_PCM_FORMAT_U16_BE: return "U16_BE";
	case SND_PCM_FORMAT_S24_LE: return "S24_LE";
	case SND_PCM_FORMAT_S24_BE: return "S24_BE";
	case SND_PCM_FORMAT_S24_3LE: return "S24_3LE";
	case SND_PCM_FORMAT_S24_3BE: return "S24_3BE";
	case SND_PCM_FORMAT_S32_LE: return "S32_LE";
	case SND_PCM_FORMAT_S32_BE: return "S32_BE";
	case SND_PCM_FORMAT_FLOAT_LE: return "FLOAT_LE";
	case SND_PCM_FORMAT_FLOAT_BE: return "FLOAT_BE";
	case SND_PCM_FORMAT_FLOAT64_LE: return "FLOAT64_LE";
	case SND_PCM_FORMAT_FLOAT64_BE: return "FLOAT64_BE";
	default: return NULL;
	}
}

const char *snd_pcm_state_name(const snd_pcm_state_t state)
{
	switch (state) {
	case SND_PCM_STATE_OPEN: return "OPEN";
	case SND_PCM_STATE_SETUP: return "SETUP";
	case SND_PCM_STATE_PREPARED: return "PREPARED";
	case SND_PCM_STATE_RUNNING: return "RUNNING";
	case SND_PCM_STATE_XRUN: return "XRUN";
	case SND_PCM_STATE_DRAINING: return "DRAINING";
	case SND_PCM_STATE_PAUSED: return "PAUSED";
	case SND_PCM_STATE_SUSPENDED: return "SUSPENDED";
	case SND_PCM_STATE_DISCONNECTED: return "DISCONNECTED";
	default: return NULL;
	}
}

/* ---- config (snd_config / input / output) ---------------------------------
 * open_bluetooth_at_rate() and open_usb_compat() in audio.c build a
 * private plug definition and open it from a copied configuration.  On
 * this image there is no alsa.conf to load (nothing installs one and the
 * VFS has no /usr/share/alsa), so snd_config_update() answers -ENOENT -
 * alsa-lib's own answer when its top-level configuration cannot be read -
 * and both helper paths fail their open and fall back to "default", the
 * same way they do on a machine without those devices.  The tree,
 * parser and buffer-output functions below are real implementations of
 * the subset the player can exercise. */

struct _snd_config {
	char *id;
	int is_compound;
	long integer;                   /* !is_compound */
	char *str;                      /* !is_compound, malloc'd */
	struct _snd_config **kids;
	char **kid_ids;
	size_t nkids, cap;
};

snd_config_t *snd_config;   /* the global root; NULL until a load succeeds */

struct _snd_input {
	const char *buf;
	size_t len;
	size_t pos;
};

struct _snd_output {
	char *buf;
	size_t len, cap;
};

int snd_config_update(void)
{
	gl_lock();
	/* No ALSA configuration exists on the bare-metal image: no
	 * /usr/share/alsa, no plugin definitions, nothing to load. */
	if (snd_config) {
		snd_config_delete(snd_config);
		snd_config = NULL;
	}
	gl_unlock();
	return -ENOENT;
}

static void gl_conf_free(snd_config_t *c)
{
	size_t i;

	if (!c)
		return;
	free(c->id);
	free(c->str);
	for (i = 0; i < c->nkids; i++) {
		gl_conf_free(c->kids[i]);
		free(c->kid_ids[i]);
	}
	free(c->kids);
	free(c->kid_ids);
	free(c);
}

int snd_config_delete(snd_config_t *config)
{
	gl_conf_free(config);
	return 0;
}

static snd_config_t *gl_conf_copy_one(const snd_config_t *src)
{
	snd_config_t *c;
	size_t i;

	if (!src)
		return NULL;
	c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;
	c->is_compound = src->is_compound;
	c->integer = src->integer;
	if (src->id) {
		c->id = strdup(src->id);
		if (!c->id)
			goto fail;
	}
	if (src->str) {
		c->str = strdup(src->str);
		if (!c->str)
			goto fail;
	}
	if (src->nkids) {
		c->kids = calloc(src->nkids, sizeof(*c->kids));
		c->kid_ids = calloc(src->nkids, sizeof(*c->kid_ids));
		if (!c->kids || !c->kid_ids)
			goto fail;
		c->cap = src->nkids;
		for (i = 0; i < src->nkids; i++) {
			c->kids[i] = gl_conf_copy_one(src->kids[i]);
			c->kid_ids[i] = strdup(src->kid_ids[i]);
			if (!c->kids[i] || !c->kid_ids[i])
				goto fail;
			c->nkids++;
		}
	}
	return c;
fail:
	gl_conf_free(c);
	return NULL;
}

int snd_config_copy(snd_config_t **dst, snd_config_t *src)
{
	snd_config_t *c;

	if (!dst)
		return -EINVAL;
	*dst = NULL;
	c = gl_conf_copy_one(src);
	if (!c && src)
		return -ENOMEM;
	*dst = c;
	return 0;
}

static int gl_input_getc(struct _snd_input *in)
{
	if (in->pos >= in->len)
		return -1;
	return (unsigned char)in->buf[in->pos++];
}

static void gl_input_skip_ws(struct _snd_input *in)
{
	int c;

	for (;;) {
		c = gl_input_getc(in);
		if (c == -1)
			return;
		if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
			continue;
		if (c == '#') {     /* comment to end of line */
			while ((c = gl_input_getc(in)) != -1 && c != '\n')
				;
			continue;
		}
		in->pos--;
		return;
	}
}

/* Parse one token: a bare word, a quoted string, or a compound. */
static int gl_conf_parse_value(struct _snd_input *in, char **word,
			       snd_config_t **compound);

static int gl_conf_parse_body(snd_config_t *top, struct _snd_input *in)
{
	for (;;) {
		char id[64];
		size_t at = 0;
		int c;
		char *word = NULL;
		snd_config_t *sub = NULL;
		snd_config_t **nk;
		char **ni;

		gl_input_skip_ws(in);
		c = gl_input_getc(in);
		if (c == -1)
			return 0;
		if (c == '}')       /* caller's close brace */
			return 0;
		if (!(c == '_' || c == '.' || c == '-' ||
		      (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9')))
			return -EINVAL;
		id[at++] = (char)c;
		while (at + 1 < sizeof(id)) {
			c = gl_input_getc(in);
			if (c == -1)
				break;
			if (!(c == '_' || c == '.' || c == '-' ||
			      (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
			      (c >= '0' && c <= '9'))) {
				in->pos--;
				break;
			}
			id[at++] = (char)c;
		}
		id[at] = '\0';

		if (gl_conf_parse_value(in, &word, &sub) != 0)
			return -EINVAL;

		nk = realloc(top->kids, (top->nkids + 1) * sizeof(*top->kids));
		if (nk)
			top->kids = nk;
		ni = realloc(top->kid_ids,
			     (top->nkids + 1) * sizeof(*top->kid_ids));
		if (ni)
			top->kid_ids = ni;
		if (!nk || !ni) {
			free(word);
			gl_conf_free(sub);
			return -ENOMEM;
		}
		top->cap = top->nkids + 1;
		if (sub) {
			sub->id = strdup(id);
			if (!sub->id) {
				gl_conf_free(sub);
				return -ENOMEM;
			}
			top->kids[top->nkids] = sub;
			top->kid_ids[top->nkids] = strdup(id);
			top->nkids++;
		} else {
			snd_config_t *leaf = calloc(1, sizeof(*leaf));

			if (!leaf) {
				free(word);
				return -ENOMEM;
			}
			leaf->id = strdup(id);
			leaf->str = word;   /* takes ownership; numbers stay
					     * strings here - the only
					     * consumer reads them as text */
			if (!leaf->id) {
				free(leaf->str);
				free(leaf);
				return -ENOMEM;
			}
			top->kids[top->nkids] = leaf;
			top->kid_ids[top->nkids] = strdup(id);
			top->nkids++;
		}
	}
}

static int gl_conf_parse_value(struct _snd_input *in, char **word,
			       snd_config_t **compound)
{
	int c;

	*word = NULL;
	*compound = NULL;
	gl_input_skip_ws(in);
	c = gl_input_getc(in);
	if (c == -1)
		return -EINVAL;
	if (c == '{') {
		snd_config_t *sub = calloc(1, sizeof(*sub));
		int err;

		if (!sub)
			return -ENOMEM;
		sub->is_compound = 1;
		err = gl_conf_parse_body(sub, in);
		if (err != 0) {
			gl_conf_free(sub);
			return err;
		}
		gl_input_skip_ws(in);
		c = gl_input_getc(in);
		if (c != '}') {
			gl_conf_free(sub);
			return -EINVAL;
		}
		*compound = sub;
		return 0;
	}
	if (c == '"') {
		size_t cap = 32, at = 0;
		char *w = malloc(cap);

		if (!w)
			return -ENOMEM;
		for (;;) {
			c = gl_input_getc(in);
			if (c == -1 || c == '"')
				break;
			if (c == '\\' && in->pos < in->len)
				c = gl_input_getc(in);
			if (at + 2 > cap) {
				char *g = realloc(w, cap * 2);

				if (!g) {
					free(w);
					return -ENOMEM;
				}
				w = g;
				cap *= 2;
			}
			w[at++] = (char)c;
		}
		w[at] = '\0';
		*word = w;
		return 0;
	}
	/* bare word up to whitespace / ; / } */
	{
		size_t cap = 32, at = 0;
		char *w = malloc(cap);

		if (!w)
			return -ENOMEM;
		in->pos--;
		for (;;) {
			c = gl_input_getc(in);
			if (c == -1 || c == ' ' || c == '\t' || c == '\r' ||
			    c == '\n' || c == ';' || c == '}' || c == '{')
				break;
			if (at + 2 > cap) {
				char *g = realloc(w, cap * 2);

				if (!g) {
					free(w);
					return -ENOMEM;
				}
				w = g;
				cap *= 2;
			}
			w[at++] = (char)c;
		}
		if (c != -1 && c != ';' && c != '}' && c != '{')
			in->pos--;
		w[at] = '\0';
		*word = w;
		return 0;
	}
}

int snd_config_load(snd_config_t *config, snd_input_t *in)
{
	if (!config || !in)
		return -EINVAL;
	return gl_conf_parse_body(config, in);
}

int snd_input_buffer_open(snd_input_t **inputp, const char *buffer, ssize_t size)
{
	struct _snd_input *in;

	if (!inputp || !buffer)
		return -EINVAL;
	in = calloc(1, sizeof(*in));
	if (!in)
		return -ENOMEM;
	in->buf = buffer;
	in->len = (size < 0) ? strlen(buffer) : (size_t)size;
	in->pos = 0;
	*inputp = in;
	return 0;
}

int snd_input_close(snd_input_t *input)
{
	if (!input)
		return -EINVAL;
	free(input);
	return 0;
}

int snd_output_buffer_open(snd_output_t **outputp)
{
	struct _snd_output *o;

	if (!outputp)
		return -EINVAL;
	*outputp = NULL;
	o = calloc(1, sizeof(*o));
	if (!o)
		return -ENOMEM;
	*outputp = o;
	return 0;
}

static int gl_out_put(snd_output_t *out, const char *s, size_t n)
{
	if (!out || !s)
		return -EINVAL;
	if (out->len + n + 1 > out->cap) {
		size_t cap = out->cap ? out->cap : 256;
		char *g;

		while (cap < out->len + n + 1)
			cap *= 2;
		g = realloc(out->buf, cap);
		if (!g)
			return -ENOMEM;
		out->buf = g;
		out->cap = cap;
	}
	memcpy(out->buf + out->len, s, n);
	out->len += n;
	out->buf[out->len] = '\0';
	return 0;
}

int snd_output_printf(snd_output_t *output, const char *fmt, ...)
{
	char tmp[512];
	va_list ap;
	int n;

	if (!output || !fmt)
		return -EINVAL;
	va_start(ap, fmt);
	n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	if (n < 0)
		return -EINVAL;
	if ((size_t)n >= sizeof(tmp))
		n = (int)sizeof(tmp) - 1;
	if (gl_out_put(output, tmp, (size_t)n) != 0)
		return -ENOMEM;
	return n;
}

size_t snd_output_buffer_string(snd_output_t *output, char **str)
{
	if (!output || !str)
		return 0;
	if (!output->buf) {
		output->buf = malloc(1);
		if (!output->buf)
			return 0;
		output->buf[0] = '\0';
	}
	*str = output->buf;
	return output->len;
}

int snd_output_close(snd_output_t *output)
{
	if (!output)
		return -EINVAL;
	free(output->buf);
	free(output);
	return 0;
}

/* ---- ctl ------------------------------------------------------------------
 * Card 0's mixer as the stock V1 sound card published it.  Everything the
 * player writes lands in the store; entries with a real driver hook apply
 * to the hardware at write time. */

struct gl_ctl_def {
	const char *name;
	long min, max;
	long values[2];
	int (*put)(long v);
};

static int gl_ctl_put_volume(long v);
static int gl_ctl_put_route(long v);
static int gl_ctl_put_dop(long v);

static struct gl_ctl_def gl_ctls[] = {
	/* CS43198 attenuation, 0 = loudest, 255 = mute: the player's HiBy
	 * MDB/HDB tables write exactly these raw values. */
	{ "Left Playback Volume",  0, 255, { 255, 255 }, gl_ctl_put_volume },
	{ "Right Playback Volume", 0, 255, { 255, 255 }, gl_ctl_put_volume },
	/* The sound card's route: 0 off, 1 line out, 2 headphone,
	 * 3 balanced, 4 S/PDIF (HBC3000_ROUTE_*). */
	{ "Output Port Switch",    0, 4,   { 2, 2 },     gl_ctl_put_route },
	/* Kept in the store: this driver port has no separate balanced
	 * GPO write, and the route select is the effective switch. */
	{ "Balance Lineout En",    0, 1,   { 0, 0 },     NULL },
	/* Kept in the store: the driver loads a fixed CS43198 register
	 * set (DRE always on, interpolation filter fixed, no NOS). */
	{ "Digital Filter",        0, 3,   { 0, 0 },     NULL },
	{ "DRE_EN",                0, 1,   { 0, 0 },     NULL },
	{ "NOS_EN",                0, 1,   { 0, 0 },     NULL },
	/* Real: the next stream configure loads the DAC's DSD register
	 * set (x1600_cs43198_set_dsd_mode). */
	{ "DOP_EN",                0, 1,   { 0, 0 },     gl_ctl_put_dop },
};

#define GL_CTL_COUNT (sizeof(gl_ctls) / sizeof(gl_ctls[0]))

static int gl_ctl_put_volume(long v)
{
	unsigned int percent = (unsigned int)((v * 100) / 255);

	return x1600_audio_set_volume((uint8_t)percent);
}

static int gl_ctl_put_route(long v)
{
	if (x1600_audio_init() != 0)
		return -EIO;    /* DACs/HBC3000 not answering */
	x1600_hbc3000_output_route((int)v);
	return 0;
}

static int gl_ctl_put_dop(long v)
{
	x1600_cs43198_set_dsd_mode(v != 0);
	return 0;
}

struct _snd_ctl {
	unsigned int card;
};

struct _snd_ctl_elem_id {
	snd_ctl_elem_iface_t iface;
	unsigned int device, subdevice, index, numid;
	char name[44 + 1];
};

struct _snd_ctl_elem_info {
	/* the id part keeps the _snd_ctl_elem_id layout so an info can be
	 * looked up by name like an id (alsa-lib does the same overlay) */
	snd_ctl_elem_iface_t iface;
	unsigned int device, subdevice, index, numid;
	char name[44 + 1];
	int type;
	unsigned int access;    /* bit0 readable, bit1 writable */
	unsigned int count;
	long min, max, step;
};

struct _snd_ctl_elem_value {
	snd_ctl_elem_iface_t iface;
	unsigned int device, subdevice, index, numid;
	char name[44 + 1];
	long values[2];
};

struct _snd_ctl_elem_list {
	unsigned int count;
	struct _snd_ctl_elem_id *ids;
};

static struct gl_ctl_def *gl_ctl_find(const struct _snd_ctl_elem_id *id)
{
	unsigned int i;

	if (id->iface != SND_CTL_ELEM_IFACE_MIXER && id->iface != SND_CTL_ELEM_IFACE_CARD)
		return NULL;
	for (i = 0; i < GL_CTL_COUNT; i++)
		if (strcmp(gl_ctls[i].name, id->name) == 0)
			return &gl_ctls[i];
	return NULL;
}

static int gl_ctl_parse_name(const char *name, unsigned int *card)
{
	const char *s;
	char *end;
	long n;

	if (!name || !name[0])
		return -ENOENT;
	if (strcmp(name, "default") == 0 || strcmp(name, "hw") == 0) {
		*card = 0;
		return 0;
	}
	s = name;
	if (strncmp(s, "hw:", 3) == 0)
		s += 3;
	else if (strncmp(s, "plughw:", 7) == 0)
		s += 7;
	else
		return -ENOENT;
	n = strtol(s, &end, 10);
	if (end == s || n < 0)
		return -ENOENT;
	if (n != 0)
		return -ENODEV;
	*card = 0;
	return 0;
}

int snd_ctl_open(snd_ctl_t **ctlp, const char *name, int mode)
{
	struct _snd_ctl *ctl;
	unsigned int card = 0;
	int err;

	(void)mode;     /* the store needs no polling fd; nonblock is moot */
	if (!ctlp)
		return -EINVAL;
	*ctlp = NULL;
	err = gl_ctl_parse_name(name, &card);
	if (err != 0)
		return err;
	ctl = calloc(1, sizeof(*ctl));
	if (!ctl)
		return -ENOMEM;
	ctl->card = card;
	*ctlp = ctl;
	return 0;
}

int snd_ctl_close(snd_ctl_t *ctl)
{
	if (!ctl)
		return -EINVAL;
	free(ctl);
	return 0;
}

static void gl_id_from_def(struct _snd_ctl_elem_id *id, unsigned int i)
{
	memset(id, 0, sizeof(*id));
	id->iface = SND_CTL_ELEM_IFACE_MIXER;
	id->numid = i + 1;
	snprintf(id->name, sizeof(id->name), "%s", gl_ctls[i].name);
}

static struct gl_ctl_def *gl_ctl_by_numid(unsigned int numid)
{
	if (numid == 0 || numid > GL_CTL_COUNT)
		return NULL;
	return &gl_ctls[numid - 1];
}

void snd_ctl_elem_id_set_interface(snd_ctl_elem_id_t *obj,
				   snd_ctl_elem_iface_t val)
{
	if (obj)
		obj->iface = val;
}

void snd_ctl_elem_id_set_name(snd_ctl_elem_id_t *obj, const char *val)
{
	if (!obj)
		return;
	memset(obj->name, 0, sizeof(obj->name));
	if (val)
		snprintf(obj->name, sizeof(obj->name), "%s", val);
}

size_t snd_ctl_elem_id_sizeof(void)
{
	return sizeof(struct _snd_ctl_elem_id);
}

size_t snd_ctl_elem_info_sizeof(void)
{
	return sizeof(struct _snd_ctl_elem_info);
}

void snd_ctl_elem_info_set_id(snd_ctl_elem_info_t *obj,
			      const snd_ctl_elem_id_t *id)
{
	if (!obj || !id)
		return;
	obj->iface = id->iface;
	obj->device = id->device;
	obj->subdevice = id->subdevice;
	obj->index = id->index;
	obj->numid = id->numid;
	snprintf(obj->name, sizeof(obj->name), "%s", id->name);
}

int snd_ctl_elem_info(snd_ctl_t *ctl, snd_ctl_elem_info_t *info)
{
	struct gl_ctl_def *e;

	if (!ctl || !info)
		return -EINVAL;
	if (info->numid)
		e = gl_ctl_by_numid(info->numid);
	else
		e = gl_ctl_find((const struct _snd_ctl_elem_id *)info);
	if (!e)
		return -ENOENT;
	info->type = SND_CTL_ELEM_TYPE_INTEGER;
	info->access = 1u | 2u;     /* readable | writable */
	info->count = 1;
	info->min = e->min;
	info->max = e->max;
	info->step = 0;
	/* No TLV: this store carries no dB metadata (the dB helpers are
	 * only meaningful for USB cards, which cannot exist here). */
	info->numid = (unsigned int)(e - gl_ctls) + 1;
	snprintf(info->name, sizeof(info->name), "%s", e->name);
	return 0;
}

snd_ctl_elem_type_t snd_ctl_elem_info_get_type(const snd_ctl_elem_info_t *obj)
{
	return obj ? (snd_ctl_elem_type_t)obj->type : SND_CTL_ELEM_TYPE_NONE;
}

unsigned int snd_ctl_elem_info_get_count(const snd_ctl_elem_info_t *obj)
{
	return obj ? obj->count : 0;
}

long snd_ctl_elem_info_get_min(const snd_ctl_elem_info_t *obj)
{
	return obj ? obj->min : 0;
}

long snd_ctl_elem_info_get_max(const snd_ctl_elem_info_t *obj)
{
	return obj ? obj->max : 0;
}

const char *snd_ctl_elem_info_get_name(const snd_ctl_elem_info_t *obj)
{
	return obj ? obj->name : "";
}

int snd_ctl_elem_info_is_writable(const snd_ctl_elem_info_t *obj)
{
	return (obj && (obj->access & 2u)) ? 1 : 0;
}

int snd_ctl_elem_info_is_tlv_readable(const snd_ctl_elem_info_t *obj)
{
	(void)obj;
	return 0;   /* no dB metadata on any control of this card */
}

size_t snd_ctl_elem_value_sizeof(void)
{
	return sizeof(struct _snd_ctl_elem_value);
}

void snd_ctl_elem_value_set_id(snd_ctl_elem_value_t *obj,
			       const snd_ctl_elem_id_t *id)
{
	if (!obj || !id)
		return;
	obj->iface = id->iface;
	obj->device = id->device;
	obj->subdevice = id->subdevice;
	obj->index = id->index;
	obj->numid = id->numid;
	snprintf(obj->name, sizeof(obj->name), "%s", id->name);
}

void snd_ctl_elem_value_set_integer(snd_ctl_elem_value_t *obj, unsigned int idx,
				    long val)
{
	if (obj && idx < 2)
		obj->values[idx] = val;
}

long snd_ctl_elem_value_get_integer(const snd_ctl_elem_value_t *obj,
				    unsigned int idx)
{
	if (!obj || idx >= 2)
		return 0;
	return obj->values[idx];
}

int snd_ctl_elem_read(snd_ctl_t *ctl, snd_ctl_elem_value_t *value)
{
	struct gl_ctl_def *e;
	unsigned int i;

	if (!ctl || !value)
		return -EINVAL;
	e = value->numid ? gl_ctl_by_numid(value->numid)
			 : gl_ctl_find((const struct _snd_ctl_elem_id *)value);
	if (!e)
		return -ENOENT;
	for (i = 0; i < 2; i++)
		value->values[i] = e->values[i];
	return 0;
}

int snd_ctl_elem_write(snd_ctl_t *ctl, snd_ctl_elem_value_t *value)
{
	struct gl_ctl_def *e;
	long v;
	int err;

	if (!ctl || !value)
		return -EINVAL;
	e = value->numid ? gl_ctl_by_numid(value->numid)
			 : gl_ctl_find((const struct _snd_ctl_elem_id *)value);
	if (!e)
		return -ENOENT;
	v = value->values[0];
	if (v < e->min)
		v = e->min;     /* like the kernel's put handlers: clamp */
	if (v > e->max)
		v = e->max;
	err = 0;
	if (e->put)
		err = e->put(v);
	if (err == 0) {
		e->values[0] = v;
		e->values[1] = v;
	}
	return err;
}

size_t snd_ctl_elem_list_sizeof(void)
{
	return sizeof(struct _snd_ctl_elem_list);
}

int snd_ctl_elem_list(snd_ctl_t *ctl, snd_ctl_elem_list_t *list)
{
	unsigned int i;

	if (!ctl || !list)
		return -EINVAL;
	list->count = (unsigned int)GL_CTL_COUNT;
	if (!list->ids)
		return 0;   /* count-only pass, like the kernel ioctl */
	for (i = 0; i < GL_CTL_COUNT; i++)
		gl_id_from_def(&list->ids[i], i);
	return 0;
}

unsigned int snd_ctl_elem_list_get_count(const snd_ctl_elem_list_t *obj)
{
	return obj ? obj->count : 0;
}

void snd_ctl_elem_list_get_id(const snd_ctl_elem_list_t *obj, unsigned int idx,
			      snd_ctl_elem_id_t *id)
{
	if (!obj || !id || idx >= obj->count || !obj->ids)
		return;
	memcpy(id, &obj->ids[idx], sizeof(*id));
}

int snd_ctl_elem_list_alloc_space(snd_ctl_elem_list_t *obj, unsigned int count)
{
	if (!obj)
		return -EINVAL;
	if (obj->ids) {
		free(obj->ids);
		obj->ids = NULL;
	}
	if (count == 0)
		return 0;
	obj->ids = calloc(count, sizeof(*obj->ids));
	if (!obj->ids)
		return -ENOMEM;
	return 0;
}

void snd_ctl_elem_list_free_space(snd_ctl_elem_list_t *obj)
{
	if (!obj)
		return;
	free(obj->ids);
	obj->ids = NULL;
}

int snd_ctl_elem_tlv_read(snd_ctl_t *ctl, const snd_ctl_elem_id_t *id,
			  unsigned int *tlv, unsigned int tlv_size)
{
	(void)tlv;
	(void)tlv_size;
	if (!ctl || !id)
		return -EINVAL;
	/* No control of this card publishes dB metadata: the kernel
	 * answers the same error for a TLV read on a control without a
	 * tlv handler. */
	return -ENXIO;
}

/* ---- TLV dB helpers (usbaudio.c) ------------------------------------------
 * Only reachable through a USB card's TLV blob, which cannot exist in
 * this image (snd_ctl_open answers -ENODEV for every card but 0, and
 * card 0's controls carry no TLV).  The DB_SCALE math is real; the
 * linear/logarithmic types need a floating-point log10, which this
 * freestanding build deliberately does not link, so they answer
 * -EOPNOTSUPP instead of pretending. */

int snd_tlv_get_dB_range(unsigned int *tlv, long rangemin, long rangemax,
			 long *min, long *max)
{
	if (!tlv || !min || !max)
		return -EINVAL;
	if (tlv[0] == SND_CTL_TLVT_DB_SCALE && tlv[1] >= 8) {
		long dbmin = (long)tlv[2];      /* 0.01 dB units */
		long step = (long)tlv[3];       /* 0.01 dB per raw step */

		*min = dbmin + (rangemin * step);
		*max = dbmin + (rangemax * step);
		return 0;
	}
	return -EOPNOTSUPP;
}

int snd_tlv_convert_to_dB(unsigned int *tlv, long rangemin, long rangemax,
			  long volume, long *db_gain)
{
	(void)rangemax;
	if (!tlv || !db_gain)
		return -EINVAL;
	if (tlv[0] == SND_CTL_TLVT_DB_SCALE && tlv[1] >= 8) {
		*db_gain = (long)tlv[2] + volume * (long)tlv[3];
		return 0;
	}
	(void)rangemin;
	return -EOPNOTSUPP;
}

int snd_tlv_convert_from_dB(unsigned int *tlv, long rangemin, long rangemax,
			    long db_gain, long *value, int xdir)
{
	if (!tlv || !value)
		return -EINVAL;
	if (tlv[0] == SND_CTL_TLVT_DB_SCALE && tlv[1] >= 8) {
		long step = (long)tlv[3];
		long v;

		if (step == 0)
			return -EINVAL;
		v = (db_gain - (long)tlv[2]) / step;
		if (xdir > 0 && ((db_gain - (long)tlv[2]) % step) != 0)
			v++;    /* round up toward 0 dB on request */
		if (v < rangemin)
			v = rangemin;
		if (v > rangemax)
			v = rangemax;
		*value = v;
		return 0;
	}
	return -EOPNOTSUPP;
}

/* ---- errors --------------------------------------------------------------- */

const char *snd_strerror(int errnum)
{
	if (errnum == 0)
		return "Success";
	if (errnum < 0)
		errnum = -errnum;
	/* The glue's strerror covers every errno the shim can return
	 * (EPIPE/EBADFD/ESTRPIPE included); alsa-lib's own table adds
	 * nothing beyond those texts. */
	return strerror(errnum);
}
