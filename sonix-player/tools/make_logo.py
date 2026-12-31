#!/usr/bin/env python3
"""Generate the Hontoh logo and boot/banner artwork using Google Sans Flex.

The mark is a large rounded H with RE (top) and AL (bottom) stacked vertically
inside the gap between its stems, using different variable-font axes for the H
and the letter pair. Run: python3 tools/make_logo.py
"""
import base64
import io
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[1]
FONT = ROOT / "assets" / "fonts" / "GoogleSansFlex-Variable.ttf"
ICON_DIR = ROOT / "assets" / "icons"
REPO = ROOT.parent
PACKER = REPO / "sonix-packer" / "assets" / "V1" / "etc"
SHOTS = REPO / "screenshots"

# Google Sans Flex axes: opsz, wdth, wght, ROND, slnt
AX_H = [144, 125, 900, 100, 0]
AX_PAIR = [72, 70, 760, 55, 0]

DARK_H = ((0x7F, 0xB0, 0xFF), (0x2F, 0x6F, 0xD6))
DARK_P = ((0xE8, 0xDC, 0xFF), (0xB8, 0x9C, 0xFF))
LIGHT_H = ((0x3B, 0x82, 0xF6), (0x17, 0x40, 0x8F))
LIGHT_P = ((0x6B, 0x4F, 0xC7), (0x4A, 0x2F, 0x8F))


def font_at(size, axes):
    f = ImageFont.truetype(str(FONT), size)
    f.set_variation_by_axes(axes)
    return f


def glyph_mask(text, axes, target_w, target_h):
    f = font_at(700, axes)
    img = Image.new("L", (2400, 1600), 0)
    d = ImageDraw.Draw(img)
    d.text((120, 160), text, font=f, fill=255)
    bbox = img.getbbox()
    if not bbox:
        raise RuntimeError("empty glyph " + text)
    g = img.crop(bbox)
    # fit preserving aspect ratio
    scale = min(target_w / g.width, target_h / g.height)
    w = max(1, int(g.width * scale))
    h = max(1, int(g.height * scale))
    return g.resize((w, h), Image.LANCZOS)


def gradient(size, top, bottom):
    w, h = size
    img = Image.new("RGB", (1, h))
    for y in range(h):
        t = y / max(1, h - 1)
        img.putpixel((0, y), tuple(int(top[i] * (1 - t) + bottom[i] * t) for i in range(3)))
    return img.resize((w, h)).convert("RGBA")


def paste_mask(canvas, mask, color_top, color_bottom, box):
    x, y, w, h = box
    m = mask.resize((w, h), Image.LANCZOS) if mask.size != (w, h) else mask
    fill = gradient((w, h), color_top, color_bottom)
    fill.putalpha(m)
    canvas.alpha_composite(fill, (x, y))


def make_logo(size, dark):
    S = 1024
    canvas = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    ht, hb = DARK_H if dark else LIGHT_H
    pt, pb = DARK_P if dark else LIGHT_P

    # Big H across most of the canvas. The letters RE/AL sit in the upper and
    # lower counters between its stems, framed by the crossbar.
    h_mask = glyph_mask("H", AX_H, int(S * 0.84), int(S * 0.88))
    hx = (S - h_mask.width) // 2
    hy = (S - h_mask.height) // 2
    paste_mask(canvas, h_mask, ht, hb, (hx, hy, h_mask.width, h_mask.height))

    gap_w = int(h_mask.width * 0.44)
    pair_h = int(h_mask.height * 0.34)
    re = glyph_mask("RE", AX_PAIR, gap_w, pair_h)
    al = glyph_mask("AL", AX_PAIR, gap_w, pair_h)
    cx = S // 2
    # upper counter center ~ 25% of H height, lower ~ 75%
    def place(mask, cy):
        paste_mask(canvas, mask, pt, pb,
                   (cx - mask.width // 2, cy - mask.height // 2, mask.width, mask.height))
    place(re, hy + int(h_mask.height * 0.235))
    place(al, hy + int(h_mask.height * 0.765))
    return canvas.resize((size, size), Image.LANCZOS)


def boot_image(variant):
    W, H = 240, 320
    bg_colors = {
        "logo": ((0x10, 0x12, 0x18), (0x18, 0x1E, 0x2E)),
        "logo1": ((0x0C, 0x0E, 0x14), (0x15, 0x1A, 0x28)),
        "logo2": ((0x14, 0x11, 0x1C), (0x1E, 0x19, 0x2E)),
        "logo_space": ((0x08, 0x0E, 0x1A), (0x13, 0x22, 0x3A)),
        "logo_travelling": ((0x0A, 0x10, 0x16), (0x16, 0x26, 0x30)),
    }
    top, bot = bg_colors[variant]
    img = Image.new("RGB", (1, H))
    for y in range(H):
        t = y / (H - 1)
        img.putpixel((0, y), tuple(int(top[i] * (1 - t) + bot[i] * t) for i in range(3)))
    img = img.resize((W, H)).convert("RGBA")
    # subtle M3 tonal rounded panels
    layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    d = ImageDraw.Draw(layer)
    accent = (0x35, 0x84, 0xE4) if variant in ("logo", "logo2") else (0x8A, 0x6D, 0xE8)
    d.rounded_rectangle((24, 32, W - 24, H - 32), radius=28, fill=accent + (26,))
    d.rounded_rectangle((44, 62, W - 44, H - 62), radius=24, fill=(0x18, 0x1C, 0x28, 90))
    img.alpha_composite(layer)
    logo = make_logo(148, True)
    img.alpha_composite(logo, ((W - 148) // 2, 78))
    d = ImageDraw.Draw(img)
    f_title = font_at(30, [40, 100, 760, 70, 0])
    f_sub = font_at(11, [18, 100, 500, 40, 0])
    title = "Hontoh"
    box = d.textbbox((0, 0), title, font=f_title)
    d.text(((W - (box[2] - box[0])) / 2 - box[0], 236), title, font=f_title, fill=(0xEF, 0xF2, 0xFA, 255))
    sub = "Pure V1, be light."
    box = d.textbbox((0, 0), sub, font=f_sub)
    d.text(((W - (box[2] - box[0])) / 2 - box[0], 274), sub, font=f_sub, fill=(0xB6, 0xC2, 0xDE, 230))
    return img.convert("RGB")


def main():
    dark = make_logo(512, True)
    light = make_logo(512, False)
    ICON_DIR.mkdir(parents=True, exist_ok=True)
    SHOTS.mkdir(parents=True, exist_ok=True)
    dark.save(ICON_DIR / "hontoh-logo.png")
    light.save(ICON_DIR / "hontoh-logo-light.png")
    dark.save(SHOTS / "hontoh-logo.png")
    # boot logos used by the stock loader script
    PACKER.mkdir(parents=True, exist_ok=True)
    for v in ("logo", "logo1", "logo2", "logo_space", "logo_travelling"):
        boot_image(v).save(PACKER / f"{v}.jpeg", "JPEG", quality=92, optimize=True)
    # Embed the logo into the README banner SVG as a data URI.
    banner = SHOTS / "readme-banner.svg"
    if banner.exists():
        b64 = base64.b64encode((ICON_DIR / "hontoh-logo.png").read_bytes()).decode("ascii")
        s = banner.read_text()
        # Replace the old tactical brand mark group between the first comment about brand
        # and the Hontoh headline text, using marker comments if present.
        import re
        s = re.sub(r'<!-- LOGO:START -->.*?<!-- LOGO:END -->',
                   f'<!-- LOGO:START -->\n  <image x="78" y="84" width="132" height="132" href="data:image/png;base64,{b64}"/>\n  <!-- LOGO:END -->',
                   s, flags=re.S)
        banner.write_text(s)
    print("wrote Hontoh logo, boot images, banner logo")


if __name__ == "__main__":
    main()
