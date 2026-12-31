# Settings migration

Hontoh stores its settings in a dedicated directory:

- `/usr/data/hontoh/device_config.ini`
- `/usr/data/hontoh/ebook_config.ini`

On first boot (when the Hontoh config file is missing), the player imports
settings automatically. The legacy files are never deleted, so reverting to the
previous firmware keeps its settings intact. Set `SONIX_MIGRATE=1` to rerun the
import over an existing Hontoh configuration.

## From current SonixOS

`/usr/data/device_config.ini` is read section by section and every key is
copied into the Hontoh config. This covers all SonixOS settings: theme and
accent, audio/DAC/EQ/PEQ/MSEB, Apple Music quality and Atmos, streaming
services, plugins, playback, power and appearance. The reading positions and
bookmarks in `/usr/data/ebook_config.ini` are copied to the new ebook config.

## From stock TempoTec/HiBy firmware

When SonixOS settings are not present (for example, a fresh install over the
stock firmware), Hontoh reads the stock files in `/usr/data`:

- `menu_cfg`, `user.ini`, `play_settings.ini`, `eq.ini`, `mseb.ini`,
  `language.ini`, `bluetooth.ini`, `net_settings.ini`, `sys_set.ini`,
  `dark_theme_enable`, `user.json`.

Mapped settings include:

| Stock key | Hontoh setting |
| --- | --- |
| `language` / `lang` | `[ui] language` (locale recoded to a shipped language file) |
| `play_mode` (`single`/`loop`/`order`/`random`) | `[player] playback_mode` |
| `gapless_play` / `gapless` | `[audio] gapless` |
| `fade` / `fade_time` | `[audio] fade`, `[audio] fade_seconds` |
| `replaygain_type` | `[audio] replaygain` |
| `break_point` | `[player] remember_track` |
| `balance` / `balance_value` | `[balance] value` (tenths) and `[balance] enabled` |
| `sound_field*` | `[soundfield] enabled` / `width` |
| `max_vol` | `[audio] volume_limit` |
| `digital_filter` / `minimum_phase` | `[audio] dac_filter` |
| `dsd_gain` | `[audio] dsd_gain` |
| `eq_switch` / `geq_enable`, `eq_bandN` / `geq_bN` | `[eq] enabled`, `[eq] bandN` |
| `mseb_sw`, `mseb_vN` / `vN` | `[mseb] enabled`, `[mseb] vN` |
| `bt_name` | `[wireless] bt_name` |
| `dark_theme_enable` | `[ui] theme` (`dark`/`light`) |

When both stock and SonixOS settings exist, SonixOS values take precedence.
The import source and key count are recorded in
`[system] migrated_from` / `[system] migrated_keys`.

## First-start cleanup

`factoryreset_clear_stock_data()` still removes the stock firmware's own data
on a first start over stock, but the imported settings are held in memory and
written to `/usr/data/hontoh/` afterwards. A factory reset deletes the Hontoh
configuration as well.
