/*
 * Hontoh RTOS - SD slot selftest (self-contained, not wired into the build).
 *
 * Exercises the hontoh/sd.h API against the TF slot (X1600_SD_TF):
 *
 *   sd_selftest_run(0)  - card detect, init, info, read of block 0 and a
 *                         multi-block read, timing via the OST.
 *   sd_selftest_run(1)  - additionally writes a scratch block and reads it
 *                         back (the test block is the one just past the
 *                         detected capacity, or block 0's mirror on a
 *                         card whose capacity did not parse).
 *
 * Output goes through the platform console (x1600_uart_puts).  Nothing
 * here is referenced by main.c or the Makefile; link it manually to use:
 *
 *   ... -c rtos/tests/sd_selftest.c -o build/sd_selftest.o   (as a task or
 *   from the console/monitor once a call site exists).
 */

#include <stdint.h>
#include <stddef.h>

#include "hontoh/sd.h"
#include "hontoh/platform.h"

#define ST_BUF_BLOCKS	8u

static uint8_t st_buf[ST_BUF_BLOCKS * 512u] __attribute__((aligned(4)));

static void st_puts(const char *s)
{
	x1600_uart_puts(s);
}

static void st_hex(uint32_t v)
{
	static const char d[] = "0123456789abcdef";
	char b[11];
	int i;

	b[0] = '0';
	b[1] = 'x';
	for (i = 0; i < 8; i++)
		b[2 + i] = d[(v >> (28 - 4 * i)) & 0xFu];
	b[10] = '\0';
	st_puts(b);
}

static void st_dec(uint32_t v)
{
	char b[11];
	int i = 10;

	b[10] = '\0';
	do {
		b[--i] = (char)('0' + (v % 10u));
		v /= 10u;
	} while (v != 0u && i > 0);
	st_puts(&b[i]);
}

int sd_selftest_run(int do_write)
{
	struct hontoh_sdcard_info info;
	uint64_t t0, t1;
	uint32_t scratch_lba;
	int fail = 0;
	uint32_t i;

	st_puts("[sd] selftest: detect\r\n");
	if (!x1600_sd_card_present(X1600_SD_TF)) {
		st_puts("[sd] FAIL no card in TF slot\r\n");
		return -1;
	}

	st_puts("[sd] init...\r\n");
	t0 = x1600_ost_now_us();
	if (x1600_sd_init(X1600_SD_TF) != 0) {
		st_puts("[sd] FAIL init\r\n");
		return -1;
	}
	t1 = x1600_ost_now_us();
	st_puts("[sd] init ok in ");
	st_dec((uint32_t)(t1 - t0));
	st_puts(" us\r\n");

	if (x1600_sd_get_info(X1600_SD_TF, &info) != 0) {
		st_puts("[sd] FAIL get_info\r\n");
		return -1;
	}

	st_puts("[sd] present=");
	st_dec((uint32_t)info.present);
	st_puts(" hc=");
	st_dec((uint32_t)info.high_capacity);
	st_puts(" rca=");
	st_hex(info.rca);
	st_puts(" ocr=");
	st_hex(info.ocr);
	st_puts("\r\n[sd] blocks=");
	st_dec(info.capacity_blocks);
	st_puts(" (");
	st_dec(info.capacity_blocks >> 1u);
	st_puts(" KiB) max_khz=");
	st_dec(info.max_speed_khz);
	st_puts(" name=");
	for (i = 0u; i < 8u && info.product_name[i] != '\0'; i++)
		x1600_uart_putc(info.product_name[i]);
	st_puts("\r\n");

	if (info.capacity_blocks != 0u)
		scratch_lba = info.capacity_blocks - 1u;
	else
		scratch_lba = 0u;

	/* single block read */
	st_puts("[sd] read block 0\r\n");
	t0 = x1600_ost_now_us();
	if (x1600_sd_read_blocks(X1600_SD_TF, 0u, 1u, st_buf) != 0) {
		st_puts("[sd] FAIL read single\r\n");
		fail = 1;
	} else {
		t1 = x1600_ost_now_us();
		st_puts("[sd] ok in ");
		st_dec((uint32_t)(t1 - t0));
		st_puts(" us, first bytes: ");
		for (i = 0u; i < 16u; i++) {
			st_hex(st_buf[i]);
			x1600_uart_putc(' ');
		}
		st_puts("\r\n");
	}

	/* multi-block read */
	st_puts("[sd] read 8 blocks from block 0\r\n");
	t0 = x1600_ost_now_us();
	if (x1600_sd_read_blocks(X1600_SD_TF, 0u, ST_BUF_BLOCKS, st_buf)
	    != 0) {
		st_puts("[sd] FAIL read multi\r\n");
		fail = 1;
	} else {
		t1 = x1600_ost_now_us();
		st_puts("[sd] ok in ");
		st_dec((uint32_t)(t1 - t0));
		st_puts(" us\r\n");
	}

	if (do_write) {
		/* scratch block: fill with a pattern, write, read back */
		uint32_t mark = 0xA5C3F00Du;

		st_puts("[sd] write+verify block ");
		st_dec(scratch_lba);
		st_puts("\r\n");
		for (i = 0u; i < 512u / 4u; i++) {
			uint32_t v = mark + i * 0x01010101u;
			uint32_t b = i * 4u;

			st_buf[b] = (uint8_t)v;
			st_buf[b + 1u] = (uint8_t)(v >> 8u);
			st_buf[b + 2u] = (uint8_t)(v >> 16u);
			st_buf[b + 3u] = (uint8_t)(v >> 24u);
		}
		if (x1600_sd_write_blocks(X1600_SD_TF, scratch_lba, 1u,
					  st_buf) != 0) {
			st_puts("[sd] FAIL write\r\n");
			fail = 1;
		} else {
			uint32_t b;

			for (b = 0u; b < 512u; b++)
				st_buf[b] = 0u;
			if (x1600_sd_read_blocks(X1600_SD_TF, scratch_lba,
						 1u, st_buf) != 0) {
				st_puts("[sd] FAIL verify read\r\n");
				fail = 1;
			} else {
				uint32_t ok = 1u;

				for (i = 0u; i < 512u / 4u; i++) {
					uint32_t v = mark + i * 0x01010101u;
					uint32_t o = i * 4u;
					uint32_t r = (uint32_t)st_buf[o] |
						     ((uint32_t)st_buf[o + 1u]
						      << 8u) |
						     ((uint32_t)st_buf[o + 2u]
						      << 16u) |
						     ((uint32_t)st_buf[o + 3u]
						      << 24u);

					if (r != v) {
						ok = 0u;
						break;
					}
				}
				st_puts(ok ? "[sd] verify ok\r\n"
					   : "[sd] FAIL verify data\r\n");
				if (!ok)
					fail = 1;
			}
		}
	}

	st_puts(fail ? "[sd] selftest FAILED\r\n"
		     : "[sd] selftest PASS\r\n");
	return fail ? -1 : 0;
}
