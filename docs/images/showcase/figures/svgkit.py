"""A small SVG kit shared by every figure: one palette, one type scale, one set of shapes.

Run make_figures.py; this file only holds the pieces.
"""
from xml.sax.saxutils import escape

W, H = 1600, 900

# Palette: dark ground, a warm voxel orange, a cool blue, neutrals; red only for "never".
BG = "#0f1115"
PANEL = "#161a22"
PANEL2 = "#1d222c"
LINE = "#2c3340"
TEXT = "#eceff4"
MUTED = "#a3acba"
DIM = "#6b7484"
ORANGE = "#f39237"
ORANGE_FILL = "#2b1d10"
ORANGE_SOFT = "#b86a24"
BLUE = "#4ea8ff"
BLUE_FILL = "#10213a"
BLUE_SOFT = "#2f6fb0"
RED = "#ff5f56"
RED_FILL = "#2a1414"

SANS = "Inter, 'DejaVu Sans', 'Helvetica Neue', Arial, sans-serif"
MONO = "'JetBrains Mono', 'DejaVu Sans Mono', 'Noto Sans Mono', monospace"


class Svg:
    def __init__(self, w=W, h=H):
        self.w, self.h = w, h
        self.parts = []

    def add(self, s):
        self.parts.append(s)

    # ---- primitives ---------------------------------------------------------------------------
    def rect(self, x, y, w, h, fill=PANEL, stroke=LINE, sw=2, rx=14, dash=None, opacity=None):
        d = f' stroke-dasharray="{dash}"' if dash else ""
        o = f' opacity="{opacity}"' if opacity is not None else ""
        self.add(f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="{rx}" fill="{fill}" '
                 f'stroke="{stroke}" stroke-width="{sw}"{d}{o}/>')

    def text(self, x, y, s, size=22, fill=TEXT, weight=400, anchor="start", mono=False, italic=False,
             opacity=None, spacing=None):
        fam = MONO if mono else SANS
        st = ' font-style="italic"' if italic else ""
        o = f' opacity="{opacity}"' if opacity is not None else ""
        ls = f' letter-spacing="{spacing}"' if spacing is not None else ""
        self.add(f'<text x="{x}" y="{y}" font-family="{fam}" font-size="{size}" font-weight="{weight}" '
                 f'fill="{fill}" text-anchor="{anchor}"{st}{o}{ls}>{escape(s)}</text>')

    def rich(self, x, y, runs, size=22, anchor="start", mono=False):
        """runs: list of (text, fill, weight[, mono]) on one line."""
        fam = MONO if mono else SANS
        spans = []
        for r in runs:
            t, f, wgt = r[0], r[1], r[2]
            m = f' font-family="{MONO}"' if len(r) > 3 and r[3] else ""
            spans.append(f'<tspan fill="{f}" font-weight="{wgt}"{m}>{escape(t)}</tspan>')
        self.add(f'<text x="{x}" y="{y}" font-family="{fam}" font-size="{size}" '
                 f'text-anchor="{anchor}" xml:space="preserve">{"".join(spans)}</text>')

    def line(self, x1, y1, x2, y2, stroke=LINE, sw=2, dash=None, opacity=None):
        d = f' stroke-dasharray="{dash}"' if dash else ""
        o = f' opacity="{opacity}"' if opacity is not None else ""
        self.add(f'<line x1="{x1}" y1="{y1}" x2="{x2}" y2="{y2}" stroke="{stroke}" stroke-width="{sw}" '
                 f'stroke-linecap="round"{d}{o}/>')

    def path(self, d, stroke=LINE, sw=2, fill="none", dash=None, marker=None, opacity=None):
        ds = f' stroke-dasharray="{dash}"' if dash else ""
        m = f' marker-end="url(#ah-{marker})"' if marker else ""
        o = f' opacity="{opacity}"' if opacity is not None else ""
        self.add(f'<path d="{d}" stroke="{stroke}" stroke-width="{sw}" fill="{fill}" '
                 f'stroke-linecap="round" stroke-linejoin="round"{ds}{m}{o}/>')

    def arrow(self, pts, color=MUTED, sw=3, dash=None, name=None):
        """Polyline with an arrowhead at the end. `name` picks the marker colour (defined in defs)."""
        d = "M " + " L ".join(f"{x} {y}" for x, y in pts)
        self.path(d, stroke=color, sw=sw, dash=dash, marker=name or _marker_for(color))

    def circle(self, cx, cy, r, fill="none", stroke=LINE, sw=2, dash=None, opacity=None):
        d = f' stroke-dasharray="{dash}"' if dash else ""
        o = f' opacity="{opacity}"' if opacity is not None else ""
        self.add(f'<circle cx="{cx}" cy="{cy}" r="{r}" fill="{fill}" stroke="{stroke}" stroke-width="{sw}"{d}{o}/>')

    def pill(self, x, y, s, color=BLUE, fill=None, size=17, mono=True, h=30, pad=12, cw=None):
        """A small tag. Width from a per-character estimate (monospace: exact enough)."""
        cw = cw or (size * (0.61 if mono else 0.56))
        w = int(len(s) * cw + 2 * pad)
        self.rect(x, y, w, h, fill=fill or PANEL2, stroke=color, sw=1.5, rx=h / 2)
        self.text(x + w / 2, y + h / 2 + size * 0.36, s, size=size, fill=color, mono=mono, anchor="middle",
                  weight=500)
        return w

    def cross(self, cx, cy, r=15, color=RED):
        self.circle(cx, cy, r, fill=BG, stroke=color, sw=2.5)
        k = r * 0.45
        self.line(cx - k, cy - k, cx + k, cy + k, stroke=color, sw=3)
        self.line(cx - k, cy + k, cx + k, cy - k, stroke=color, sw=3)

    def check(self, cx, cy, r=15, color=BLUE):
        self.circle(cx, cy, r, fill=BG, stroke=color, sw=2.5)
        self.path(f"M {cx - r*0.45} {cy + r*0.02} L {cx - r*0.1} {cy + r*0.38} L {cx + r*0.5} {cy - r*0.35}",
                  stroke=color, sw=3)

    def cube(self, x, y, s, top=ORANGE, left=ORANGE_SOFT, right="#7a4416", stroke=None, sw=1):
        """An isometric cube whose top vertex is at (x, y), edge s."""
        c, h = s * 0.866, s * 0.5
        st = f' stroke="{stroke}" stroke-width="{sw}" stroke-linejoin="round"' if stroke else ""
        self.add(f'<path d="M {x} {y} L {x+c} {y+h} L {x} {y+2*h} L {x-c} {y+h} Z" fill="{top}"{st}/>')
        self.add(f'<path d="M {x-c} {y+h} L {x} {y+2*h} L {x} {y+2*h+s} L {x-c} {y+h+s} Z" fill="{left}"{st}/>')
        self.add(f'<path d="M {x+c} {y+h} L {x} {y+2*h} L {x} {y+2*h+s} L {x+c} {y+h+s} Z" fill="{right}"{st}/>')

    # ---- figure furniture ---------------------------------------------------------------------
    def header(self, title, subtitle=None, kicker=None):
        y = 80
        if kicker:
            self.text(64, 62, kicker.upper(), size=16, fill=ORANGE, weight=700, spacing=2.5)
            y = 104
        self.text(64, y, title, size=44, weight=700)
        if subtitle:
            self.text(64, y + 40, subtitle, size=22, fill=MUTED)

    def footer(self, sources):
        self.text(64, self.h - 34, sources, size=15, fill=DIM, mono=True)
        self.wordmark()

    def wordmark(self):
        x, y = self.w - 64, self.h - 34
        self.text(x, y, "ProjectV", size=22, weight=700, anchor="end", fill=TEXT)
        self.cube(x - 122, y - 22, 12)

    def render(self):
        defs = ["<defs>"]
        for name, col in MARKERS.items():
            defs.append(f'<marker id="ah-{name}" viewBox="0 0 10 10" refX="8.5" refY="5" markerWidth="5" '
                        f'markerHeight="5" orient="auto-start-reverse"><path d="M 0 0 L 10 5 L 0 10 z" '
                        f'fill="{col}"/></marker>')
        defs.append('<pattern id="hatch-blue" width="10" height="10" patternUnits="userSpaceOnUse" '
                    'patternTransform="rotate(45)"><rect width="10" height="10" fill="#10213a"/>'
                    '<line x1="0" y1="0" x2="0" y2="10" stroke="#2f6fb0" stroke-width="3"/></pattern>')
        defs.append("</defs>")
        head = (f'<svg xmlns="http://www.w3.org/2000/svg" width="{self.w}" height="{self.h}" '
                f'viewBox="0 0 {self.w} {self.h}">')
        bg = f'<rect width="{self.w}" height="{self.h}" fill="{BG}"/>'
        return "\n".join([head, *defs, bg, *self.parts, "</svg>"]) + "\n"


MARKERS = {"muted": MUTED, "orange": ORANGE, "blue": BLUE, "red": RED, "text": TEXT, "dim": DIM}


def _marker_for(color):
    for k, v in MARKERS.items():
        if v == color:
            return k
    return "muted"
