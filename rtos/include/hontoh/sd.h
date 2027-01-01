#ifndef HONTOH_SD_H
#define HONTOH_SD_H

#include <stdint.h>

#define X1600_SD_TF   0   /* MSC1 @ 0x13460000, 4-bit, CD PB22, pwr PA13 */
#define X1600_SD_WIFI 1   /* MSC0 @ 0x13450000, AIC8800/Broadcom SDIO */

struct hontoh_sdcard_info {
	int present;
	int high_capacity;
	uint32_t rca;
	uint32_t ocr;
	uint32_t capacity_blocks;  /* 512-byte blocks */
	uint32_t block_size;
	uint32_t max_speed_khz;
	char product_name[8];
};

int x1600_sd_init(int slot);
int x1600_sd_card_present(int slot);
int x1600_sd_get_info(int slot, struct hontoh_sdcard_info *info);
int x1600_sd_read_blocks(int slot, uint32_t lba, uint32_t count, void *buf);
int x1600_sd_write_blocks(int slot, uint32_t lba, uint32_t count,
			  const void *buf);

#endif /* HONTOH_SD_H */
