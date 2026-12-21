#!/usr/bin/env python3
# Builds assets/logo.svg and assets/icon.svg (text as outlines, so no font is needed to view them).
# Needs fontTools and the Cinzel font (SIL OFL): https://github.com/google/fonts/tree/main/ofl/cinzel
# Usage: make_logo.py <Cinzel[wght].ttf> assets   then render the PNGs, e.g. rsvg-convert assets/logo.svg -o assets/logo.png
import sys
from fontTools.ttLib import TTFont
from fontTools.varLib.instancer import instantiateVariableFont
from fontTools.pens.svgPathPen import SVGPathPen
from fontTools.pens.transformPen import TransformPen

font = TTFont(sys.argv[1]); out = sys.argv[2]
upm = font['head'].unitsPerEm

def inst(w):
    f = TTFont(sys.argv[1]); return instantiateVariableFont(f, {"wght": w})
def text_path(f, s, x, y, size, spacing):
    gs = f.getGlyphSet(); cmap = f.getBestCmap(); sc = size / f['head'].unitsPerEm
    d = []; cx = x
    for ch in s:
        if ch == ' ': cx += f['hmtx']['space'][0] * sc + spacing; continue
        g = cmap[ord(ch)]
        pen = SVGPathPen(gs)
        gs[g].draw(TransformPen(pen, (sc, 0, 0, -sc, cx, y)))
        d.append(pen.getCommands())
        cx += f['hmtx'][g][0] * sc + spacing
    return ' '.join(d), cx - spacing - x
black, bold = inst(900), inst(700)

DEFS = '''<defs>
 <linearGradient id="bronze" x1="0" y1="0" x2="0" y2="1">
  <stop offset="0" stop-color="#fff1c4"/><stop offset="0.35" stop-color="#e0a94a"/>
  <stop offset="0.6" stop-color="#9c5f1c"/><stop offset="1" stop-color="#e6b55e"/></linearGradient>
 <linearGradient id="bronzeH" x1="0" y1="0" x2="1" y2="1">
  <stop offset="0" stop-color="#f6d58a"/><stop offset="0.5" stop-color="#b5762a"/><stop offset="1" stop-color="#6e3d10"/></linearGradient>
 <radialGradient id="crimson" cx="0.45" cy="0.4" r="0.7">
  <stop offset="0" stop-color="#c8312a"/><stop offset="1" stop-color="#5e0d0d"/></radialGradient>
 <linearGradient id="night" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#2a2d35"/><stop offset="1" stop-color="#121318"/></linearGradient>
</defs>'''
def shield(cx, cy, r):
    lam = f"M{cx-r*0.42:.1f},{cy+r*0.42:.1f} L{cx:.1f},{cy-r*0.5:.1f} L{cx+r*0.42:.1f},{cy+r*0.42:.1f}"
    return (f'<circle cx="{cx}" cy="{cy}" r="{r}" fill="url(#bronzeH)" stroke="#2a1505" stroke-width="{r*0.035:.1f}"/>'
            f'<circle cx="{cx}" cy="{cy}" r="{r*0.84:.1f}" fill="url(#crimson)" stroke="#2a1505" stroke-width="{r*0.018:.1f}"/>'
            f'<path d="{lam}" fill="none" stroke="#2a1505" stroke-width="{r*0.2+r*0.035:.1f}"/>'
            f'<path d="{lam}" fill="none" stroke="url(#bronze)" stroke-width="{r*0.2:.1f}"/>')
def emblem(x, y, r):   # two overlapping shields: the back one up-left, the front one down-right
    return shield(x, y, r) + shield(x + r, y + r * 0.21, r)

# logo: emblem + wordmark + subtitle, sized from the measured text
word, ww = text_path(black, "PHALANX", 0, 0, 150, 8)
sub, sw = text_path(bold, "SPARTAN: TOTAL WARRIOR · NATIVE PORT", 0, 0, 26, 6)
r = 118; ex = 30 + r; tx = ex + 2 * r + 36
W = int(tx + max(ww, sw) + 30); H = 400
logo = (f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}">{DEFS}'
        + emblem(ex, 180, r)
        + f'<g transform="translate({tx},240)"><path d="{word}" fill="url(#bronze)" stroke="#2a1505" stroke-width="5" stroke-linejoin="round" paint-order="stroke"/></g>'
        + f'<g transform="translate({tx + 4},322)"><path d="{sub}" fill="#e8c27a" stroke="#2a1505" stroke-width="3" stroke-linejoin="round" paint-order="stroke"/></g></svg>')
open(f"{out}/logo.svg", "w").write(logo)

# icon: the emblem on a rounded dark square (1024)
icon = ('<svg xmlns="http://www.w3.org/2000/svg" width="1024" height="1024" viewBox="0 0 1024 1024">' + DEFS
        + '<rect x="0" y="0" width="1024" height="1024" rx="230" fill="url(#night)"/>' + emblem(387, 486, 250) + '</svg>')
open(f"{out}/icon.svg", "w").write(icon)
print(W, H)
