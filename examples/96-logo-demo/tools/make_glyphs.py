#!/usr/bin/env python3
"""The logo demo's glyphs: the word "ProjectV" in Inter Display Black, rasterized once into assets/glyphs.png.

Each pixel is a voxel of the letters' plane; its value is the letter it belongs to (1 = P .. 8 = V), 0 none.
The demo reads only this file, so it builds the same letters on every platform without the font.

    python3 tools/make_glyphs.py [font.ttf] [cap height in voxels]

Defaults: /usr/share/fonts/rsms-inter-fonts/InterDisplay-Black.ttf (Inter, SIL OFL 1.1: assets/OFL.txt), and
a capital 100 voxels tall, the letters spaced a little wider than the font's own. Each letter is drawn alone at 4x and box-filtered down, and a voxel is set where the
letter covers more than half of it: clean edges at the voxel's size. Needs Pillow and NumPy.
"""
import os
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont

TEXT = "ProjectV"
FONT = sys.argv[1] if len(sys.argv) > 1 else "/usr/share/fonts/rsms-inter-fonts/InterDisplay-Black.ttf"
CAP = int(sys.argv[2]) if len(sys.argv) > 2 else 100
SUPER = 4
MARGIN = 4   # empty voxels round the word
TRACKING = 0.06   # extra space between letters, in capital heights: Black's own spacing joins "ec" and "ct",
                  # and each letter is lit in its own colour, so they stand apart
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "assets", "glyphs.png")

# The size whose capital P is CAP voxels tall (at SUPER x).
probe = ImageFont.truetype(FONT, 1000)
box = probe.getbbox("P")
size = 1000 * CAP * SUPER / (box[3] - box[1])
font = ImageFont.truetype(FONT, int(round(size)))

full = font.getbbox(TEXT)
extra = TRACKING * CAP * SUPER
width = int(full[2] - full[0] + extra * (len(TEXT) - 1)) + 2 * MARGIN * SUPER
height = full[3] - full[1] + 2 * MARGIN * SUPER
width += (-width) % SUPER
height += (-height) % SUPER
origin = (MARGIN * SUPER - full[0], MARGIN * SUPER - full[1])

labels = np.zeros((height // SUPER, width // SUPER), np.uint8)
for i, ch in enumerate(TEXT):
    x = origin[0] + font.getlength(TEXT[:i]) + extra * i   # the prefix's advance, plus the tracking
    layer = Image.new("L", (width, height), 0)
    ImageDraw.Draw(layer).text((x, origin[1]), ch, font=font, fill=255)
    a = np.asarray(layer, np.float32) / 255.0
    cover = a.reshape(height // SUPER, SUPER, width // SUPER, SUPER).mean(axis=(1, 3))
    labels[cover > 0.5] = i + 1

Image.fromarray(labels, "L").save(OUT, optimize=True)
counts = [int((labels == i + 1).sum()) for i in range(len(TEXT))]
print(f"wrote {os.path.normpath(OUT)}: {labels.shape[1]} x {labels.shape[0]} voxels, per letter {counts}")
