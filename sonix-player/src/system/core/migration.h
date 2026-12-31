#ifndef HONTOH_MIGRATION_H
#define HONTOH_MIGRATION_H

#include <stdbool.h>

// First-run migration into Hontoh.
//
// Hontoh keeps its own settings under /usr/data/hontoh/ and imports what it
// can from the two firmwares a V1 may be coming from:
//
//   * the current SonixOS firmware (/usr/data/device_config.ini and its
//     ebook_config.ini), copied section by section so every existing Sonix
//     feature keeps its setting;
//   * the TempoTec/HiBy stock firmware (menu_cfg, user.ini, play_settings.ini,
//     eq.ini, mseb.ini, language.ini, bluetooth.ini, dark_theme_enable,
//     user.json), mapped key by key onto Hontoh's [audio], [eq], [mseb],
//     [player], [ui], [balance], [soundfield] and [wireless] sections.
//
// SonixOS values take precedence over stock values when both exist.  The
// migration is idempotent: it runs when the new config file is absent or when
// SONIX_MIGRATE=1 is set, and never deletes the legacy files.
//
// Call hontoh_migrate_settings() after config_init() and before anything reads
// the settings.  The caller saves the config after the first-start data clear
// (factoryreset_clear_stock_data()), so imported values survive that wipe.

// Returns the number of settings imported (0 when nothing was found).
int hontoh_migrate_settings(const char *new_config_path, bool new_file_missing);

// Copies the SonixOS ebook state (reading positions, bookmarks) to the Hontoh
// ebook config path when the new file does not exist yet.  Returns true when a
// file was copied.
bool hontoh_migrate_ebook(const char *legacy_path, const char *new_path);

// Makes sure the directory that holds a file exists (mkdir -p).  Returns 0 on
// success.
int hontoh_mkdir_parent(const char *path);

#endif /* HONTOH_MIGRATION_H */
