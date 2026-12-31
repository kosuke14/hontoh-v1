#!/usr/bin/env python3
"""Material Symbols Rounded icon set for Hontoh.

Replaces the monochrome UI glyphs under assets/icons with Google's Material
Symbols Rounded (outline/default and fill1 variants), and regenerates the
coloured home/section tile PNG artwork in a Material You tonal style from the
same symbols.

Usage:
    python3 tools/material_symbols.py            # use cached/downloaded symbols
    python3 tools/svg_to_lvgl.py                 # rebuild icons.c / icons.h
    python3 tools/main_menu_icons.py             # rebuild native home glyphs

The generated assets are committed, so normal firmware builds need neither
Python nor network access.
"""
import io
import os
import sys
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ICON_DIR = ROOT / "assets" / "icons"
SYMBOL_DIR = ROOT / "assets" / "material_symbols"
BASE_URL = "https://fonts.gstatic.com/s/i/short-term/release/materialsymbolsrounded/%s/%s/24px.svg"

# assets/icons/<file>.svg -> Material Symbols Rounded name, or (name, variant).
# None keeps bespoke artwork (Apple AirPods, brand marks, quality badges).
SVG_MAP = {
    "adaptive.svg": ("noise_aware", "default"),
    "airplane-quick.svg": "flight",
    "airplay-page-icon.svg": "cast",
    "airplay-status.svg": "cast",
    "album.svg": "album",
    "arrow-down-up.svg": "swap_vert",
    "artist-album.svg": "person",
    "artist.svg": "person",
    "audio-waveform.svg": "graphic_eq",
    "autoeq-update.svg": "tune",
    "badapple.svg": "movie",
    "battery-charging-body.svg": "battery_charging_full",
    "battery-charging-bolt.svg": ("bolt", "fill1"),
    "battery.svg": "battery_full",
    "bird.svg": "flutter_dash",
    "bluetooth-connecting.svg": "bluetooth_searching",
    "bluetooth-receiver.svg": "settings_input_antenna",
    "bluetooth-search.svg": "bluetooth_searching",
    "bluetooth-status.svg": "bluetooth",
    "bluetooth.svg": "bluetooth",
    "book-finished.svg": "task_alt",
    "book-headphones.svg": "auto_stories",
    "book-theme.svg": "palette",
    "bookmark-check.svg": "bookmark_added",
    "bookmark.svg": "bookmark",
    "calculator.svg": "calculate",
    "calendar-arrow-down.svg": "event",
    "calendar-arrow-up.svg": "event_available",
    "caps-lock.svg": "keyboard_capslock",
    "change_codec_receiver.svg": "swap_horiz",
    "chapter.svg": "menu_book",
    "chart-column.svg": "bar_chart",
    "check.svg": "check",
    "chevron-left.svg": "chevron_left",
    "chevron-right.svg": "chevron_right",
    "chevron-up.svg": "expand_less",
    "circle-alert.svg": "error",
    "circle-check.svg": "check_circle",
    "circle-play.svg": "play_circle",
    "close.svg": "close",
    "control-center-line.svg": "horizontal_rule",
    "crossfeed-quick.svg": "surround_sound",
    "custom-radio.svg": "radio",
    "database-check.svg": "fact_check",
    "database-search.svg": "manage_search",
    "delete.svg": "backspace",
    "dlna-page-icon.svg": "devices",
    "dlna-quick.svg": "devices",
    "download.svg": "download",
    "ebook-cover.svg": "book",
    "ellipsis-vertical.svg": "more_vert",
    "enter.svg": "keyboard_return",
    "equalizer.svg": "equalizer",
    "eye-off.svg": "visibility_off",
    "eye.svg": "visibility",
    "fade-track.svg": "gradient",
    "fast-turn.svg": "fast_forward",
    "file.svg": "description",
    "files-audiobook.svg": "auto_stories",
    "files-book.svg": "menu_book",
    "files-gamepad.svg": "sports_esports",
    "files-image.svg": "image",
    "files-music.svg": "music_note",
    "files-playlist.svg": "queue_music",
    "files-text.svg": "article",
    "files-update.svg": "sync",
    "flag.svg": "flag",
    "folder-new.svg": "create_new_folder",
    "folder-root.svg": "folder_open",
    "folder.svg": "folder",
    "font-settings.svg": "format_size",
    "game-2048.svg": "grid_view",
    "game-dino.svg": "pets",
    "game-snake.svg": "route",
    "gapless-off-quick.svg": "link_off",
    "gapless-on-quick.svg": "link",
    "genre.svg": "category",
    "globe.svg": "public",
    "grip-horizontal.svg": "drag_handle",
    "headphones.svg": "headphones",
    "heart-outline.svg": "favorite",
    "heart.svg": ("favorite", "fill1"),
    "high-gain.svg": "trending_up",
    "history.svg": "history",
    "import.svg": "upload_file",
    "infinity.svg": "all_inclusive",
    "keylock-quick.svg": "lock",
    "layout-grid.svg": "grid_view",
    "layout-list.svg": "view_list",
    "led-quick.svg": "lightbulb",
    "lineout.svg": "speaker",
    "list-a-z.svg": "sort_by_alpha",
    "list-music.svg": "queue_music",
    "list-ordered.svg": "format_list_numbered",
    "list-plus.svg": "playlist_add",
    "list-queue.svg": "playlist_play",
    "list-x.svg": "playlist_remove",
    "list-z-a.svg": "arrow_downward",
    "load-state.svg": "history",
    "loader-circle.svg": "progress_activity",
    "log-out.svg": "logout",
    "low-gain.svg": "trending_down",
    "lyrics-search.svg": "lyrics",
    "monitor.svg": "desktop_windows",
    "mono-quick.svg": "looks_one",
    "most-played.svg": "bar_chart",
    "move-vertical.svg": "swap_vert",
    "mseb.svg": "tune",
    "music-2.svg": "music_note",
    "music-note.svg": "music_note",
    "music-settings.svg": "tune",
    "music.svg": "music_note",
    "next_10.svg": "forward_10",
    "next_30.svg": "forward_30",
    "next_60.svg": "fast_forward",
    "noise-cancellation.svg": ("noise_control_on", "default"),
    "noise-control-off.svg": "noise_control_off",
    "nos.svg": "stairs",
    "notes.svg": "sticky_note_2",
    "now-playing.svg": "graphic_eq",
    "pause-status.svg": "pause",
    "pause.svg": ("pause", "fill1"),
    "pencil.svg": "edit",
    "peq.svg": "tune",
    "play-speed.svg": "speed",
    "play-status.svg": ("play_arrow", "fill1"),
    "play.svg": ("play_arrow", "fill1"),
    "playlist-overwrite-alert.svg": "playlist_remove",
    "plus.svg": "add",
    "podcast-downloaded.svg": "download_done",
    "podcast-episodes.svg": "podcasts",
    "podcast-list.svg": "podcasts",
    "power-menu-quick.svg": "power_settings_new",
    "power-off.svg": "power_settings_new",
    "prev_10.svg": "replay_10",
    "prev_30.svg": "replay_30",
    "prev_60.svg": "fast_rewind",
    "qobuz-quality.svg": "high_quality",
    "radio-player.svg": "radio",
    "radio-quality.svg": "high_quality",
    "radio-recent.svg": "history",
    "reboot.svg": "restart_alt",
    "refresh.svg": "refresh",
    "repeat-1.svg": "repeat_one",
    "repeat-off.svg": "repeat",
    "repeat.svg": "repeat",
    "replaygain-quick.svg": "graphic_eq",
    "reset.svg": "restart_alt",
    "rotate-quick.svg": "screen_rotation",
    "save-state.svg": "save",
    "screen-off-quick.svg": "dark_mode",
    "scroll-turn.svg": "swap_vert",
    "search.svg": "search",
    "settings-more.svg": "apps",
    "settings-plugins.svg": "extension",
    "shift.svg": "arrow_upward",
    "shuffle-repeat.svg": ("shuffle", "fill1"),
    "shuffle.svg": "shuffle",
    "skip-back.svg": "skip_previous",
    "skip-forward.svg": "skip_next",
    "sleep-timer-audiobook.svg": "auto_stories",
    "sleep-timer-music.svg": "bedtime",
    "sleep-timer-podcast.svg": "podcasts",
    "sonixlink-status.svg": "cell_tower",
    "soundfield-quick.svg": "surround_sound",
    "space.svg": "space_bar",
    "star-filled.svg": ("star", "fill1"),
    "star-plus.svg": ("star", "fill1"),
    "star-x.svg": "star",
    "star.svg": "star",
    "stop.svg": ("stop", "fill1"),
    "sun.svg": "light_mode",
    "swap-remap.svg": "swap_horiz",
    "system-info.svg": "info",
    "terminal.svg": "terminal",
    "trash.svg": "delete",
    "transparency.svg": "hearing",
    "usb-audio-out.svg": "usb",
    "vertical-turn.svg": "swap_vert",
    "volume-1.svg": "volume_down",
    "volume-2.svg": "volume_up",
    "volume.svg": "volume_mute",
    "wifi-high.svg": "network_wifi",
    "wifi-low.svg": "network_wifi_1_bar",
    "wifi-max.svg": "wifi",
    "wifi-search.svg": "wifi_find",
    "wifi-transfer-quick.svg": "wifi_tethering",
    "wifi-zero.svg": "signal_wifi_0_bar",
    "wifi.svg": "wifi",
    "x.svg": "close",
    "year-arrow-down.svg": "event",
    "year-arrow-up.svg": "event_available",
    "year.svg": "calendar_month",
    "zap-off.svg": "flash_off",
    "zap.svg": "bolt",
}

# Playback controls use a tighter square viewBox so the glyph fills the button
# the way the transport layout expects (legacy disc and plain tap targets).
VIEWBOX_CROPS = {
    "play.svg": "170 -827 700 700",
    "pause.svg": "130 -830 700 700",
    "stop.svg": "150 -810 660 660",
}

KEEP_FILES = {
    "airpods.svg", "airpods-gen3.svg", "airpods-gen4.svg", "airpods-pro.svg", "airpods-max.svg",
    "airpod-left.svg", "airpod-right.svg", "airpod-gen3-left.svg", "airpod-gen3-right.svg",
    "airpods-gen4-left.svg", "airpods-gen4-right.svg", "airpods-pro-left.svg", "airpods-pro-right.svg",
    "airpods-chargingcase-fill.svg", "airpods-chargingcase-wireless-fill.svg",
    "airpods-gen3-chargingcase-wireless-fill.svg", "airpods-gen4-chargingcase-wireless-fill.svg",
    "airpods-pro-chargingcase-wireless-fill.svg",
    "tidal-mark.svg", "qobuz-mark.svg",
    "cd-quality.svg", "lossy-quality.svg", "hifi-quality.svg", "dsd-quality.svg",
}

# Material You tonal palettes: (top, bottom, ink) for generated tile artwork.
TONES = {
    "blue":   ((0x2A, 0x4E, 0x8C), (0x1B, 0x33, 0x60), (0xD8, 0xE6, 0xFF)),
    "teal":   ((0x1F, 0x6B, 0x68), (0x12, 0x43, 0x42), (0xCD, 0xF5, 0xF1)),
    "purple": ((0x5A, 0x45, 0x9A), (0x36, 0x2A, 0x61), (0xEC, 0xE0, 0xFF)),
    "amber":  ((0x8A, 0x5B, 0x1F), (0x55, 0x37, 0x12), (0xFF, 0xE2, 0xB5)),
    "rose":   ((0x8E, 0x3F, 0x5C), (0x58, 0x25, 0x38), (0xFF, 0xDA, 0xE5)),
    "green":  ((0x2F, 0x75, 0x46), (0x1C, 0x49, 0x2A), (0xCF, 0xF7, 0xD8)),
    "slate":  ((0x4A, 0x55, 0x70), (0x2C, 0x33, 0x45), (0xE4, 0xEA, 0xF7)),
    "indigo": ((0x3E, 0x4B, 0x9A), (0x25, 0x2D, 0x63), (0xE1, 0xE5, 0xFF)),
}

# Coloured tile PNG -> (Material Symbol, variant, tonal colour).
TILE_MAP = {
    "dac-icon-page.png": ("settings_input_component", "default", "teal"),
    "sonixlink-icon-page.png": ("cell_tower", "default", "blue"),
    "bluetooth-receiver-icon-page.png": ("settings_input_antenna", "default", "indigo"),
    "music.png": ("music_note", "fill1", "blue"),
    "streaming.png": ("play_circle", "fill1", "purple"),
    "wireless.png": ("wifi_tethering", "default", "teal"),
    "audiobooks.png": ("auto_stories", "default", "amber"),
    "settings.png": ("settings", "fill1", "green"),
    "more.png": ("apps", "fill1", "slate"),
    "all.png": ("library_music", "default", "blue"),
    "album.png": ("album", "default", "purple"),
    "artist.png": ("person", "default", "teal"),
    "album_artist.png": ("group", "default", "indigo"),
    "genre.png": ("category", "default", "rose"),
    "explorer.png": ("folder", "default", "amber"),
    "playlist.png": ("queue_music", "default", "green"),
    "year.png": ("calendar_month", "default", "slate"),
    "most_played.png": ("bar_chart", "default", "purple"),
    "wifi-settings.png": ("wifi", "default", "teal"),
    "bluetooth.png": ("bluetooth", "default", "blue"),
    "airplay.png": ("cast", "default", "indigo"),
    "wifi-transfer.png": ("sync_alt", "default", "teal"),
    "sonixlink.png": ("cell_tower", "default", "blue"),
    "dlna.png": ("devices", "default", "purple"),
    "tidal.png": ("waves", "default", "slate"),
    "qobuz.png": ("graphic_eq", "default", "purple"),
    "radio.png": ("radio", "default", "amber"),
    "podcast.png": ("podcasts", "default", "rose"),
    "soundcloud.png": ("cloud", "fill1", "amber"),
    "audiobook-library.png": ("library_books", "default", "amber"),
    "audiobook-series.png": ("format_list_numbered", "default", "indigo"),
    "audiobook-author.png": ("person", "default", "teal"),
    "audiobook-continue.png": ("play_circle", "fill1", "green"),
    "dac.png": ("settings_input_component", "default", "teal"),
    "gearboy.png": ("sports_esports", "default", "green"),
    "flappy-bird.png": ("flutter_dash", "default", "amber"),
    "game-2048.png": ("grid_view", "default", "blue"),
    "game-snake.png": ("route", "default", "green"),
    "game-dino.png": ("pets", "default", "amber"),
    "ebook.png": ("menu_book", "default", "amber"),
    "file-explorer.png": ("folder", "default", "blue"),
    "calculator.png": ("calculate", "default", "teal"),
    "notes.png": ("sticky_note_2", "default", "indigo"),
    "vault.png": ("lock", "default", "amber"),
    "tag-manager.png": ("label", "default", "rose"),
    "badapple.png": ("movie", "default", "slate"),
    "sc-likes.png": ("favorite", "fill1", "rose"),
    "sc-reposts.png": ("repeat", "default", "amber"),
    "sc-playlists.png": ("queue_music", "default", "purple"),
    "sc-account.png": ("manage_accounts", "default", "indigo"),
    "sub-server.png": ("settings_input_component", "default", "blue"),
    "sub-test.png": ("network_check", "default", "teal"),
    "sub-folders.png": ("folder", "default", "amber"),
    "sub-artists.png": ("person", "default", "purple"),
    "sub-songs.png": ("music_note", "default", "blue"),
    "sub-albums.png": ("album", "default", "indigo"),
    "sub-playlists.png": ("queue_music", "default", "green"),
    "radio-language.png": ("language", "default", "teal"),
    "radio-country.png": ("flag", "default", "amber"),
    "radio-genre.png": ("music_note", "default", "rose"),
    "radio-flylo.png": ("favorite", "default", "purple"),
    "qobuz-favourites.png": ("favorite", "default", "rose"),
    "qobuz-albums.png": ("album", "default", "purple"),
    "qobuz-playlists.png": ("queue_music", "default", "indigo"),
    "qobuz-genres.png": ("category", "default", "teal"),
    "yt-explore.png": ("explore", "default", "rose"),
    "yt-charts.png": ("bar_chart", "default", "amber"),
    "yt-favourites.png": ("favorite", "default", "rose"),
    "yt-podcasts.png": ("podcasts", "default", "purple"),
}


def symbol_svg(name, variant="default"):
    SYMBOL_DIR.mkdir(parents=True, exist_ok=True)
    path = SYMBOL_DIR / f"{name}__{variant}.svg"
    if not path.exists():
        url = BASE_URL % (name, variant)
        req = urllib.request.Request(url, headers={"User-Agent": "hontoh-icons/1.0"})
        data = urllib.request.urlopen(req, timeout=15).read()
        if not data.startswith(b"<svg"):
            raise RuntimeError(f"unexpected response for {name}/{variant}")
        path.write_bytes(data)
    return path


def replace_svgs():
    for filename, spec in SVG_MAP.items():
        if isinstance(spec, str):
            spec = (spec, "default")
        name, variant = spec
        svg = symbol_svg(name, variant)
        data = svg.read_bytes()
        if filename in VIEWBOX_CROPS:
            data = data.replace(b'viewBox="0 -960 960 960"',
                                ('viewBox="' + VIEWBOX_CROPS[filename] + '"').encode())
        (ICON_DIR / filename).write_bytes(data)
    print(f"Material Symbols: updated {len(SVG_MAP)} SVG glyphs")


def make_tile(symbol, variant, tone_name, size=256):
    import cairosvg
    from PIL import Image, ImageDraw
    top, bottom, ink = TONES[tone_name]
    # vertical gradient
    img = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    grad = Image.new("RGBA", (1, size))
    for y in range(size):
        t = y / max(1, size - 1)
        col = tuple(int(top[i] * (1 - t) + bottom[i] * t) for i in range(3)) + (255,)
        grad.putpixel((0, y), col)
    grad = grad.resize((size, size))
    mask = Image.new("L", (size, size), 0)
    d = ImageDraw.Draw(mask)
    margin = max(4, size // 32)
    radius = max(12, size // 5)
    d.rounded_rectangle((margin, margin, size - margin - 1, size - margin - 1), radius=radius, fill=255)
    img.paste(grad, (0, 0), mask)

    svg_path = symbol_svg(symbol, variant)
    glyph_px = int(size * 0.56)
    png = cairosvg.svg2png(url=str(svg_path), output_width=glyph_px, output_height=glyph_px,
                           background_color=None)
    glyph = Image.open(io.BytesIO(png)).convert("RGBA")
    alpha = glyph.getchannel("A")
    solid = Image.new("RGBA", glyph.size, ink + (255,))
    solid.putalpha(alpha)
    off = (size - glyph_px) // 2
    img.alpha_composite(solid, (off, off))
    return img


def replace_tiles():
    import cairosvg  # noqa: F401
    for filename, (symbol, variant, tone) in TILE_MAP.items():
        img = make_tile(symbol, variant, tone)
        img.save(ICON_DIR / filename, "PNG", optimize=True)
    print(f"Material Symbols: regenerated {len(TILE_MAP)} tonal tile PNGs")


def main():
    replace_svgs()
    replace_tiles()


if __name__ == "__main__":
    main()
