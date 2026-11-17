#!/usr/bin/env python3
"""Builds the shader-preparation loading screen layers (runtime/res/loading_*.png).

    python tools/make_loading_assets.py <launcher dir> <background.png> <out dir>

Uses the launcher's fonts (Cinzel, Cormorant Garamond - SIL OFL) and the logo in
launcher/theme/logo.png. The runtime draws the bar, the percentage and the step markers.
Layout: a 1100 x 840 UI layer (centred over the background, which is scaled to cover).
"""
import os, sys
from PIL import Image, ImageDraw, ImageFont, ImageFilter

L, BG, OUT = sys.argv[1], sys.argv[2], sys.argv[3]
os.makedirs(OUT, exist_ok=True)
F = lambda n, s: ImageFont.truetype(os.path.join(L, "assets", "fonts", n), s)
ital = lambda s: F("CormorantGaramond-Italic.ttf", s)
reg = lambda s: F("CormorantGaramond.ttf", s)
W, H = 1100, 840
CREAM, DIM, GOLD, RED = (232, 214, 198), (150, 140, 138), (205, 170, 120), (200, 30, 35)

def glow_text(img, xy, text, font, fill, glow=None, anchor="mm", blur=6):
    if glow:
        g = Image.new("RGBA", img.size, (0, 0, 0, 0))
        ImageDraw.Draw(g).text(xy, text, font=font, fill=glow, anchor=anchor)
        img.alpha_composite(g.filter(ImageFilter.GaussianBlur(blur)))
    ImageDraw.Draw(img).text(xy, text, font=font, fill=fill, anchor=anchor)

ui = Image.new("RGBA", (W, H), (0, 0, 0, 0))
d = ImageDraw.Draw(ui)
logo = Image.open(os.path.join(L, "theme", "logo.png")).convert("RGBA")
lw = 680; logo = logo.resize((lw, round(logo.height * lw / logo.width)), Image.LANCZOS)
ui.alpha_composite(logo, ((W - lw) // 2, 30))
# title with thin rules either side, and an ornament underneath
glow_text(ui, (W // 2, 440), "Preparing Graphics Shaders...", ital(44), CREAM, (0, 0, 0, 255), blur=8)
tw = d.textlength("Preparing Graphics Shaders...", font=ital(44))
y = 444
for x0, x1 in ((W // 2 - tw / 2 - 150, W // 2 - tw / 2 - 22), (W // 2 + tw / 2 + 22, W // 2 + tw / 2 + 150)):
    d.line([(x0, y), (x1, y)], fill=CREAM + (200,), width=2)
y = 488
d.line([(W // 2 - 280, y), (W // 2 - 26, y)], fill=CREAM + (150,), width=1)
d.line([(W // 2 + 26, y), (W // 2 + 280, y)], fill=CREAM + (150,), width=1)
d.text((W // 2, y), "❦", font=reg(30), fill=CREAM + (220,), anchor="mm") if False else None
# small ornament: diamond and curls drawn with lines
cx = W // 2
d.polygon([(cx - 8, y), (cx, y - 6), (cx + 8, y), (cx, y + 6)], outline=CREAM + (220,))
for s in (-1, 1):
    d.arc([cx + s * 10 - 8, y - 8, cx + s * 10 + 8, y + 8], 200 if s < 0 else -20, 340 if s < 0 else 160, fill=CREAM + (200,), width=1)
glow_text(ui, (W // 2, 626), "First start only, please wait...", ital(26), CREAM, (0, 0, 0, 255), blur=5)
ui.save(os.path.join(OUT, "loading_ui.png"))

# step rows: 3 states each (pending, active, done), 600 x 34 per row, stacked
rows = ["Initializing renderer...", "Preparing graphics shaders...", "Preparing display shaders...",
        "Creating GPU resources...", "Finalizing..."]
RW, RH = 640, 36
atlas = Image.new("RGBA", (RW * 3, RH * len(rows)), (0, 0, 0, 0))
for r, text in enumerate(rows):
    for st in range(3):
        cell = Image.new("RGBA", (RW, RH), (0, 0, 0, 0))
        cd = ImageDraw.Draw(cell)
        if st == 1:   # active: red glow band behind the row
            band = Image.new("RGBA", (RW, RH), (0, 0, 0, 0))
            ImageDraw.Draw(band).rounded_rectangle([14, 7, min(RW - 20, 70 + round(reg(28).getlength(text)) + 30), RH - 7], 12, fill=(170, 20, 25, 150))
            cell.alpha_composite(band.filter(ImageFilter.GaussianBlur(7)))
        ix, iy = 40, RH // 2
        if st == 0: cd.ellipse([ix - 8, iy - 8, ix + 8, iy + 8], outline=(170, 40, 40, 255), width=2)
        elif st == 1: cd.polygon([(ix - 7, iy - 9), (ix - 7, iy + 9), (ix + 9, iy)], fill=(245, 240, 240, 255))
        else: cd.line([(ix - 8, iy), (ix - 2, iy + 7), (ix + 9, iy - 8)], fill=(235, 225, 225, 255), width=3)
        col = (245, 238, 235, 255) if st == 1 else (DIM + (255,) if st == 0 else (190, 180, 178, 255))
        cd.text((ix + 30, iy), text, font=reg(28), fill=col, anchor="lm")
        atlas.alpha_composite(cell, (st * RW, r * RH))
atlas.save(os.path.join(OUT, "loading_rows.png"))

# glyphs for "40% (3 of 5)": one cell each, advance in the alpha of the bottom-right pixel row
chars = "0123456789%() of"
gf = F("Cinzel.ttf", 30); GH = 48   # lining figures
cells = []
for ch in chars:
    w = max(1, round(gf.getlength(ch)))
    c = Image.new("RGBA", (w + 8, GH), (0, 0, 0, 0))
    glow_text(c, (4, GH // 2), ch, gf, (245, 240, 236, 255), (0, 0, 0, 220), anchor="lm", blur=3)
    cells.append((ch, w, c))
total = sum(c.width for _, _, c in cells)
ga = Image.new("RGBA", (total, GH), (0, 0, 0, 0)); x = 0
meta = []
for ch, w, c in cells:
    ga.alpha_composite(c, (x, 0)); meta.append(f"{ord(ch)} {x} {c.width} {w}"); x += c.width
ga.save(os.path.join(OUT, "loading_glyphs.png"))
open(os.path.join(OUT, "loading_glyphs.txt"), "w").write("\n".join(meta) + "\n")

bg = Image.open(BG).convert("RGB")
bg = bg.resize((1280, round(bg.height * 1280 / bg.width)), Image.LANCZOS)
bg.save(os.path.join(OUT, "loading_bg.png"), optimize=True)
print("loading screen assets written to", OUT)
