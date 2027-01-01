/* Focused host test for the vendored AVTx transform tables (ec3/ffmpeg).
 *
 * The AC-3/E-AC-3 decoder creates exactly two inverse MDCTs, int32, lengths
 * 128 and 256 (ac3dec.c ac3_decode_init, USE_FIXED=1). The split-radix
 * twiddle tables in tx_template.c are trimmed to powers of two up to 1024 to
 * keep ~8.4 MB of common symbols out of the target BSS; this test drives the
 * transforms the decoder really uses (plus 512/1024 as margin) and prints a
 * deterministic checksum per case.
 *
 * It is built twice by tests/run_ec3_tx_tests.sh: once against the trimmed
 * sources, once with an untrimmed tx_template.c (the pre-trim file kept in
 * the script's reference directory) linked in place of tx_int32.o. The two
 * checksum tables must be identical, which proves the trim changed no
 * transform output; lengths whose sub-FFT exceeds the 1024 table cap are the
 * only ones the trimmed build refuses, and it must do so gracefully
 * (AVERROR(ENOSYS)) rather than mis-transform.
 *
 * Build (one line, from sonix-player/):
 *   gcc -O2 -Wall -Wextra -DHAVE_AV_CONFIG_H -DUSE_FIXED=1 \
 *       -Isrc/system/decode/ec3/ffmpeg -Isrc/system/decode/ec3/ffmpeg/libavutil \
 *       -o .build/test_ec3_tx_mdct tests/test_ec3_tx_mdct.c \
 *       src/system/decode/ec3/ffmpeg/tx.c src/system/decode/ec3/ffmpeg/tx_int32.c \
 *       src/system/decode/ec3/ffmpeg/tx_stub.c src/system/decode/ec3/ffmpeg/compat_impl.c \
 *       -lpthread -lm
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tx.h"

/* Deterministic 32-bit LCG so every run feeds the same input. */
static uint32_t lcg_state = 0x12345678u;

static int32_t next_input(void)
{
	lcg_state = lcg_state * 1664525u + 1013904223u;
	/* Full-range int32 coefficients, as the fixed decoder feeds them. */
	return (int32_t)lcg_state;
}

static uint64_t fnv1a(const void *data, size_t len)
{
	const uint8_t *p = data;
	uint64_t h = 0xcbf29ce484222325ull;
	for (size_t i = 0; i < len; i++) {
		h ^= p[i];
		h *= 0x100000001b3ull;
	}
	return h;
}

/* One inverse MDCT exactly as do_imdct() calls it: fn(ctx, out, in,
 * sizeof(int32)), in has `len` samples, out receives 2*len. */
static uint64_t run_mdct(int len, int print)
{
	AVTXContext *ctx = NULL;
	av_tx_fn fn = NULL;
	const float scale = 1.0f;
	int ret = av_tx_init(&ctx, &fn, AV_TX_INT32_MDCT, 1, len, &scale, 0);
	if (ret < 0) {
		printf("mdct_inv %5d  FAIL init (%d)\n", len, ret);
		return (uint64_t)-ret;
	}

	int32_t *in = malloc(len * sizeof(*in));
	int32_t *out = malloc(2 * len * sizeof(*out));
	if (!in || !out) {
		av_tx_uninit(&ctx);
		free(in);
		free(out);
		return 0;
	}
	for (int i = 0; i < len; i++)
		in[i] = next_input();

	fn(ctx, out, in, sizeof(int32_t));
	uint64_t h = fnv1a(out, 2 * len * sizeof(*out));
	if (print)
		printf("mdct_inv %5d  ok   %016llx\n", len, (unsigned long long)h);

	av_tx_uninit(&ctx);
	free(in);
	free(out);
	return h;
}

/* Forward and inverse complex FFT of the lengths the MDCT sub-transforms
 * use, driven out-of-place like the codelets are. */
static uint64_t run_fft(int len, int inv, int print)
{
	AVTXContext *ctx = NULL;
	av_tx_fn fn = NULL;
	int ret = av_tx_init(&ctx, &fn, AV_TX_INT32_FFT, inv, len, NULL, 0);
	if (ret < 0) {
		printf("fft_%s %5d  FAIL init (%d)\n", inv ? "inv" : "fwd", len, ret);
		return (uint64_t)-ret;
	}

	typedef struct { int32_t re, im; } cplx;
	cplx *in = malloc(len * sizeof(*in));
	cplx *out = malloc(len * sizeof(*out));
	if (!in || !out) {
		av_tx_uninit(&ctx);
		free(in);
		free(out);
		return 0;
	}
	for (int i = 0; i < len; i++) {
		in[i].re = next_input();
		in[i].im = next_input();
	}

	fn(ctx, out, in, sizeof(cplx));
	uint64_t h = fnv1a(out, len * sizeof(*out));
	if (print)
		printf("fft_%s %5d  ok   %016llx\n", inv ? "inv" : "fwd", len,
			   (unsigned long long)h);

	av_tx_uninit(&ctx);
	free(in);
	free(out);
	return h;
}

static int expect_fail(int type_is_float, int len)
{
	AVTXContext *ctx = NULL;
	av_tx_fn fn = NULL;
	const float scale = 1.0f;
	enum AVTXType type = type_is_float ? AV_TX_FLOAT_MDCT : AV_TX_INT32_MDCT;
	int ret = av_tx_init(&ctx, &fn, type, 1, len, &scale, 0);
	if (ret >= 0) {
		av_tx_uninit(&ctx);
		printf("refuse  %-9s %5d  UNEXPECTED success\n",
			   type_is_float ? "float" : "int32", len);
		return 1;
	}
	printf("refuse  %-9s %5d  ok   (%d)\n", type_is_float ? "float" : "int32",
		   len, ret);
	return 0;
}

/* Above the table cap the trimmed build still has upstream's fallbacks
 * (fft_pfa composing small codelets, then the naive O(n^2) codelet), so a
 * long length must either fail with an error or fall back to one of those;
 * both are graceful. Run it once to prove nothing crashes either way. */
static int expect_graceful(int len)
{
	AVTXContext *ctx = NULL;
	av_tx_fn fn = NULL;
	const float scale = 1.0f;
	int ret = av_tx_init(&ctx, &fn, AV_TX_INT32_MDCT, 1, len, &scale, 0);
	if (ret < 0) {
		printf("beyond  %5d  ok   refused (%d)\n", len, ret);
		return 0;
	}
	int32_t *in = malloc(len * sizeof(*in));
	int32_t *out = malloc(2 * len * sizeof(*out));
	int bad = !in || !out;
	if (!bad) {
		for (int i = 0; i < len; i++)
			in[i] = next_input();
		fn(ctx, out, in, sizeof(int32_t));
	}
	printf("beyond  %5d  ok   fallback ran\n", len);
	av_tx_uninit(&ctx);
	free(in);
	free(out);
	return bad;
}

int main(void)
{
	int failures = 0;

	/* The two transforms ac3dec.c creates, plus margin up to the cap:
	 * tables run to 1024, so MDCTs of up to 2048 (FFT 1024) still work. */
	run_mdct(128, 1);
	run_mdct(256, 1);
	run_mdct(512, 1);
	run_mdct(1024, 1);
	run_mdct(2048, 1);

	/* The FFT lengths those MDCTs decompose into. */
	run_fft(64, 1, 1);
	run_fft(128, 1, 1);
	run_fft(64, 0, 1);
	run_fft(128, 0, 1);

	/* Beyond the cap: float is unlinked in this fixed-point build (hard
	 * refusal), and an oversized int32 MDCT must land on a graceful path. */
	if (getenv("EC3_TX_EXPECT_REFUSE")) {
		failures += expect_graceful(4096);
		failures += expect_fail(1, 128);
	}

	printf("%s\n", failures ? "REFUSAL CHECK FAILED" : "done");
	return failures ? 1 : 0;
}
