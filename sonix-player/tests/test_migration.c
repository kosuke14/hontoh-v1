/* Host test for Hontoh first-run migration from SonixOS and stock firmware. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/system/core/config.h"
#include "src/system/core/migration.h"

static void write_file(const char *path, const char *text) {
	assert(hontoh_mkdir_parent(path) == 0);
	FILE *f = fopen(path, "w");
	assert(f);
	fputs(text, f);
	assert(fclose(f) == 0);
}

int main(void) {
	char root[] = "/tmp/hontoh-migrate-XXXXXX";
	assert(mkdtemp(root));
	char legacy[256], stock[256], out[256], ebook_old[512], ebook_new[512];
	snprintf(legacy, sizeof(legacy), "%s/legacy", root);
	snprintf(stock, sizeof(stock), "%s/stock", root);
	snprintf(out, sizeof(out), "%s/out", root);
	snprintf(ebook_old, sizeof(ebook_old), "%s/ebook_config.ini", legacy);
	snprintf(ebook_new, sizeof(ebook_new), "%s/hontoh/ebook_config.ini", out);

	write_file("/tmp/hontoh-unused", ""); // ensure helper works
	remove("/tmp/hontoh-unused");

	/* Stock firmware data. */
	char p[512];
	snprintf(p, sizeof(p), "%s/menu_cfg", stock);
	write_file(p, "x\n");
	snprintf(p, sizeof(p), "%s/user.ini", stock);
	write_file(p, "language=en_us\ndark_theme_enable=1\n");
	snprintf(p, sizeof(p), "%s/play_settings.ini", stock);
	write_file(p, "[play]\nplay_mode=loop\ngapless_play=1\nfade=1\nreplaygain_type=album_gain\nbreak_point=1\nbalance_value=2.0\n");
	snprintf(p, sizeof(p), "%s/eq.ini", stock);
	write_file(p, "eq_switch=1\neq_band0=4\neq_band1=-2\n");
	snprintf(p, sizeof(p), "%s/mseb.ini", stock);
	write_file(p, "mseb_sw=1\nmseb_v0=12\n");
	snprintf(p, sizeof(p), "%s/bluetooth.ini", stock);
	write_file(p, "bt_name=V1-Stock\n");

	/* SonixOS config: must override stock keys it contains. */
	snprintf(p, sizeof(p), "%s/device_config.ini", legacy);
	write_file(p, "[ui]\nlanguage=Japanese\ntheme=amber-on-black\n[audio]\ngapless=0\nfade=1\n[eq]\nenabled=0\nband0=7\n[applemusic]\nquality=3\natmos=1\n");
	write_file(ebook_old, "[ebook]\nbook1=42\n");

	char new_cfg[512];
	snprintf(new_cfg, sizeof(new_cfg), "%s/hontoh/device_config.ini", out);
	assert(hontoh_mkdir_parent(new_cfg) == 0);
	setenv("HONTOH_LEGACY_DIR", legacy, 1);
	setenv("HONTOH_STOCK_DIR", stock, 1);
	assert(!config_init(new_cfg));
	int n = hontoh_migrate_settings(new_cfg, true);
	assert(n > 0);
	assert(strcmp(config_get("system", "migrated_from", ""), "sonixos+stock") == 0);
	assert(strcmp(config_get("ui", "language", ""), "Japanese") == 0);
	assert(strcmp(config_get("ui", "theme", ""), "amber-on-black") == 0);
	assert(config_get_int("audio", "gapless", -1) == 0);       /* SonixOS wins */
	assert(config_get_int("eq", "enabled", -1) == 0);          /* SonixOS wins */
	assert(config_get_int("eq", "band0", -1) == 7);            /* SonixOS wins */
	assert(config_get_int("eq", "band1", -1) == -2);           /* stock kept */
	assert(config_get_int("player", "playback_mode", -1) == 1);/* stock loop */
	assert(config_get_int("audio", "replaygain", -1) == 2);    /* stock album */
	assert(config_get_int("player", "remember_track", -1) == 1);
	assert(config_get_int("balance", "enabled", -1) == 1);
	assert(config_get_int("balance", "value", -1) == 20);
	assert(config_get_int("mseb", "enabled", -1) == 1);
	assert(config_get_int("mseb", "v0", -1) == 12);
	assert(strcmp(config_get("wireless", "bt_name", ""), "V1-Stock") == 0);
	assert(config_get_int("applemusic", "quality", -1) == 3);
	assert(config_get_int("applemusic", "atmos", -1) == 1);

	/* Reload from disk confirms config_save wrote /usr/data/hontoh equivalent. */
	assert(config_init(new_cfg));
	assert(strcmp(config_get("ui", "language", ""), "Japanese") == 0);

	/* Ebook state copy. */
	assert(hontoh_migrate_ebook(ebook_old, ebook_new));
	FILE *ef = fopen(ebook_new, "r");
	assert(ef);
	char line[64];
	assert(fgets(line, sizeof(line), ef) && strstr(line, "[ebook]"));
	fclose(ef);
	assert(!hontoh_migrate_ebook(ebook_old, ebook_new)); /* idempotent */

	/* Pure stock migration in a fresh directory. */
	char out2[256], new2[512], stock2[256];
	snprintf(out2, sizeof(out2), "%s/out2", root);
	snprintf(new2, sizeof(new2), "%s/st.config", out2);
	snprintf(stock2, sizeof(stock2), "%s/stock2", root);
	snprintf(p, sizeof(p), "%s/user.ini", stock2);
	write_file(p, "language=ja\ndark_theme_enable=0\n");
	snprintf(p, sizeof(p), "%s/eq.ini", stock2);
	write_file(p, "geq_enable=1\ngeq_b3=5\n");
	char empty_legacy[256];
	snprintf(empty_legacy, sizeof(empty_legacy), "%s/empty", root);
	mkdir(empty_legacy, 0700);
	setenv("HONTOH_LEGACY_DIR", empty_legacy, 1);
	setenv("HONTOH_STOCK_DIR", stock2, 1);
	assert(hontoh_mkdir_parent(new2) == 0);
	assert(!config_init(new2));
	assert(hontoh_migrate_settings(new2, true) > 0);
	assert(strcmp(config_get("system", "migrated_from", ""), "stock") == 0);
	assert(strcmp(config_get("ui", "language", ""), "Japanese") == 0);
	assert(strcmp(config_get("ui", "theme", ""), "light") == 0);
	assert(config_get_int("eq", "enabled", -1) == 1);
	assert(config_get_int("eq", "band3", -1) == 5);

	printf("PASS migration (SonixOS + stock firmware settings)\n");
	return 0;
}
