#ifndef HONTOH_AUDIO_H
#define HONTOH_AUDIO_H

#include <stdint.h>
#include <stddef.h>

enum hontoh_audio_format {
	HONTOH_FMT_S16_LE = 1,
	HONTOH_FMT_S24_LE = 2,
	HONTOH_FMT_S24_3LE = 3,
	HONTOH_FMT_S32_LE = 4,
};

struct hontoh_audio_config {
	uint32_t rate;          /* 44100, 48000, 96000, 192000 ... */
	uint16_t channels;      /* 2 = stereo */
	uint16_t format;        /* enum hontoh_audio_format */
	uint32_t period_frames; /* preferred DMA period in frames */
};

int x1600_audio_init(void);
int x1600_audio_play_config(const struct hontoh_audio_config *cfg);
/* Blocking write of interleaved PCM samples. Returns frames written or <0. */
int x1600_audio_play_write(const void *data, size_t frames);
int x1600_audio_play_stop(void);
int x1600_audio_play_drain(void);

int x1600_audio_capture_config(const struct hontoh_audio_config *cfg);
int x1600_audio_capture_read(void *data, size_t frames);
int x1600_audio_capture_stop(void);

/* 0..100 */
int x1600_audio_set_volume(uint8_t percent);
int x1600_audio_set_mute(int mute);
int x1600_audio_output_select(int lineout); /* 0 headphone, 1 line-out */

#endif /* HONTOH_AUDIO_H */
