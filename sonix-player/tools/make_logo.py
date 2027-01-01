#!/usr/bin/env python3
"""Generate the temporary Hontoh logo, boot and banner artwork.

The mark is the Lucide "scan-box" icon in bright flat magenta
(tools/lucide-scan-box.svg). Run: python3 tools/make_logo.py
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


LOGO_SVG = Path(__file__).resolve().parent / "lucide-scan-box.svg"
# Temporary logo: Lucide scan-box (ISC licence) in bright magenta, solid flat.
LOGO_MAGENTA = (0xFF, 0x2B, 0xD6)


def make_logo(size, dark):
    # Both variants keep the same bright magenta: it reads on the dark and the
    # light theme alike, as the temporary mark the user asked for.
    _ = dark
    import cairosvg
    png = cairosvg.svg2png(url=str(LOGO_SVG), output_width=1024, output_height=1024,
                           background_color=None)
    img = Image.open(io.BytesIO(png)).convert("RGBA")
    # Give the mark a little air inside the square like the previous logo did.
    inner = int(1024 * 0.84)
    mark = img.resize((inner, inner), Image.LANCZOS)
    canvas = Image.new("RGBA", (1024, 1024), (0, 0, 0, 0))
    canvas.alpha_composite(mark, ((1024 - inner) // 2, (1024 - inner) // 2))
    return canvas.resize((size, size), Image.LANCZOS)


def font_at(size, axes):
    f = ImageFont.truetype(str(FONT), size)
    f.set_variation_by_axes(axes)
    return f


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
    accent = (0xE0, 0x3A, 0xB5)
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
