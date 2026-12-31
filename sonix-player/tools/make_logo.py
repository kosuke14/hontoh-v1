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
# H: moderate weight/width and restrained roundness, centred in the square.
AX_H = [144, 92, 640, 20, 0]
# REAL pairs: same family, expressive manuscript hand.
AX_PAIR = [72, 88, 620, 32, 0]

# Flat Material 3 purple: H, frames and REAL share one solid colour.
# No gradients, no blue bias, and no background fill behind the cells.
DARK_H = ((0xD0, 0xBC, 0xFF), (0xD0, 0xBC, 0xFF))
DARK_P = DARK_H
LIGHT_H = ((0x67, 0x50, 0xA4), (0x67, 0x50, 0xA4))
LIGHT_P = LIGHT_H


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
    # Flat fill: the logo deliberately has no gradient.
    fill = Image.new("RGBA", (w, h), tuple(color_top) + (255,))
    fill.putalpha(m)
    canvas.alpha_composite(fill, (x, y))


def make_logo(size, dark):
    S = 1024
    canvas = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    ht, hb = DARK_H if dark else LIGHT_H
    pt, pb = DARK_P if dark else LIGHT_P

    # Big H across most of the canvas: narrower width and much smaller
    # corner roundness than the initial logo.
    h_mask = glyph_mask("H", AX_H, int(S * 0.74), int(S * 0.88))
    hx = (S - h_mask.width) // 2
    hy = (S - h_mask.height) // 2
    paste_mask(canvas, h_mask, ht, hb, (hx, hy, h_mask.width, h_mask.height))

    # Measure the gap between H's stems and the crossbar to place the two
    # manuscript cells in the upper and lower counters, filling the gap.
    hw, hh = h_mask.size
    occ = []
    for x in range(hw):
        mx = 0
        for y in range(int(hh * 0.15), int(hh * 0.30)):
            v = h_mask.getpixel((x, y))
            if v > mx:
                mx = v
        occ.append(mx)
    cx = hw // 2
    left = cx
    while left > 0 and occ[left - 1] < 16:
        left -= 1
    right = cx
    while right < hw - 1 and occ[right + 1] < 16:
        right += 1
    gap_w = max(4, right - left)
    # crossbar vertical extent at the centre of the gap
    cross_top = cross_bot = -1
    for y in range(hh):
        if h_mask.getpixel((cx, y)) > 16:
            if cross_top < 0:
                cross_top = y
            cross_bot = y
    if cross_top < 0:
        cross_top = int(hh * 0.44)
        cross_bot = int(hh * 0.56)

    cell_w = max(4, int(gap_w * 0.96))
    cell_x = hx + left + (gap_w - cell_w) // 2
    pad_top = max(2, int(hh * 0.012))
    pad_mid = max(2, int(hh * 0.010))
    upper_y0 = hy + pad_top
    upper_y1 = hy + cross_top - pad_mid
    lower_y0 = hy + cross_bot + pad_mid
    lower_y1 = hy + hh - pad_top

    # Two square-ish manuscript cells (masu) stacked in the upper and lower
    # counters. No cell background: only the flat outline and the rotated pair,
    # both in the same flat colour as H.
    for text, y0, y1 in (("RE", upper_y0, upper_y1), ("AL", lower_y0, lower_y1)):
        cell_h = max(4, y1 - y0)
        pair = glyph_mask(text, AX_PAIR, int(cell_w * 0.88), int(cell_h * 0.88))
        rotated = pair.rotate(-90, expand=True, resample=Image.BICUBIC)
        max_w = int(cell_w * 0.82)
        max_h = int(cell_h * 0.82)
        sc = min(max_w / rotated.width, max_h / rotated.height)
        rw = max(1, int(rotated.width * sc))
        rh = max(1, int(rotated.height * sc))
        rotated = rotated.resize((rw, rh), Image.LANCZOS)
        cell_cx = cell_x + cell_w // 2
        cell_cy = y0 + cell_h // 2
        frame = Image.new("RGBA", (cell_w, cell_h), (0, 0, 0, 0))
        fd = ImageDraw.Draw(frame)
        thick = max(2, int(S * 0.004))
        rad = max(3, int(min(cell_w, cell_h) * 0.06))
        fd.rounded_rectangle((0, 0, cell_w - 1, cell_h - 1), radius=rad,
                             outline=pt + (255,), width=thick)
        canvas.alpha_composite(frame, (cell_x, y0))
        paste_mask(canvas, rotated, pt, pb,
                   (cell_cx - rw // 2, cell_cy - rh // 2, rw, rh))
    return canvas.resize((size, size), Image.LANCZOS)

def boot_image(variant):
    W, H = 240, 320
    bg_colors = {
        "logo": ((0x12, 0x10, 0x17), (0x20, 0x1C, 0x28)),
        "logo1": ((0x0E, 0x0C, 0x12), (0x1A, 0x16, 0x22)),
        "logo2": ((0x16, 0x12, 0x1E), (0x24, 0x1D, 0x30)),
        "logo_space": ((0x10, 0x0E, 0x18), (0x22, 0x1C, 0x30)),
        "logo_travelling": ((0x12, 0x10, 0x14), (0x26, 0x20, 0x2A)),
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
    accent = (0x8B, 0x72, 0xC9)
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
                   f'<!-- LOGO:START -->\n  <image x="62" y="78" width="176" height="176" href="data:image/png;base64,{b64}"/>\n  <!-- LOGO:END -->',
                   s, flags=re.S)
        banner.write_text(s)
    print("wrote Hontoh logo, boot images, banner logo")


if __name__ == "__main__":
    main()
