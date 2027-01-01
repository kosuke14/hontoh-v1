/*
 * Hontoh RTOS player glue - internal declarations for the ALSA shim
 * (glue_alsa.c).  Everything here is private to the shim: the player sees
 * only the snd_* ABI from the sysroot alsa headers.
 *
 * The shim maps the player's ALSA surface onto the single TempoTec V1
 * audio path in rtos/src/drivers/audio.c (X1600 AIC/I2S + PDMA cyclic
 * rings + HBC3000 clock hub + two CS43198 DACs):
 *
 *   - one playback device ("default", "hw:0", "hw:0,0", "plughw:0,0",
 *     "front:0", ...) over x1600_audio_play_*,
 *   - one capture device (same card names) over x1600_audio_capture_*,
 *   - the card mixer (snd_ctl_*) as a small in-memory control store with
 *     real hooks into x1600_audio_set_volume / set_mute / the HBC3000
 *     output route / the CS43198 DSD (DoP) register set.
 *
 * Driver limits mirrored here (see au_rate_supported / au_format_supported
 * / au_period_frames in rtos/src/drivers/audio.c):
 *   - rates 32000, 44100, 48000, 88200, 96000, 176400, 192000 Hz,
 *   - native formats S16_LE, S24_LE, S32_LE (1 or 2 channels),
 *   - driver period 8..4096 frames (multiple of 8), cyclic ring of
 *     AUDIO_RING_PERIODS = 2 periods.
 *
 * Everything else (U8, S16_BE, S24_3LE, S32_BE, FLOAT...) is accepted at
 * hw_params and converted per frame in glue_alsa.c before it reaches the
 * driver, so the player's own "plug" behaviour (snd_pcm_set_params with
 * S24_3LE for 24-bit tracks, the S32 -> S24 shift for DoP carriers) keeps
 * working unchanged.
 */
#ifndef HONTOH_GLUE_ALSA_INTERNAL_H
#define HONTOH_GLUE_ALSA_INTERNAL_H

#include <stdint.h>

/* ---- Driver geometry (rtos/src/drivers/audio.c) -------------------------- */

#define GL_ALSA_NRATES          7u
#define GL_ALSA_PERIOD_MIN      64u      /* frames, multiple of 8 */
#define GL_ALSA_PERIOD_MAX      4096u
#define GL_ALSA_PERIODS         8u       /* ALSA-visible buffer = 8 periods
                                             (the deep ~750 ms reserve the
                                             player sizes for at 44.1 kHz) */
#define GL_ALSA_DRV_PERIODS     2u       /* driver's own cyclic ring */

/* ---- Internal driver APIs (single definitions elsewhere; prototypes
 * duplicated per this phase's convention, like rtos/src/drivers/audio.c) --- */

/* rtos/src/platform/x1600/aic.c: raw PDMA cyclic cursor, a byte offset in
 * [0, ring_len) of the AIC DMA ring (CH_DSA / CH_DTA); 0 while the channel
 * is not running.  The shim mirrors it to track the hardware FIFO position
 * without touching the driver's own accounting. */
uint32_t x1600_aic_playback_pos(void);
uint32_t x1600_aic_capture_pos(void);

/* rtos/src/drivers/cs43198.c: select the register set the next
 * x1600_cs43198_configure() loads: 0 = PCM, 1 = DSD (DoP).  The card's
 * "DOP_EN" mixer control is wired to this. */
void x1600_cs43198_set_dsd_mode(int en);

/* rtos/src/drivers/hbc3000.c: the sound card's "Output Port Switch" (0 =
 * off, 1 = 3.5 mm line out, 2 = 3.5 mm headphone, 3 = 4.4 mm balanced,
 * 4 = S/PDIF).  x1600_audio_output_select() in audio.h only exposes the
 * headphone/line-out pair; the player's mixer writes the raw 0..3 values
 * (and parks on 0 around power transitions), so the shim applies them
 * through the HBC3000 driver directly - the same call the stock machine
 * driver's codec_board_ot_put() made.  Routes 1/2/3 share one GPO
 * sequence on this board, exactly as in the stock driver. */
void x1600_hbc3000_output_route(int route);

#endif /* HONTOH_GLUE_ALSA_INTERNAL_H */
