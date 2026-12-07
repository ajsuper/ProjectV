#!/usr/bin/env python3
# The tool bar's glyphs (docs/plans/terraformer.md, D22): 32x32 white shapes on transparent, 4x4 supersampled,
# written as uncompressed 32-bit TGA. The HUD tints them (image-color). Run here to remake them.
import math, struct

N, SS = 32, 4

def seg(px, py, ax, ay, bx, by):
    dx, dy = bx - ax, by - ay
    t = max(0.0, min(1.0, ((px - ax) * dx + (py - ay) * dy) / (dx * dx + dy * dy)))
    return math.hypot(px - (ax + t * dx), py - (ay + t * dy))

def tri(px, py, a, b, c):
    def side(p, q, r): return (p[0] - r[0]) * (q[1] - r[1]) - (q[0] - r[0]) * (p[1] - r[1])
    d1, d2, d3 = side((px, py), a, b), side((px, py), b, c), side((px, py), c, a)
    neg = d1 < 0 or d2 < 0 or d3 < 0
    pos = d1 > 0 or d2 > 0 or d3 > 0
    return not (neg and pos)

def line(w): return lambda segs: lambda x, y: any(seg(x, y, *s) <= w for s in segs)

def arrow(x0, y0, x1, y1, w=1.6, head=5.0):
    ang = math.atan2(y1 - y0, x1 - x0)
    l = (x1 - head * math.cos(ang - 0.6), y1 - head * math.sin(ang - 0.6))
    r = (x1 - head * math.cos(ang + 0.6), y1 - head * math.sin(ang + 0.6))
    return [(x0, y0, x1, y1), (x1, y1, *l), (x1, y1, *r)]

def ground(x, y, top):   # solid under a curve top(x)
    return y >= top(x)

shapes = {
    'raise': lambda x, y: ground(x, y, lambda u: 29 - 9 * max(0.0, 1 - ((u - 16) / 13) ** 2)) and y <= 30
                          or line(1.6)(arrow(16, 16, 16, 3))(x, y),
    'lower': lambda x, y: (ground(x, y, lambda u: 20 + 8 * max(0.0, 1 - ((u - 16) / 11) ** 2)) and y <= 30)
                          or line(1.6)(arrow(16, 2, 16, 15))(x, y),
    'flatten': lambda x, y: (19 <= y <= 30 and abs(x - 16) <= 14)
                            or line(1.5)(arrow(2, 12, 12, 12, head=4) + arrow(30, 12, 20, 12, head=4))(x, y),
    'mountain': lambda x, y: (tri(x, y, (1, 30), (13, 4), (25, 30)) and not abs(y - (13.5 + 1.6 * math.sin(x * 1.3))) <= 0.8)
                             or tri(x, y, (16, 30), (24, 14), (31, 30)),
    'sphere-add': lambda x, y: abs(math.hypot(x - 16, y - 16) - 12) <= 1.8 or line(1.6)([(16, 10, 16, 22), (10, 16, 22, 16)])(x, y),
    'sphere-remove': lambda x, y: abs(math.hypot(x - 16, y - 16) - 12) <= 1.8 or line(1.6)([(10, 16, 22, 16)])(x, y),
    # Excavate: a cliff with a ball bitten from its foot, its cap overhanging the hole.
    'excavate': lambda x, y: (2 <= x <= 30 and 6 <= y <= 30 and math.hypot(x - 24, y - 24) > 8.5 and not (x > 24 and y > 24))
                             or (abs(math.hypot(x - 24, y - 24) - 8.5) <= 0.9 and x <= 24 and y >= 15 and x >= 15),
}

for name, f in shapes.items():
    px = bytearray()
    for row in range(N - 1, -1, -1):   # TGA rows bottom first
        for col in range(N):
            hits = sum(1 for i in range(SS) for j in range(SS) if f(col + (i + 0.5) / SS, row + (j + 0.5) / SS))
            a = round(255 * hits / (SS * SS))
            px += bytes((255, 255, 255, a))
    header = struct.pack('<BBBHHBHHHHBB', 0, 0, 2, 0, 0, 0, 0, 0, N, N, 32, 8)
    open(name + '.tga', 'wb').write(header + px)
    print(name)
