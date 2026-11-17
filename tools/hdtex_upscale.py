#!/usr/bin/env python3
"""First-pass HD texture pack from dumped textures.

    python tools/hdtex_upscale.py textures/dump textures/replace [--scale 4]

Every PNG in the dump folder is enlarged by an exact whole factor (the runtime requires that)
with Lanczos resampling plus mild sharpening, and written under the same name. This is only a
starting point: for real detail, run the dump folder through an AI upscaler made for game
textures (for example chaiNNer or Real-ESRGAN with a texture model) at the same factor, or
paint over the results, and put the files in textures/replace with their original names.
Alpha is kept (the dumps store PS2 alpha 0..128 as 0..255).
"""
import argparse, os, sys
from PIL import Image, ImageFilter

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src"); ap.add_argument("dst"); ap.add_argument("--scale", type=int, default=4)
    a = ap.parse_args()
    os.makedirs(a.dst, exist_ok=True)
    n = 0
    for f in sorted(os.listdir(a.src)):
        if not f.lower().endswith(".png"): continue
        out = os.path.join(a.dst, f)
        if os.path.exists(out): continue          # never overwrite hand-made textures
        im = Image.open(os.path.join(a.src, f)).convert("RGBA")
        big = im.resize((im.width * a.scale, im.height * a.scale), Image.LANCZOS)
        rgb = big.convert("RGB").filter(ImageFilter.UnsharpMask(radius=2, percent=60, threshold=2))
        rgb.putalpha(big.getchannel("A"))
        rgb.save(out)
        n += 1
    print(f"{n} textures written to {a.dst}")

if __name__ == "__main__":
    sys.exit(main())
