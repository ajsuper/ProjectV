#!/usr/bin/env python3
"""Writes the showcase figures (SVG) and renders each to PNG at 2x with rsvg-convert.

    python3 docs/images/showcase/figures/make_figures.py

Every number and name in a figure is taken from the source it cites in its footer; README.md here lists
them per figure.
"""
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from svgkit import *  # noqa: E402,F403

OUT = os.path.dirname(os.path.abspath(__file__))


# =================================================================================================
# 1. Engine layering
# =================================================================================================
def fig_architecture():
    s = Svg()
    s.header("Engine layering", "What each module may include, checked by the layering ctest: EnTT is linked "
             "PUBLIC, so the compiler cannot", kicker="Architecture")
    L, R = 64, 1536

    # ui/
    y = 176
    s.rect(L, y, R - L, 66, fill=PANEL, stroke=LINE)
    s.text(L + 26, y + 43, "ui/", size=26, weight=700, mono=True)
    s.rich(L + 110, y + 42, [("ImGui ", TEXT, 600), ("only in src/ui/dev/", MUTED, 400, True),
                             ("     RmlUi ", TEXT, 600), ("only in src/ui/user/", MUTED, 400, True)], size=20)
    s.text(R - 26, y + 42, "nothing beneath includes ui/", size=19, fill=DIM, anchor="end", italic=True)

    # runtime/
    y = 266
    s.rect(L, y, R - L, 134, fill=BLUE_FILL, stroke=BLUE, sw=2.5)
    s.text(L + 26, y + 46, "runtime/", size=28, weight=700, mono=True, fill=BLUE)
    s.text(L + 200, y + 45, "the one layer that sees both the voxel Scene and the EnTT World", size=22)
    px = L + 26
    for chip in ["Scene bridge", "entities.json", "NetId", "world loading", "replication"]:
        px += s.pill(px, y + 76, chip, color=BLUE, size=17, mono=False, h=34, pad=14) + 12
    jx, jw = 1086, 430
    s.rect(jx, y + 16, jw, 102, fill=ORANGE_FILL, stroke=ORANGE, sw=2, rx=12)
    s.text(jx + 22, y + 52, "src/runtime/physics/", size=22, weight=700, mono=True, fill=ORANGE)
    s.text(jx + 22, y + 82, "the only place that includes Jolt", size=19)
    s.text(jx + 22, y + 106, "no public header names a Jolt type", size=17, fill=MUTED)

    # graphics/
    gy, gw = 446, 600
    s.rect(L, gy, gw, 82, fill=PANEL, stroke=LINE)
    s.text(L + 26, gy + 37, "graphics/", size=24, weight=700, mono=True)
    s.text(L + 26, gy + 66, "window, Vulkan, renderers, the voxel pool", size=18, fill=MUTED)
    s.text(L + gw - 22, gy + 37, "never runtime/", size=17, fill=DIM, anchor="end", italic=True)

    # Row D: voxel layer, EnTT side, net
    dy, dh = 570, 146
    vx, vw = L, 680
    s.rect(vx, dy, vw, dh, fill=ORANGE_FILL, stroke=ORANGE, sw=2.5)
    s.text(vx + 26, dy + 44, "utils/ + data_structures/", size=26, weight=700, mono=True, fill=ORANGE)
    s.text(vx + 26, dy + 80, "the voxel layer: Scene, tile tables, editing, loading", size=20)
    s.text(vx + 26, dy + 112, "tools with no game loop load, edit and save scenes", size=18, fill=MUTED)
    for i in range(3):
        s.cube(vx + vw - 70 + i * 22, dy + 22 + (i % 2) * 6, 16)

    ex, ew = 846, 360
    s.rect(ex, dy, ew, dh, fill=RED_FILL, stroke=RED, sw=2, dash="8 6")
    s.text(ex + 22, dy + 40, "core/world.h", size=21, weight=700, mono=True)
    s.text(ex + 22, dy + 70, "application.h  events.h", size=18, mono=True, fill=MUTED)
    s.text(ex + 22, dy + 96, "ecs.h", size=18, mono=True, fill=MUTED)
    s.text(ex + 22, dy + 128, "the EnTT side", size=19, weight=600, fill=RED)

    nx, nw = 1290, R - 1290
    s.rect(nx, dy, nw, dh, fill=PANEL, stroke=LINE)
    s.text(nx + 22, dy + 44, "net/", size=26, weight=700, mono=True)
    s.text(nx + 22, dy + 78, "transport, wire format", size=18)
    s.text(nx + 22, dy + 104, "ENet only in", size=17, fill=MUTED)
    s.text(nx + 22, dy + 128, "transport_enet.cpp", size=17, fill=MUTED, mono=True)

    # never arrows
    my = dy + dh / 2
    s.arrow([(vx + vw + 6, my), (ex - 8, my)], color=RED, sw=3, dash="7 6")
    s.cross((vx + vw + ex) / 2, my)
    s.text((vx + vw + ex) / 2, my - 26, "never", size=17, fill=RED, anchor="middle", weight=600)
    s.arrow([(nx - 6, my), (ex + ew + 8, my)], color=RED, sw=3, dash="7 6")
    s.cross((nx + ex + ew) / 2, my)
    s.text((nx + ex + ew) / 2, my - 26, "never", size=17, fill=RED, anchor="middle", weight=600)

    # sees arrows
    s.arrow([(L + gw / 2, gy + 82 + 2), (L + gw / 2, dy - 6)], color=MUTED, sw=3)
    s.arrow([(724, 402), (724, dy - 6)], color=BLUE, sw=3)
    s.text(738, 500, "sees", size=18, fill=BLUE, weight=600)
    s.arrow([(ex + ew / 2, 402), (ex + ew / 2, dy - 6)], color=BLUE, sw=3)
    s.arrow([(nx + nw / 2, 402), (nx + nw / 2, dy - 6)], color=BLUE, sw=3)
    s.text(ex + ew / 2 + 14, 500, "sees", size=18, fill=BLUE, weight=600)
    s.text(nx + nw / 2 + 14, 500, "sees", size=18, fill=BLUE, weight=600)

    # core base
    cy = 744
    s.rect(L, cy, R - L, 58, fill=PANEL, stroke=LINE)
    s.rich(L + 26, cy + 38, [("core/", TEXT, 700, True), ("   math, log, paths, time", MUTED, 400)], size=22)
    s.text(R - 26, cy + 37, "under everything", size=19, fill=DIM, anchor="end", italic=True)

    s.footer("docs/concepts/architecture.md  ·  tests/unit/check_layering.cmake")
    return s


# =================================================================================================
# 2. The tile table
# =================================================================================================
def _grid(s, x, y, cell, pattern, hi=None):
    """pattern: rows of 'E' empty, 'F' full tile, 'P' partial. hi: (row, col) outlined."""
    for r, row in enumerate(pattern):
        for c, k in enumerate(row):
            cx, cy = x + c * cell, y + r * cell
            if k == "F":
                s.rect(cx + 3, cy + 3, cell - 6, cell - 6, fill=ORANGE, stroke=ORANGE, sw=0, rx=6)
            elif k == "P":
                s.rect(cx + 3, cy + 3, cell - 6, cell - 6, fill="url(#hatch-blue)", stroke=BLUE, sw=2, rx=6)
            else:
                s.rect(cx + 3, cy + 3, cell - 6, cell - 6, fill=PANEL, stroke=LINE, sw=1.5, rx=6)
    if hi:
        r, c = hi
        s.rect(x + c * cell - 1, y + r * cell - 1, cell + 2, cell + 2, fill="none", stroke=TEXT, sw=3, rx=8)


def fig_tile_table():
    s = Svg()
    s.header("A blob's voxels: the tile table",
             "Three fixed levels, dense and addressed straight from the coordinate. Each child is two bits.",
             kicker="Voxel storage")
    cell, n = 66, 4
    size = cell * n
    xs = [64, 456, 848]
    y0 = 236
    titles = [("Region", "64³ voxels, 4×4×4 blocks"), ("Block", "16³ voxels, 4×4×4 bricks"),
              ("Brick", "4³ voxels")]
    pats = [["EEPE", "EPEP", "PFFP", "FFFF"], ["EEEE", "PPEE", "FFPP", "FFFF"]]
    his = [(1, 3), (2, 3)]
    for i, x in enumerate(xs):
        t, sub = titles[i]
        s.text(x, y0 - 42, t, size=28, weight=700)
        s.text(x + {0: 112, 1: 92, 2: 92}[i], y0 - 42, sub, size=19, fill=MUTED)
        if i < 2:
            _grid(s, x, y0, cell, pats[i], his[i])
        else:
            vox = ["0000", "1000", "1110", "1111"]
            for r, row in enumerate(vox):
                for c, k in enumerate(row):
                    cx, cy = x + c * cell, y0 + r * cell
                    if k == "1":
                        s.rect(cx + 3, cy + 3, cell - 6, cell - 6, fill=BLUE, stroke=BLUE, sw=0, rx=4)
                    else:
                        s.rect(cx + 3, cy + 3, cell - 6, cell - 6, fill=PANEL, stroke=LINE, sw=1.5, rx=4,
                               dash="4 4")
        # what is stored per entry
        s.text(x, y0 + size + 36, "one RGBA32U texel" if i < 2 else "a leaf, only here", size=19,
               weight=600, fill=TEXT)
        s.text(x, y0 + size + 62, "occupied (64 bits) + full (64 bits)" if i < 2
               else "voxel mask (64 bits) + materials", size=17, fill=MUTED, mono=False)
    # zoom wedges from the highlighted child to the next panel
    for i in range(2):
        r, c = his[i]
        x = xs[i]
        ax, ay0, ay1 = x + (c + 1) * cell, y0 + r * cell, y0 + (r + 1) * cell
        bx = xs[i + 1]
        s.path(f"M {ax+2} {ay0} L {bx-6} {y0} M {ax+2} {ay1} L {bx-6} {y0+size}", stroke=DIM, sw=1.5,
               dash="5 5")

    # legend
    lx, ly = 1214, 214
    s.rect(lx, ly, 322, 330, fill=PANEL, stroke=LINE)
    items = [("E", "Empty", "occupied bit clear:", "a ray skips it"),
             ("F", "Full tile", "solid, one material:", "1 byte, nothing below"),
             ("P", "Partly filled", "go one level down;", "bricks end in a leaf")]
    for k, (code, name, a, b) in enumerate(items):
        yy = ly + 28 + k * 100
        if code == "F":
            s.rect(lx + 22, yy, 44, 44, fill=ORANGE, stroke=ORANGE, sw=0, rx=6)
        elif code == "P":
            s.rect(lx + 22, yy, 44, 44, fill="url(#hatch-blue)", stroke=BLUE, sw=2, rx=6)
        else:
            s.rect(lx + 22, yy, 44, 44, fill=PANEL2, stroke=LINE, sw=1.5, rx=6)
        s.text(lx + 84, yy + 18, name, size=21, weight=700)
        s.text(lx + 84, yy + 44, a, size=17, fill=MUTED)
        s.text(lx + 84, yy + 66, b, size=17, fill=MUTED)

    # memory band
    by = 640
    s.text(64, by, "Memory follows the surface, not the volume", size=26, weight=700)
    s.text(64, by + 32, "A solid cube, one material inside, detail one brick deep (worked out in the plan)",
           size=18, fill=MUTED)
    rows = [("256³", 8, "~8× less"), ("1024³", 20, "~20× less"), ("4096³", 30, "~30× less: 18 GB → 0.6 GB")]
    bx, bw = 170, 720
    for k, (lab, ratio, note) in enumerate(rows):
        yy = by + 62 + k * 46
        s.text(bx - 18, yy + 25, lab, size=20, weight=600, anchor="end", mono=True)
        s.rect(bx, yy + 4, bw, 15, fill="#3a404c", stroke="none", sw=0, rx=4)
        s.rect(bx, yy + 22, max(bw / ratio, 6), 15, fill=ORANGE, stroke="none", sw=0, rx=4)
        s.text(bx + bw + 18, yy + 30, note, size=19, fill=TEXT)
    lgx = bx + bw - 230
    s.rect(lgx, by - 14, 26, 12, fill="#3a404c", stroke="none", sw=0, rx=3)
    s.text(lgx + 34, by - 3, "tree64", size=18, fill=MUTED)
    s.rect(lgx + 112, by - 14, 26, 12, fill=ORANGE, stroke="none", sw=0, rx=3)
    s.text(lgx + 146, by - 3, "tile table", size=18, fill=MUTED)

    # one format, four users
    ux = 1214
    s.text(ux, by, "One form for", size=22, weight=700)
    for k, (a, b) in enumerate([("the GPU", "marches it as stored"), ("edits", "change it in place"),
                                ("physics", "reads it (Tiles)"), (".data", "stores it")]):
        yy = by + 40 + k * 38
        s.text(ux, yy, a, size=19, weight=600, fill=ORANGE if k == 0 else TEXT)
        s.text(ux + 96, yy, b, size=18, fill=MUTED)

    s.footer("include/utils/tile_table.h  ·  docs/plans/voxel-storage-tiles.md")
    return s


# =================================================================================================
# 3. World loading: level of detail and the budget
# =================================================================================================
def _profile(n):
    import math
    return [n * (0.42 + 0.22 * math.sin(i / n * 5.2 + 0.4) + 0.12 * math.sin(i / n * 13.0 + 1.1))
            for i in range(n)]


def _level_square(s, x, y, size, res, fine=32):
    """A terrain profile at `res` cells per side. A coarse cell is solid when any fine voxel under it
    is (downsampleTileTable's rule)."""
    h = _profile(fine)
    step = fine // res
    c = size / res
    s.rect(x, y, size, size, fill=PANEL, stroke=LINE, sw=1.5, rx=4)
    for i in range(res):
        for j in range(res):        # j counts from the bottom
            solid = any(h[i * step + a] > j * step for a in range(step))
            if solid:
                col = ORANGE if (j + 1) * step > max(h[i * step:(i + 1) * step]) - step else ORANGE_SOFT
                s.add(f'<rect x="{x + i*c:.2f}" y="{y + size - (j+1)*c:.2f}" width="{c:.2f}" '
                      f'height="{c:.2f}" fill="{col}" stroke="{BG}" stroke-width="{0.6 if res > 8 else 1.5}"/>')


def fig_world_lod():
    s = Svg()
    s.header("Level of detail: one rule, one budget",
             "The game's rule picks a level per block, .data v5 stores every level, the loader keeps the "
             "total under budget", kicker="World loading")
    top = 196

    # A: bands around a viewer (not to scale)
    ax, aw = 64, 560
    s.rect(ax, top, aw, 620, fill=PANEL, stroke=LINE)
    s.text(ax + 24, top + 40, "The rule: detail by distance", size=22, weight=700)
    cx, cy = ax + 200, top + 260
    bands = [(196, "#5a3517", "4096 m", "level 2"), (150, ORANGE_SOFT, "1024 m", "level 1"),
             (100, "#d97f2e", "256 m", "full, Kept"), (52, ORANGE, "64 m", "full, Active")]
    for r, col, _, _ in bands:
        s.circle(cx, cy, r, fill=col, stroke=BG, sw=3)
    # block grid over the bands: one cell size per level, coarser outward
    import math
    def ring(r):
        return f"M {cx - r} {cy} A {r} {r} 0 1 0 {cx + r} {cy} A {r} {r} 0 1 0 {cx - r} {cy} Z"
    for bi, (lo, hi, cell) in enumerate([(0, 100, 12), (100, 150, 24), (150, 196, 48)]):
        s.add(f'<clipPath id="band{bi}"><path clip-rule="evenodd" d="{ring(hi)} {ring(lo) if lo else ""}"/>'
              f'</clipPath><g clip-path="url(#band{bi})">')
        n = int(200 // cell) + 1
        for gx in range(-n, n + 1):
            for gy in range(-n, n + 1):
                s.add(f'<rect x="{cx + gx*cell - cell/2}" y="{cy + gy*cell - cell/2}" width="{cell}" '
                      f'height="{cell}" fill="none" stroke="{BG}" stroke-width="1" opacity="0.5"/>')
        s.add("</g>")
    for r, _, _, _ in bands:
        s.circle(cx, cy, r, fill="none", stroke=BG, sw=3)
    s.circle(cx, cy, 9, fill=TEXT, stroke=BG, sw=3)
    s.text(cx, cy + 34, "viewer", size=16, fill=BG, anchor="middle", weight=700)
    lx = ax + 420
    for k, (r, col, dist, what) in enumerate(reversed(bands)):
        yy = top + 112 + k * 74
        s.rect(lx - 4, yy - 20, 22, 22, fill=col, stroke="none", sw=0, rx=4)
        s.text(lx + 28, yy - 2, dist, size=19, weight=700)
        s.text(lx + 28, yy + 22, what, size=16, fill=MUTED)
    s.rect(lx - 4, top + 112 + 4 * 74 - 20, 22, 22, fill="none", stroke=MUTED, sw=1.5, rx=4, dash="3 3")
    s.text(lx + 28, top + 112 + 4 * 74 - 2, "beyond", size=19, weight=700)
    s.text(lx + 28, top + 112 + 4 * 74 + 22, "Absent", size=16, fill=MUTED)
    s.text(ax + 24, top + 506, "loadByDistance({{64, 0, Active},", size=17, mono=True, fill=BLUE)
    s.text(ax + 24, top + 532, "  {256, 0}, {1024, 1}, {4096, 2}})", size=17, mono=True, fill=BLUE)
    s.text(ax + 24, top + 572, "Coarse blocks are drawn only; physics,", size=17, fill=MUTED)
    s.text(ax + 24, top + 596, "edits and picking see them as unloaded.", size=17, fill=MUTED)

    # B: the v5 pyramid
    bx, bw = 652, 420
    s.rect(bx, top, bw, 620, fill=PANEL, stroke=LINE)
    s.text(bx + 24, top + 40, ".data v5: every level on disk", size=22, weight=700)
    levels = [(32, "level 0", "15.1 KB"), (8, "level 1", "0.67 KB  (1/23)"), (2, "level 2", "0.11 KB  (1/139)")]
    for k, (res, name, kb) in enumerate(levels):
        yy = top + 70 + k * 150
        _level_square(s, bx + 28, yy, 128, res)
        s.text(bx + 182, yy + 48, name, size=22, weight=700)
        s.text(bx + 182, yy + 80, kb, size=20, fill=ORANGE if k else TEXT, weight=600)
        if k:
            s.text(bx + 182, yy + 108, "read alone", size=16, fill=MUTED)
    s.text(bx + 24, top + 548, "Each level 4× coarser per axis, at most 4.", size=17, fill=MUTED)
    s.text(bx + 24, top + 572, "Measured: world_loading terrain,", size=17, fill=MUTED)
    s.text(bx + 24, top + 596, "64³ blocks.", size=17, fill=MUTED)

    # C: the budget and the pool
    cx0, cw = 1100, 436
    s.rect(cx0, top, cw, 620, fill=PANEL, stroke=LINE)
    s.text(cx0 + 24, top + 40, "The detail budget", size=22, weight=700)
    gx, gy, gw = cx0 + 24, top + 82, cw - 48
    s.rect(gx, gy, gw, 30, fill=PANEL2, stroke=LINE, sw=1.5, rx=8)
    s.rect(gx, gy, gw * 0.86, 30, fill=BLUE_SOFT, stroke="none", sw=0, rx=8)
    for frac, lab in [(0.8, "80%"), (0.9, "90%")]:
        x = gx + gw * frac
        s.line(x, gy - 8, x, gy + 38, stroke=TEXT, sw=2.5)
        s.text(x + (-8 if frac < 0.85 else 8), gy + 60, lab, size=17, anchor="end" if frac < 0.85 else "start",
               weight=700)
    s.text(cx0 + 24, top + 180, "Over 90%", size=19, weight=700, fill=ORANGE)
    s.text(cx0 + 140, top + 180, "farthest Kept go coarser", size=18)
    s.text(cx0 + 24, top + 216, "Under 80%", size=19, weight=700, fill=BLUE)
    s.text(cx0 + 140, top + 216, "nearest ones come back", size=18)
    s.text(cx0 + 24, top + 252, "In between, nothing moves.", size=18, fill=MUTED)
    s.text(cx0 + 24, top + 282, "Active blocks never coarsen.", size=18, fill=MUTED)

    s.line(cx0 + 24, top + 312, cx0 + cw - 24, top + 312, stroke=LINE, sw=1.5)
    s.text(cx0 + 24, top + 350, "The GPU voxel pool", size=22, weight=700)
    for b, (name, filled, col) in enumerate([("geometry", 7, ORANGE), ("materials", 4, BLUE)]):
        yy = top + 384 + b * 70
        s.text(cx0 + 24, yy + 2, name, size=17, fill=MUTED)
        for p in range(12):
            px = cx0 + 24 + p * 32
            if p < filled:
                s.rect(px, yy + 14, 26, 26, fill=col, stroke="none", sw=0, rx=4)
            else:
                s.rect(px, yy + 14, 26, 26, fill="none", stroke=LINE, sw=1.5, rx=4, dash="3 3")
    s.text(cx0 + 24, top + 548, "Two banks, up to 12 pages of 256 MB.", size=17, fill=MUTED)
    s.text(cx0 + 24, top + 572, "A bank grows by GPU copy (gpu::copyTexture),", size=17, fill=MUTED)
    s.text(cx0 + 24, top + 596, "within VoxelMemory::budgetBytes.", size=17, fill=MUTED)

    s.footer("include/utils/scene_loading.h  ·  docs/plans/scene-optimization.md  ·  data_structures/gpuData.h")
    return s


# =================================================================================================
# 4. The break pipeline
# =================================================================================================
def fig_break():
    s = Svg()
    s.header("How something breaks",
             "From a strike to pieces, deterministic: the same commands give bit-identical pieces",
             kicker="Physics")
    y, h, w, gap = 196, 236, 268, 33
    cards = [
        ("1", "Strike", ["fracture(at, energy)", "or an impact: its", "energy × load share"], [0, 1]),
        ("2", "Reach", ["energy ÷ the struck", "material's strength", "→ a sphere, ≤ 64 voxels"], []),
        ("3", "Pattern", ["shatter, splinter,", "crumble, seams:", "a shard per voxel"], []),
        ("4", "Islands", ["face-connected parts;", "static: support joins", "through edges, corners"], []),
        ("5", "BodyBroken", ["sent in the step,", "before the pieces'", "bodies exist"], []),
    ]
    for i, (num, title, lines, mono_lines) in enumerate(cards):
        x = 64 + i * (w + gap)
        last = i == 4
        s.rect(x, y, w, h, fill=BLUE_FILL if last else PANEL, stroke=BLUE if last else LINE,
               sw=2.5 if last else 2)
        s.circle(x + 40, y + 44, 20, fill=ORANGE, stroke="none", sw=0)
        s.text(x + 40, y + 52, num, size=22, weight=800, fill=BG, anchor="middle")
        s.text(x + 74, y + 53, title, size=26, weight=700, fill=BLUE if last else TEXT)
        for k, ln in enumerate(lines):
            s.text(x + 24, y + 112 + k * 32, ln, size=19 if k not in mono_lines else 17,
                   fill=TEXT if k == 0 else MUTED, mono=k in mono_lines and k == 0)
        if i < 4:
            s.arrow([(x + w + 4, y + h / 2), (x + w + gap - 5, y + h / 2)], color=MUTED, sw=3)
    # strike motif in card 1: a small cube wall with a crack
    # fork from card 5
    fx = 64 + 4 * (w + gap) + w / 2
    oy = 520
    s.path(f"M {fx} {y + h + 4} L {fx} {oy - 40}", stroke=MUTED, sw=3)
    lb = (930, oy, 290, 188)
    rb = (1246, oy, 290, 188)
    s.arrow([(fx, oy - 40), (lb[0] + lb[2] / 2, oy - 40), (lb[0] + lb[2] / 2, oy - 6)], color=MUTED, sw=3)
    s.arrow([(fx, oy - 40), (rb[0] + rb[2] / 2, oy - 40), (rb[0] + rb[2] / 2, oy - 6)], color=MUTED, sw=3)
    x, yy, ww, hh = lb
    s.rect(x, yy, ww, hh, fill=BLUE_FILL, stroke=BLUE, sw=2)
    s.text(x + 22, yy + 40, "A Jolt body", size=23, weight=700, fill=BLUE)
    for k, ln in enumerate(["a big piece, or any piece", "of a networked body;", "in the solver, collides, stacks"]):
        s.text(x + 22, yy + 80 + k * 30, ln, size=18, fill=TEXT if k == 0 else MUTED)
    x, yy, ww, hh = rb
    s.rect(x, yy, ww, hh, fill=ORANGE_FILL, stroke=ORANGE, sw=2)
    s.text(x + 22, yy + 40, "Cheap debris", size=23, weight=700, fill=ORANGE)
    for k, ln in enumerate(["≤ maxVoxels (Mayhem: 64);", "falls and bounces off static,", "not in solver or queries"]):
        s.text(x + 22, yy + 80 + k * 30, ln, size=18, fill=TEXT if k == 0 else MUTED)
    for k in range(4):
        s.cube(x + ww - 40 - (k % 2) * 26, yy + 22 + k * 9 - (k // 2) * 14, 9 + k % 2 * 2)
    s.text(930, oy + 228, "Marina barrage: 753 of 935 live pieces were ≤ 64 voxels.", size=17, fill=MUTED)
    s.rich(930, oy + 254, [("Physics step ", MUTED, 400), ("9.0–9.5 → 5.9–6.2 ms", TEXT, 700),
                           (" with cheap debris.", MUTED, 400)], size=17)

    # determinism panel
    dx, dy, dw, dh = 64, 498, 832, 262
    s.rect(dx, dy, dw, dh, fill=PANEL, stroke=LINE)
    s.text(dx + 24, dy + 42, "One fixed step, in a fixed order", size=23, weight=700)
    steps = [("new bodies", "NetId order"), ("commands", "(tick, issuer, seq)"), ("Jolt step", "fixedDelta"),
             ("breaks", "splits, events")]
    sw_, sg = 176, 22
    for k, (a, b) in enumerate(steps):
        x = dx + 24 + k * (sw_ + sg)
        s.rect(x, dy + 68, sw_, 76, fill=PANEL2, stroke=ORANGE if k == 3 else LINE, sw=2, rx=10)
        s.text(x + sw_ / 2, dy + 100, a, size=19, weight=700, anchor="middle")
        s.text(x + sw_ / 2, dy + 126, b, size=14 if k == 1 else 15, fill=MUTED, anchor="middle", mono=k == 1)
        if k < 3:
            s.arrow([(x + sw_ + 3, dy + 106), (x + sw_ + sg - 3, dy + 106)], color=MUTED, sw=2.5)
    s.check(dx + 40, dy + 186, 13)
    s.text(dx + 64, dy + 193, "No clocks, thread counts, libm or unordered iteration feed a step", size=18)
    s.check(dx + 40, dy + 226, 13)
    s.rich(dx + 64, dy + 233, [("The golden recording replays bit for bit, ", TEXT, 400),
                               ("physics_golden.rec", MUTED, 400, True)], size=18)

    s.footer("docs/concepts/physics.md  ·  runtime/physics.h  ·  docs/plans/cheap-debris.md")
    return s


# =================================================================================================
# 5. Networking
# =================================================================================================
def fig_network():
    s = Svg()
    s.header("Server-authoritative, on the deterministic simulation",
             "Clients send input. The server sends what happened. What crosses machines is a NetId.",
             kicker="Networking")
    top = 196
    # server
    sx, sw_, sh = 64, 560, 560
    s.rect(sx, top, sw_, sh, fill=BLUE_FILL, stroke=BLUE, sw=2.5)
    s.text(sx + 26, top + 46, "Server", size=30, weight=700, fill=BLUE)
    s.text(sx + 152, top + 45, "owns everything but input", size=20, fill=MUTED)
    rows = [("Simulates the whole world", "physics, breaks, support passes"),
            ("Orders every command", "(tick, issuer, sequence), issuer = client"),
            ("Runs the load rule per client", "its player is the viewer: interest")]
    for k, (a, b) in enumerate(rows):
        yy = top + 98 + k * 70
        s.circle(sx + 38, yy - 6, 6, fill=ORANGE, stroke="none", sw=0)
        s.text(sx + 56, yy, a, size=21, weight=600)
        s.text(sx + 56, yy + 28, b, size=17, fill=MUTED, mono=k == 1 and False)
    # interest map
    mx, my, mw, mh = sx + 26, top + 318, sw_ - 52, 214
    s.rect(mx, my, mw, mh, fill=BG, stroke=LINE, sw=1.5, rx=10)
    for i in range(0, int(mw), 22):
        s.line(mx + i, my + 2, mx + i, my + mh - 2, stroke=PANEL2, sw=1)
    for j in range(0, int(mh), 22):
        s.line(mx + 2, my + j, mx + mw - 2, my + j, stroke=PANEL2, sw=1)
    for (px, py, col, name) in [(mx + 150, my + 88, ORANGE, "client 1"), (mx + 330, my + 96, BLUE, "client 2")]:
        s.circle(px, py, 70, fill=col, stroke=col, sw=1.5, opacity=0.13)
        s.circle(px, py, 70, fill="none", stroke=col, sw=1.5, dash="5 5")
        s.circle(px, py, 32, fill=col, stroke="none", sw=0, opacity=0.35)
        s.circle(px, py, 7, fill=col, stroke=BG, sw=2)
    s.text(mx + 150 - 92, my + 34, "client 1", size=15, fill=ORANGE, anchor="end", weight=700)
    s.text(mx + 330 + 92, my + 42, "client 2", size=15, fill=BLUE, anchor="start", weight=700)
    s.text(mx + 12, my + mh - 12, "inner: Active  ·  ring: Kept  ·  outside: Absent", size=15, fill=MUTED)

    # client
    cx, cw = 1000, 536
    s.rect(cx, top, cw, sh, fill=PANEL, stroke=ORANGE, sw=2.5)
    s.text(cx + 26, top + 46, "Client", size=30, weight=700, fill=ORANGE)
    s.text(cx + 140, top + 45, "simulates only its own player", size=20, fill=MUTED)
    crow = [("Own character: predicted", "applies its input at once; off by 1 mm", "or 1 cm/s → replays inputs since"),
            ("Everyone else: NetProxy", "drawn 0.1 s behind the newest", "snapshot, interpolated"),
            ("World changes: applied", "no fracture, no support passes;", "pieces arrive with their NetIds")]
    for k, (a, b, c) in enumerate(crow):
        yy = top + 98 + k * 112
        s.circle(cx + 38, yy - 6, 6, fill=ORANGE, stroke="none", sw=0)
        s.text(cx + 56, yy, a, size=21, weight=600)
        s.text(cx + 56, yy + 30, b, size=17, fill=MUTED)
        s.text(cx + 56, yy + 54, c, size=17, fill=MUTED)
    s.text(cx + 26, top + 482, "Clock runs up to 5% fast or slow to keep", size=17, fill=MUTED)
    s.text(cx + 26, top + 506, "about two inputs waiting at the server.", size=17, fill=MUTED)

    # wire
    wx0, wx1 = sx + sw_ + 10, cx - 10
    mid = (wx0 + wx1) / 2
    lanes = [
        (top + 96, "to", "snapshots", "30/s, unreliable, 64,000 B/s a client", BLUE),
        (top + 216, "to", "world changes", "results, reliable, in order", BLUE),
        (top + 336, "to", "input acks", "with the character's state", BLUE),
        (top + 456, "from", "input", "every fixed step, repeated", ORANGE),
    ]
    for yy, d, a, b, col in lanes:
        pts = [(wx0, yy), (wx1, yy)] if d == "to" else [(wx1, yy), (wx0, yy)]
        s.arrow(pts, color=col, sw=3.5)
        s.text(mid, yy - 40, a, size=21, weight=700, anchor="middle", fill=col)
        s.text(mid, yy - 14, b, size=16, anchor="middle", fill=MUTED)
    s.text(mid, top + 540, "ENet, or loopback in tests", size=16, anchor="middle", fill=DIM, italic=True)

    # bottom banner
    by = 790
    s.rich(800, by, [("NetId ", ORANGE, 700, True), ("crosses machines;  never an Entity, a handle or a body id",
                                                     MUTED, 400)], size=20, anchor="middle")
    s.footer("docs/plans/networking.md  ·  include/runtime/replication.h  ·  runtime/net.h")
    return s


# =================================================================================================
# 6. A renderer folder
# =================================================================================================
def fig_renderer():
    s = Svg()
    s.header("A renderer is a folder",
             "resources.json declares, render.json orders, the shaders include the engine's library. "
             "This is the gallery's fast renderer.", kicker="Rendering")
    top = 196
    # folder tree
    tx, tw = 64, 372
    s.rect(tx, top, tw, 596, fill=PANEL, stroke=LINE)
    s.text(tx + 24, top + 44, "renderers/fast/", size=22, weight=700, mono=True, fill=ORANGE)
    tree = [("resources.json", "uniforms, shaders,", "textures, framebuffers"),
            ("render.json", "the passes, in order", None),
            ("shaders/*.frag", "→ .spv, compiled by", "projv_compile_shaders()")]
    for k, (a, b, c) in enumerate(tree):
        yy = top + 100 + k * 112
        s.path(f"M {tx + 34} {yy - 40} L {tx + 34} {yy - 6} L {tx + 52} {yy - 6}", stroke=DIM, sw=2)
        s.text(tx + 62, yy, a, size=20, weight=700, mono=True)
        s.text(tx + 62, yy + 28, b, size=17, fill=MUTED)
        if c:
            s.text(tx + 62, yy + 52, c, size=17 if "(" not in c else 15, fill=MUTED, mono="(" in c)
    s.line(tx + 24, top + 432, tx + tw - 24, top + 432, stroke=LINE, sw=1.5)
    s.text(tx + 24, top + 470, "Sampler slots", size=20, weight=700)
    s.rich(tx + 24, top + 504, [("0–8 ", ORANGE, 700, True), ("the pass's inputs", MUTED, 400)], size=18)
    s.rich(tx + 24, top + 536, [("9–15 ", BLUE, 700, True), ("the scene and the pool", MUTED, 400)], size=18)
    s.text(tx + 24, top + 568, "Paths resolve from the working dir.", size=15, fill=DIM)

    # passes
    px, pw, ph, pg = 476, 330, 72, 16
    passes = [("gbuffer_shade", ["scene", "camera"], "fbo 1 · G-buffer, 7 targets, ½"),
              ("ssao", ["camera"], "fbo 2 · aoRaw, ½"),
              ("combine_blur", ["engine"], "fbo 3 · shaded, ½"),
              ("reconstruct", ["camera", "filter", "engine"], "fbo 4 · full resolution"),
              ("resolve", ["engine"], "fbo 5 · resolved"),
              ("display", ["color"], "−1 · the window")]
    tagcol = {"scene": ORANGE, "camera": BLUE, "engine": MUTED, "filter": MUTED, "color": BLUE}
    ox = px + pw + 40
    for k, (name, tags, out) in enumerate(passes):
        yy = top + k * (ph + pg)
        s.rect(px, yy, pw, ph, fill=PANEL, stroke=ORANGE if k == 0 else LINE, sw=2, rx=12)
        s.text(px + 18, yy + 30, f"{k + 1}  {name}", size=20, weight=700, mono=True)
        tx2 = px + 18
        for t in tags:
            tx2 += s.pill(tx2, yy + 40, t, color=tagcol[t], size=14, h=24, pad=9) + 8
        s.arrow([(px + pw + 4, yy + ph / 2), (ox - 6, yy + ph / 2)], color=DIM, sw=2.5)
        s.rect(ox, yy + 12, 250, ph - 24, fill=PANEL2, stroke=LINE, sw=1.5, rx=10)
        s.text(ox + 14, yy + ph / 2 + 7, out, size=17, fill=TEXT if k == 5 else MUTED)
        if k < 5:
            s.arrow([(px + 40, yy + ph + 1), (px + 40, yy + ph + pg - 2)], color=MUTED, sw=2.5)
    # resolve feedback loop
    ry = top + 4 * (ph + pg)
    lx_ = ox + 250
    s.path(f"M {lx_ + 2} {ry + ph/2} L {lx_ + 22} {ry + ph/2} Q {lx_ + 34} {ry + ph/2} {lx_ + 34} {ry + ph/2 - 12} "
           f"L {lx_ + 34} {ry - 2} Q {lx_ + 34} {ry - 8} {lx_ + 26} {ry - 8} L {px + pw - 28} {ry - 8} "
           f"L {px + pw - 28} {ry - 1}", stroke=ORANGE, sw=2.5, dash="6 5", marker="orange")
    by = top + 6 * (ph + pg) + 8
    s.text(px, by + 10, "fbo 5 is read and written by pass 5: double-buffered at load, it reads last",
           size=16, fill=ORANGE)
    s.text(px, by + 32, "frame's copy (ping-pong). Nothing to declare.", size=16, fill=ORANGE)

    # library
    lx, lw = 1186, 350
    s.rect(lx, top, lw, 596, fill=PANEL, stroke=LINE)
    s.text(lx + 24, top + 44, "shaders/include/", size=21, weight=700, mono=True, fill=BLUE)
    lib = [("pjv_scene.sc", "the voxel march", ORANGE), ("pjv_material.sc", "palette, materials", None),
           ("pjv_voxel_pool.sc", "the pool's two banks", None), ("pjv_camera.sc", "the engine camera", BLUE),
           ("pjv_engine.sc", "engine-owned uniforms", MUTED), ("pjv_filter.sc", "taps and tents", MUTED),
           ("pjv_color.sc", "display transform", BLUE)]
    for k, (f, d, col) in enumerate(lib):
        yy = top + 92 + k * 70
        indent = 34 if k in (1, 2) else 0
        if indent:
            s.path(f"M {lx + 32} {yy - 32} L {lx + 32} {yy - 6} L {lx + 50} {yy - 6}", stroke=DIM, sw=1.5)
        s.text(lx + 24 + indent, yy, f, size=18, weight=700, mono=True, fill=col or TEXT)
        s.text(lx + 24 + indent, yy + 26, d, size=16, fill=MUTED)

    s.footer("docs/reference/formats/renderer-folder.md  ·  docs/reference/shader-library.md  ·  "
             "examples/30-renderers/renderers/fast/")
    return s


FIGURES = [
    ("01-engine-layering", fig_architecture),
    ("02-tile-table", fig_tile_table),
    ("03-world-lod", fig_world_lod),
    ("04-break-pipeline", fig_break),
    ("05-networking", fig_network),
    ("06-renderer-folder", fig_renderer),
]


def main():
    only = set(sys.argv[1:])
    for name, fn in FIGURES:
        if only and name not in only:
            continue
        svg = os.path.join(OUT, name + ".svg")
        with open(svg, "w") as f:
            f.write(fn().render())
        png = os.path.join(OUT, name + ".png")
        subprocess.run(["rsvg-convert", "-z", "2", "-o", png, svg], check=True)
        print(png)


if __name__ == "__main__":
    main()
