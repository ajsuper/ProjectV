#!/usr/bin/env python3
"""Makes the diorama's scanned surfaces (assets/scan_*.png) from ambientCG materials (CC0).

Usage:
    make_scans.py <folder> <assets folder>

<folder> holds each material in SCANS unzipped from its 1K-PNG download, in a folder of its name
(Rock030/Rock030_1K-PNG_Color.png and Rock030/Rock030_1K-PNG_Displacement.png). Each becomes one 8-bit
grey-and-alpha PNG, tileable as the source is: grey the height (the scan's 1st to 99th percentile to 0..255),
alpha the colour's brightness (the same percentiles), at the size given.

Needs Pillow and NumPy.
"""
import sys

import numpy as np
from PIL import Image

# Material, the asset it becomes, its size in texels.
SCANS = [
    ("Rock030", "scan_rock", 1024),     # fractured, layered rock: the cliffs and strata
    ("Rock058", "scan_boulder", 1024),  # rounded, worn rock: basalt and the floating stones
    ("Ground037", "scan_soil", 512),    # earth with grass roots and pebbles: surfaces facing up
    ("Moss002", "scan_moss", 512),      # cushion moss
    ("Bark014", "scan_bark", 512),      # deep, furrowed bark: the trees, mapped round each limb
]


def spread(a):
    lo, hi = np.percentile(a, 1), np.percentile(a, 99)
    return np.clip((a - lo) / max(hi - lo, 1e-6) * 255.0 + 0.5, 0, 255).astype(np.uint8)


def main():
    source, out = sys.argv[1], sys.argv[2]
    for name, asset, size in SCANS:
        height = Image.open(f"{source}/{name}/{name}_1K-PNG_Displacement.png")
        height = np.asarray(height.resize((size, size), Image.BOX), dtype=np.float64)
        colour = Image.open(f"{source}/{name}/{name}_1K-PNG_Color.png").convert("L").resize((size, size), Image.BOX)
        lum = np.asarray(colour, dtype=np.float64)
        Image.fromarray(np.dstack([spread(height), spread(lum)]), "LA").save(f"{out}/{asset}.png", optimize=True)
        print(f"{asset}: {name}, {size}^2", file=sys.stderr)


if __name__ == "__main__":
    main()
