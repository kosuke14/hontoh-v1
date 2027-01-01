/* Host decode test for the vendored AC-3/E-AC-3 decoder (ec3dec.c), used to
 * prove the tx_template.c table trim leaves decoding bit-exact.
 *
 * tests/run_ec3_tx_tests.sh builds this twice: once against the trimmed
 * tx_template.c and once with the untrimmed reference file linked in place
 * of tx_int32.o. Both decode the same AC-3 and E-AC-3 fixture syncframes and
 * print total PCM samples plus an FNV-1a hash of every sample produced; the
 * two runs must agree byte for byte.
 *
 * Fixtures: tests/fixtures/ac3_sine.ac3 and eac3_sine.eac3, 48 kHz stereo
 * sines (regenerate with:
 *   ffmpeg -f lavfi -i "sine=frequency=440:duration=0.5:sample_rate=48000" \
 *       -ac 2 -ar 48000 -c:a ac3 -b:a 128k ac3_sine.ac3
 *  -- same with -c:a eac3 for the other).
 *
 * Build (one line, from sonix-player/):
 *   gcc -O2 -Wall -Wextra -DHAVE_AV_CONFIG_H -DUSE_FIXED=1 \
 *       -Isrc/system/decode/ec3/ffmpeg -Isrc/system/decode/ec3/ffmpeg/libavutil \
 *       -o .build/test_ec3_decode tests/test_ec3_decode_host.c $(EC3_SRCS) \
 *       -lpthread -lm
 * (run_ec3_tx_tests.sh composes the exact source list).
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ec3dec.h"

/* FNV-1a over a byte stream, fed chunk by chunk. */
static uint64_t h_state;

static void hash_reset(void)
{
	h_state = 0xcbf29ce484222325ull;
}

static void hash_feed(const void *data, size_t len)
{
	const uint8_t *p = data;
	for (size_t i = 0; i < len; i++) {
		h_state ^= p[i];
		h_state *= 0x100000001b3ull;
	}
}

/* Decode every syncframe in `path`, print sample total and PCM hash. */
static int decode_file(const char *path, int want_eac3)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		printf("%-24s MISSING (%s)\n", path, strerror(errno));
		return 1;
	}
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return 1;
	}
	long size = ftell(f);
	rewind(f);
	uint8_t *buf = malloc(size ? size : 1);
	if (!buf || fread(buf, 1, size, f) != (size_t)size) {
		fclose(f);
		free(buf);
		printf("%-24s READ ERROR\n", path);
		return 1;
	}
	fclose(f);

	ec3_info_t info;
	if (ec3dec_probe(buf, (int)size, &info) < 0) {
		printf("%-24s PROBE FAILED\n", path);
		free(buf);
		return 1;
	}

	ec3dec_t *d = ec3dec_open(want_eac3);
	if (!d) {
		printf("%-24s OPEN FAILED\n", path);
		free(buf);
		return 1;
	}

	hash_reset();
	long total = 0;
	int frames = 0;
	long pos = 0;
	while (pos + 8 <= size) {
		const int16_t *pcm = NULL;
		int ch = 0, rate = 0, samples = 0;
		int used = ec3dec_decode(d, buf + pos, (int)(size - pos),
					 &pcm, &ch, &rate, &samples);
		if (used < 0) {
			printf("%-24s DECODE ERROR at %ld\n", path, pos);
			ec3dec_close(d);
			free(buf);
			return 1;
		}
		if (used == 0)
			break;
		pos += used;
		if (samples > 0 && pcm) {
			hash_feed(pcm, (size_t)ch * samples * sizeof(int16_t));
			total += samples;
			frames++;
		}
	}

	printf("%-24s probe: %d Hz %d ch eac3=%d | frames=%d pcm=%ld hash=%016llx\n",
		   path, info.sample_rate, info.channels, info.eac3, frames, total,
		   (unsigned long long)h_state);

	ec3dec_close(d);
	free(buf);
	return total > 0 && frames > 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
	int failures = 0;
	const char *ac3 = argc > 1 ? argv[1] : "tests/fixtures/ac3_sine.ac3";
	const char *eac3 = argc > 2 ? argv[2] : "tests/fixtures/eac3_sine.eac3";

	failures += decode_file(ac3, 0);
	failures += decode_file(eac3, 1);

	printf("%s\n", failures ? "DECODE FAILED" : "done");
	return failures ? 1 : 0;
}
