#!/usr/bin/env python3
"""Generate the README banner SVG using Nova Square text outlines.

Text is converted to paths so the banner renders identically on GitHub without
needing the font installed (GitHub's SVG renderer ignores external fonts).
Run: python3 tools/make_banner.py
"""
import base64
from pathlib import Path

from fontTools.pens.svgPathPen import SVGPathPen
from fontTools.pens.transformPen import TransformPen
from fontTools.ttLib import TTFont

ROOT = Path(__file__).resolve().parents[1]
REPO = ROOT.parent
FONT = Path("/tmp/opencode/NovaSquare.ttf")
if not FONT.exists():
    FONT = ROOT / "assets" / "fonts" / "NovaSquare.ttf"
LOGO = ROOT / "assets" / "icons" / "hontoh-logo.png"
OUT = REPO / "screenshots" / "readme-banner.svg"

_font = TTFont(str(FONT))
_cmap = _font.getBestCmap()
_glyphs = _font.getGlyphSet()
_upm = _font["head"].unitsPerEm
_hmtx = _font["hmtx"].metrics


def text_width(text, size, tracking=0.0):
    scale = size / _upm
    width = 0.0
    for i, ch in enumerate(text):
        name = _cmap.get(ord(ch)) or _cmap.get(ord("?"))
        width += _hmtx[name][0] * scale
        if i + 1 < len(text):
            width += tracking * size
    return width


def text_path(text, x, y, size, fill, tracking=0.0, anchor="start", opacity=1.0):
    scale = size / _upm
    width = text_width(text, size, tracking)
    if anchor == "middle":
        x -= width / 2.0
    elif anchor == "end":
        x -= width
    parts = []
    for ch in text:
        name = _cmap.get(ord(ch)) or _cmap.get(ord("?"))
        pen = SVGPathPen(_glyphs, ntos=lambda v: f"{v:.2f}")
        tpen = TransformPen(pen, (scale, 0, 0, -scale, x, y))
        _glyphs[name].draw(tpen)
        d = pen.getCommands()
        if d:
            op = f' fill-opacity="{opacity}"' if opacity != 1.0 else ""
            parts.append(f'<path d="{d}" fill="{fill}"{op}/>')
        x += _hmtx[name][0] * scale + tracking * size
    return "\n  ".join(parts)


def main():
    logo64 = base64.b64encode(LOGO.read_bytes()).decode("ascii")
    svg = f'''<svg xmlns="http://www.w3.org/2000/svg" width="1200" height="440" viewBox="0 0 1200 440" role="img" aria-labelledby="title desc">
  <title id="title">Hontoh — lightweight µITRON firmware for TempoTec Variations V1</title>
  <desc id="desc">Hontoh firmware banner: light and responsive µITRON 4.0 kernel, Sonix-familiar controls, Lossless ALAC and Spatial Audio, Material You interface and landscape USB DAC. Pure V1, be light.</desc>
  <defs>
    <linearGradient id="bg" x1="0" y1="0" x2="1" y2="1">
      <stop offset="0" stop-color="#100e15"/>
      <stop offset="0.55" stop-color="#16131e"/>
      <stop offset="1" stop-color="#1d1928"/>
    </linearGradient>
    <linearGradient id="accent" x1="0" y1="0" x2="1" y2="0">
      <stop offset="0" stop-color="#b39ddb"/>
      <stop offset="1" stop-color="#eaddff"/>
    </linearGradient>
  </defs>

  <rect width="1200" height="440" fill="url(#bg)"/>

  <image x="66" y="88" width="168" height="168" href="data:image/png;base64,{logo64}"/>

  {text_path("Hontoh", 264, 168, 98, "#f3f5fb", tracking=-0.01)}
  {text_path("Pure V1, be light.", 270, 213, 25, "#c9b8ea", tracking=0.01)}

  {text_path("Lightweight µITRON core — fast, fluid and responsive", 70, 288, 35, "#f3f5fb", tracking=-0.005)}
  {text_path("Sonix-familiar controls · Lossless ALAC · Spatial Audio", 70, 327, 21, "#b9c2d8")}

  {text_path("µITRON 4.0 kernel   ·   Material You interface   ·   Landscape USB DAC", 70, 386, 19.5, "#d0bcff", tracking=0.002)}

  <g transform="translate(1042 126) scale(0.9)">
    <rect x="0" y="0" width="112" height="186" rx="22" fill="#1d1928"/>
    <rect x="14" y="18" width="84" height="46" rx="12" fill="#2a2438"/>
    <rect x="22" y="26" width="28" height="30" rx="8" fill="url(#accent)" opacity="0.9"/>
    <rect x="58" y="28" width="32" height="7" rx="3.5" fill="#eaddff" opacity="0.85"/>
    <rect x="58" y="41" width="22" height="7" rx="3.5" fill="#9b8bb8" opacity="0.7"/>
    <rect x="14" y="76" width="84" height="8" rx="4" fill="#3a3048"/>
    <rect x="14" y="76" width="48" height="8" rx="4" fill="#eaddff"/>
    <rect x="14" y="98" width="24" height="24" rx="8" fill="#2a2438"/>
    <rect x="44" y="98" width="24" height="24" rx="8" fill="#b39ddb"/>
    <rect x="74" y="98" width="24" height="24" rx="8" fill="#2a2438"/>
    <rect x="14" y="136" width="24" height="34" rx="8" fill="#241f2e"/>
    <rect x="44" y="136" width="24" height="34" rx="8" fill="#241f2e"/>
    <rect x="74" y="136" width="24" height="34" rx="8" fill="#241f2e"/>
  </g>
</svg>
'''
    OUT.write_text(svg)
    print("wrote", OUT, len(svg))


if __name__ == "__main__":
    main()
