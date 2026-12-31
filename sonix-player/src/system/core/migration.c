#include "migration.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config.h"

#ifndef HONTOH_LEGACY_DIR
#define HONTOH_LEGACY_DIR "/usr/data"
#endif
#ifndef HONTOH_STOCK_DIR
#define HONTOH_STOCK_DIR "/usr/data"
#endif
#ifndef HONTOH_LANGUAGE_DIR
#define HONTOH_LANGUAGE_DIR "/usr/resource/sonix/language"
#endif

#define LINE_MAX_LEN 512

static char *trim(char *s) {
	while (*s && isspace((unsigned char)*s)) s++;
	char *end = s + strlen(s);
	while (end > s && isspace((unsigned char)end[-1])) *--end = '\0';
	return s;
}

static void lower_copy(char *dst, size_t n, const char *src) {
	size_t i = 0;
	for (; src[i] && i + 1 < n; i++) dst[i] = (char)tolower((unsigned char)src[i]);
	dst[i] = '\0';
}

int hontoh_mkdir_parent(const char *path) {
	if (!path) return -1;
	char buf[600];
	snprintf(buf, sizeof(buf), "%s", path);
	char *slash = strrchr(buf, '/');
	if (!slash) return 0;
	*slash = '\0';
	if (!buf[0]) return 0;
	for (char *p = buf + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(buf, 0755) != 0 && errno != EEXIST) return -1;
			*p = '/';
		}
	}
	if (mkdir(buf, 0755) != 0 && errno != EEXIST) return -1;
	return 0;
}

static bool file_exists(const char *path) {
	struct stat st;
	return path && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static bool set_if_unset(const char *section, const char *key, const char *value) {
	if (!value || !value[0]) return false;
	if (config_get(section, key, NULL) != NULL) return false;
	config_set(section, key, value);
	return true;
}

static bool set_int_if_unset(const char *section, const char *key, long value) {
	char text[32];
	snprintf(text, sizeof(text), "%ld", value);
	return set_if_unset(section, key, text);
}

static bool parse_bool(const char *v) {
	if (!v) return false;
	if (v[0] == '1' || v[0] == 't' || v[0] == 'T' || v[0] == 'y' || v[0] == 'Y') return true;
	if (strcasecmp(v, "on") == 0 || strcasecmp(v, "true") == 0 || strcasecmp(v, "yes") == 0) return true;
	return false;
}

static bool parse_long(const char *v, long *out) {
	if (!v || !*v) return false;
	char *end = NULL;
	long n = strtol(v, &end, 10);
	if (end == v) return false;
	*out = n;
	return true;
}

static const char *map_stock_language(const char *code) {
	if (!code) return NULL;
	size_t n = strlen(code);
	char buf[32];
	if (n >= sizeof(buf)) return NULL;
	lower_copy(buf, sizeof(buf), code);
	/* The stock firmware stores locale codes such as en_us or zh_cn. */
	(void)HONTOH_LANGUAGE_DIR;
	if (strncmp(buf, "en", 2) == 0) return "English";
	if (strncmp(buf, "ja", 2) == 0 || strcmp(buf, "jp") == 0) return "Japanese";
	if (strncmp(buf, "de", 2) == 0) return "Deutsch";
	if (strncmp(buf, "es", 2) == 0) return "Español";
	if (strncmp(buf, "fr", 2) == 0) return "Français";
	if (strncmp(buf, "it", 2) == 0) return "Italiano";
	if (strncmp(buf, "ko", 2) == 0) return "Korean";
	if (strncmp(buf, "nl", 2) == 0) return "Nederlands";
	if (strncmp(buf, "pl", 2) == 0) return "Polski";
	if (strncmp(buf, "pt", 2) == 0) return "Português BR";
	if (strncmp(buf, "ru", 2) == 0) return "Russian";
	if (strncmp(buf, "uk", 2) == 0) return "Ukrainian";
	return "English";
}

static int *g_applied;
static int g_stock_section_play, g_stock_section_eq, g_stock_section_mseb;

static void apply_stock_kv(const char *raw_section, const char *raw_key, const char *value) {
	char key[64], val[160];
	lower_copy(key, sizeof(key), raw_key);
	snprintf(val, sizeof(val), "%s", value ? value : "");
	char *v = trim(val);
	long num = 0;
	bool has_num = parse_long(v, &num);
	int added = 0;

	/* --- playback / audio --- */
	if (strcmp(key, "language") == 0 || strcmp(key, "lang") == 0 || strcmp(key, "language_code") == 0) {
		const char *name = map_stock_language(v);
		if (name && set_if_unset("ui", "language", name)) added = 1;
	} else if (strcmp(key, "play_mode") == 0) {
		long mode = 0;
		if (strcmp(v, "single") == 0) mode = 2;      /* REPEAT_ONE */
		else if (strcmp(v, "loop") == 0) mode = 1;  /* REPEAT_ALL */
		else if (strcmp(v, "random") == 0 || strcmp(v, "shuffle") == 0) mode = 3;
		else if (strcmp(v, "order") == 0 || strcmp(v, "normal") == 0) mode = 0;
		else if (!has_num) return;
		else if (num == 1) mode = 2;
		else if (num == 2) mode = 1;
		else if (num == 3) mode = 3;
		if (set_int_if_unset("player", "playback_mode", mode)) added = 1;
	} else if (strcmp(key, "gapless") == 0 || strcmp(key, "gapless_play") == 0) {
		if (set_int_if_unset("audio", "gapless", parse_bool(v) || (has_num && num != 0) ? 1 : 0)) added = 1;
	} else if (strcmp(key, "fade") == 0 || strcmp(key, "fade_enable") == 0) {
		if (set_int_if_unset("audio", "fade", parse_bool(v) || (has_num && num != 0) ? 1 : 0)) added = 1;
	} else if (strcmp(key, "fade_time") == 0 || strcmp(key, "crossfade_seconds") == 0) {
		if (has_num && num >= 1 && num <= 10 && set_int_if_unset("audio", "fade_seconds", num)) added = 1;
	} else if (strcmp(key, "replaygain") == 0 || strcmp(key, "replaygain_type") == 0) {
		long mode = 0;
		if (strstr(v, "track")) mode = 1;
		else if (strstr(v, "album")) mode = 2;
		else if (strcmp(v, "off") == 0 || strcmp(v, "none") == 0) mode = 0;
		else if (has_num && num >= 0 && num <= 3) mode = num;
		if (set_int_if_unset("audio", "replaygain", mode)) added = 1;
	} else if (strcmp(key, "break_point") == 0 || strcmp(key, "resume_play") == 0) {
		if (set_int_if_unset("player", "remember_track", parse_bool(v) ? 1 : 0)) added = 1;
	} else if (strcmp(key, "balance_value") == 0 || strcmp(key, "balance") == 0) {
		char *endp = NULL;
		double db = strtod(v, &endp);
		if (endp != v) {
			long tenths = (long)(db * 10.0 + (db >= 0 ? 0.5 : -0.5));
			if (tenths < -200) tenths = -200;
			if (tenths > 200) tenths = 200;
			if (set_int_if_unset("balance", "value", tenths)) added = 1;
			if (tenths != 0 && set_int_if_unset("balance", "enabled", 1)) added = 1;
		}
	} else if (strcmp(key, "sound_field_enable") == 0 || strcmp(key, "sound_field") == 0) {
		if (set_int_if_unset("soundfield", "enabled", parse_bool(v) || (has_num && num) ? 1 : 0)) added = 1;
	} else if (strcmp(key, "sound_value") == 0 || strcmp(key, "soundfield_value") == 0) {
		if (has_num && set_int_if_unset("soundfield", "width", num)) added = 1;
	} else if (strcmp(key, "max_vol") == 0 || strcmp(key, "max_volume") == 0) {
		if (has_num && num > 0 && num < 100 && set_int_if_unset("audio", "volume_limit", 1)) added = 1;
	} else if (strcmp(key, "digital_filter") == 0 || strcmp(key, "dac_filter") == 0) {
		if (has_num && num >= 0 && num <= 8 && set_int_if_unset("audio", "dac_filter", num)) added = 1;
	} else if (strcmp(key, "minimum_phase") == 0) {
		if ((parse_bool(v) || (has_num && num)) && set_int_if_unset("audio", "dac_filter", 1)) added = 1;
	} else if (strcmp(key, "dsd_gain") == 0) {
		if (has_num && num >= 0 && num <= 6 && set_int_if_unset("audio", "dsd_gain", num)) added = 1;
	} else if (strcmp(key, "bt_name") == 0 || strcmp(key, "device_name") == 0) {
		if (set_if_unset("wireless", "bt_name", v)) added = 1;
	} else if (strcmp(key, "dark_theme_enable") == 0) {
		if (set_if_unset("ui", "theme", parse_bool(v) || (has_num && num) ? "dark" : "light")) added = 1;
	} else if (strcmp(key, "default_vol") == 0 && has_num && num >= 0 && num <= 100) {
		if (set_int_if_unset("player", "volume", num)) added = 1;
	}

	/* --- equalizer --- */
	if (strcmp(key, "eq_switch") == 0 || strcmp(key, "geq_enable") == 0 || strcmp(key, "eq_enable") == 0) {
		if (set_int_if_unset("eq", "enabled", parse_bool(v) || (has_num && num) ? 1 : 0)) added = 1;
	} else if (strcmp(key, "mseb_sw") == 0 || strcmp(key, "mseb_enable") == 0 || strcmp(key, "mseb") == 0) {
		if (set_int_if_unset("mseb", "enabled", parse_bool(v) || (has_num && num) ? 1 : 0)) added = 1;
	}
	int idx = -1;
	long band_db = 0;
	if (sscanf(key, "eq_band%d", &idx) == 1 || sscanf(key, "geq_band%d", &idx) == 1 ||
		sscanf(key, "band%d", &idx) == 1 || sscanf(key, "geq_b%d", &idx) == 1 ||
		sscanf(key, "eq_b%d", &idx) == 1) {
		if (idx >= 0 && idx < 10 && has_num && parse_long(v, &band_db)) {
			if (band_db < -12) band_db = -12;
			if (band_db > 12) band_db = 12;
			char hkey[16];
			snprintf(hkey, sizeof(hkey), "band%d", idx);
			if (set_int_if_unset("eq", hkey, band_db)) added = 1;
		}
	}
	if (sscanf(key, "mseb_v%d", &idx) == 1 || sscanf(key, "mseb_b%d", &idx) == 1 ||
		sscanf(key, "v%d", &idx) == 1) {
		if (idx >= 0 && idx < 10 && has_num) {
			if (num < -100) num = -100;
			if (num > 100) num = 100;
			char hkey[16];
			snprintf(hkey, sizeof(hkey), "v%d", idx);
			if (set_int_if_unset("mseb", hkey, num)) added = 1;
		}
	}

	(void)raw_section;
	(void)g_stock_section_play;
	(void)g_stock_section_eq;
	(void)g_stock_section_mseb;
	if (added) (*g_applied)++;
}

static void read_legacy_ini(const char *path, bool stock_map, int *applied) {
	FILE *f = fopen(path, "r");
	if (!f) return;
	char line[LINE_MAX_LEN];
	char section[32] = "";
	while (fgets(line, sizeof(line), f)) {
		char *text = trim(line);
		if (!text[0] || text[0] == '#' || text[0] == ';') continue;
		if (text[0] == '[') {
			char *close = strchr(text, ']');
			if (close) { *close = '\0'; snprintf(section, sizeof(section), "%s", trim(text + 1)); }
			continue;
		}
		char *eq = strchr(text, '=');
		if (!eq) continue;
		*eq = '\0';
		char *key = trim(text);
		char *val = trim(eq + 1);
		if (!key[0]) continue;
		if (stock_map) {
			char keycopy[64];
			snprintf(keycopy, sizeof(keycopy), "%s", key);
			apply_stock_kv(section, keycopy, val);
		} else {
			/* SonixOS settings are already in Hontoh's INI schema. */
			const char *sec = section[0] ? section : "ui";
			config_set(sec, key, val);
			(*applied)++;
		}
	}
	fclose(f);
}

static int read_stock_dir(const char *dir, const char *file, bool stock_map) {
	char path[600];
	snprintf(path, sizeof(path), "%s/%s", dir, file);
	if (!file_exists(path)) return 0;
	int before = *g_applied;
	read_legacy_ini(path, stock_map, g_applied);
	return *g_applied - before;
}

int hontoh_migrate_settings(const char *new_config_path, bool new_file_missing) {
	(void)new_config_path;
	bool force = getenv("SONIX_MIGRATE") && strcmp(getenv("SONIX_MIGRATE"), "1") == 0;
	if (!new_file_missing && !force) return 0;

	int applied = 0;
	g_applied = &applied;
	int before = applied;
	const char *legacy_dir = getenv("HONTOH_LEGACY_DIR");
	if (!legacy_dir || !legacy_dir[0]) legacy_dir = HONTOH_LEGACY_DIR;
	const char *stock_dir = getenv("HONTOH_STOCK_DIR");
	if (!stock_dir || !stock_dir[0]) stock_dir = HONTOH_STOCK_DIR;

	/* 1. Stock TempoTec/HiBy settings (lower precedence). */
	bool stock_seen = false;
	static const char *const STOCK_FILES[] = {
		"user.ini", "play_settings.ini", "eq.ini", "mseb.ini",
		"language.ini", "bluetooth.ini", "net_settings.ini", "sys_set.ini",
	};
	for (size_t i = 0; i < sizeof(STOCK_FILES) / sizeof(STOCK_FILES[0]); i++) {
		char p[600];
		snprintf(p, sizeof(p), "%s/%s", stock_dir, STOCK_FILES[i]);
		if (file_exists(p)) stock_seen = true;
		read_stock_dir(stock_dir, STOCK_FILES[i], true);
	}
	/* Stock dark-theme switch (plain file, not INI). */
	{
		char p[600];
		snprintf(p, sizeof(p), "%s/dark_theme_enable", stock_dir);
		FILE *f = fopen(p, "r");
		if (f) {
			char v[16] = "";
			if (fgets(v, sizeof(v), f)) {
				if (set_if_unset("ui", "theme", parse_bool(trim(v)) ? "dark" : "light")) applied++;
				stock_seen = true;
			}
			fclose(f);
		}
	}
	/* Stock user.json: flat "key": value pairs, mapped through the same table. */
	{
		char p[600];
		snprintf(p, sizeof(p), "%s/user.json", stock_dir);
		FILE *f = fopen(p, "r");
		if (f) {
			char buf[4096];
			size_t n = fread(buf, 1, sizeof(buf) - 1, f);
			buf[n] = '\0';
			fclose(f);
			stock_seen = true;
			char *pcur = buf;
			while ((pcur = strchr(pcur, '"')) != NULL) {
				char *kstart = pcur + 1;
				char *kend = strchr(kstart, '"');
				if (!kend) break;
				char *colon = strchr(kend, ':');
				if (!colon) break;
				*kend = '\0';
				char *vstart = colon + 1;
				while (*vstart && isspace((unsigned char)*vstart)) vstart++;
				char valbuf[160] = "";
				if (*vstart == '"') {
					char *vend = strchr(vstart + 1, '"');
					if (vend) {
						size_t len = (size_t)(vend - vstart - 1);
						if (len >= sizeof(valbuf)) len = sizeof(valbuf) - 1;
						memcpy(valbuf, vstart + 1, len);
						valbuf[len] = '\0';
						pcur = vend + 1;
					} else break;
				} else {
					char *vend = vstart;
					while (*vend && *vend != ',' && *vend != '}' && !isspace((unsigned char)*vend)) vend++;
					size_t len = (size_t)(vend - vstart);
					if (len >= sizeof(valbuf)) len = sizeof(valbuf) - 1;
					memcpy(valbuf, vstart, len);
					valbuf[len] = '\0';
					pcur = vend;
				}
				char kcopy[64];
				snprintf(kcopy, sizeof(kcopy), "%s", kstart);
				apply_stock_kv("", kcopy, valbuf);
			}
		}
	}
	/* Stock menu_cfg indicates a stock firmware was present. Clear marker is
	 * handled by factoryreset; we merely record the legacy source. */
	{
		char p[600];
		snprintf(p, sizeof(p), "%s/menu_cfg", stock_dir);
		if (file_exists(p)) stock_seen = true;
	}

	/* 2. SonixOS settings (higher precedence): import every key verbatim. */
	char legacy_path[600];
	snprintf(legacy_path, sizeof(legacy_path), "%s/device_config.ini", legacy_dir);
	bool sonix_seen = file_exists(legacy_path);
	if (sonix_seen) {
		/* SonixOS values override anything the stock migration just added. */
		FILE *f = fopen(legacy_path, "r");
		if (f) {
			fclose(f);
			/* Clear stock-only keys? Keeping stock keys not present in SonixOS is
			 * harmless and preserves more of the user's setup.  Overwrite all
			 * SonixOS entries by reading them directly with config_set. */
			read_legacy_ini(legacy_path, false, g_applied);
		}
	}

	if (stock_seen || sonix_seen) {
		const char *source = sonix_seen ? (stock_seen ? "sonixos+stock" : "sonixos") : "stock";
		config_set("system", "migrated_from", source);
		char count[32];
		snprintf(count, sizeof(count), "%d", applied);
		config_set("system", "migrated_keys", count);
		config_save();
		printf("hontoh-migration: imported from %s (%d settings)\n", source, applied);
	}
	(void)before;
	return applied;
}

bool hontoh_migrate_ebook(const char *legacy_path, const char *new_path) {
	if (!legacy_path || !new_path || !legacy_path[0] || !new_path[0]) return false;
	if (file_exists(new_path)) return false;
	if (!file_exists(legacy_path)) return false;
	hontoh_mkdir_parent(new_path);
	FILE *in = fopen(legacy_path, "rb");
	if (!in) return false;
	FILE *out = fopen(new_path, "wb");
	if (!out) { fclose(in); return false; }
	char buf[4096];
	size_t n;
	bool ok = true;
	while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
		if (fwrite(buf, 1, n, out) != n) { ok = false; break; }
	}
	if (fflush(out) != 0) ok = false;
	fclose(out);
	fclose(in);
	if (!ok) unlink(new_path);
	else printf("hontoh-migration: copied ebook state to %s\n", new_path);
	return ok;
}
