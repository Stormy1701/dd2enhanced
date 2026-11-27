"""New HD artwork for the track-select screen: the seven track logo cards
(256x128, and their 128x64 versions) and the seven track photos (128x80).

Nothing here is taken from the game's pixels: every card and every photo is
painted from scratch with vector shapes, procedural noise and Windows fonts
(the helpers of tools/hd_art.py). The scenes are new compositions in the
spirit of each track (night city, dusk canyon, stadium bend, forest cliff,
billboard hills, dirt canyon, city outskirts); signs carry made-up names.

With --shots <folder> (screenshots of each track taken in the HD renderer,
named as in SHOTS), the photos are cut from those instead: below the HUD,
the player's car painted out with the road beside it.

Used by tools/hd_art.py (step 4); can also be run on its own to preview:
    py tools/hd_tracks.py <out folder> [--scale 8] [--shots <folder>]
"""
import math
import os
import sys

import numpy as np
from PIL import Image, ImageDraw

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hd_art import (Shapes, canvas, over, fbm, gauss, smooth, luma, font, text_masks, concrete,  # noqa: E402
                    shifted, track_card as pine_hills_card, save)


# ------------------------------------------------------------------ painter


class Painter:
    """Canvas of w x h native texels at f output px per texel."""

    def __init__(self, w, h, f, seed):
        self.w, self.h, self.f = w, h, f
        self.W, self.H = int(round(w * f)), int(round(h * f))
        self.out = canvas(self.H, self.W)
        self.rng = np.random.default_rng(seed)
        yy, xx = np.mgrid[0:self.H, 0:self.W].astype(np.float32)
        self.y = (yy + 0.5) / f
        self.x = (xx + 0.5) / f
        self.ones = np.ones((self.H, self.W), np.float32)

    def shapes(self):
        return Shapes(self.w, self.h, self.f)

    def mask(self, fn):
        s = self.shapes()
        fn(s)
        return s.mask()

    def poly(self, pts):
        return self.mask(lambda s: s.poly(pts))

    def paint(self, col, m=None):
        over(self.out, col, self.ones if m is None else m)

    def noise(self, cell, octaves=4, gain=0.55, aspect=1.0):
        return fbm(self.H, self.W, max(1.0, cell * self.f), octaves, self.rng, gain, aspect)

    def grad(self, stops, axis='y'):
        t = self.y if axis == 'y' else self.x
        ps = [p for p, _ in stops]
        cs = np.array([c for _, c in stops], np.float32)
        return np.stack([np.interp(t, ps, cs[:, i]) for i in range(3)], -1).astype(np.float32)

    def text(self, txt, fname, box, col, shear=0.0, stroke=0.0, outline=None, variation=None,
             align='c', shadow=None):
        b = fit_box(txt, fname, box, variation, shear, align)
        m, ms = text_masks(self.W, self.H, self.f, txt, fname, b, shear, stroke, variation)
        if shadow is not None:
            off, blur, a = shadow
            sm = ms if stroke else m
            sm = shifted(sm, int(off * self.f), int(off * self.f))
            self.paint((0, 0, 0), gauss(sm[..., None], blur * self.f)[..., 0] * a)
        if outline is not None and stroke:
            self.paint(outline, ms)
        self.paint(col, m)
        return m

    def glow(self, m, col, radius, strength):
        g = gauss(m[..., None], radius * self.f)[..., 0]
        self.out[..., :3] += np.asarray(col, np.float32) * (g * strength)[..., None]
        np.clip(self.out, 0, 1, out=self.out)

    def result(self):
        self.out[..., 3] = 1.0
        return np.clip(self.out, 0, 1)


def fit_box(txt, fname, box, variation=None, shear=0.0, align='c'):
    """The largest box of the text's natural proportions inside `box`."""
    probe = font(fname, 400, variation)
    l, t, r, b = ImageDraw.Draw(Image.new('L', (1, 1))).textbbox((0, 0), txt, font=probe)
    asp = (r - l) / max(1, b - t)
    x0, y0, x1, y1 = box
    bw, bh = x1 - x0, y1 - y0
    h = min(bh, bw / (asp + shear))
    w = h * (asp + shear)
    x = x0 + (bw - w) / 2 if align == 'c' else (x0 if align == 'l' else x1 - w)
    y = y0 + (bh - h) / 2
    return (x, y, x + w, y + h)


def lerp(a, b, t):
    return (a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t)


def strip(L, R, a, b):
    """Polygon of the band between fractions a and b across a road L..R."""
    return [lerp(l, r, a) for l, r in zip(L, R)] + [lerp(l, r, b) for l, r in zip(L, R)][::-1]


def road_edges(centre, width, n=48):
    """Left / right edges of a road from centre(t) and width(t), t in 0..1."""
    L, R = [], []
    for i in range(n + 1):
        t = i / n
        (x, y), (x2, y2) = centre(t), centre(min(1.0, t + 1e-3) if t < 1 else t - 1e-3)
        dx, dy = (x2 - x, y2 - y) if t < 1 else (x - x2, y - y2)
        d = math.hypot(dx, dy) or 1.0
        nx, ny = -dy / d, dx / d
        w = width(t) / 2
        L.append((x + nx * w, y + ny * w))
        R.append((x - nx * w, y - ny * w))
    return L, R


def asphalt(P, L, R, tone=0.40, lines=True, kerb=False):
    m = P.poly(L + R[::-1])
    n = P.noise(0.35, 3, 0.7)
    big = P.noise(6, 3)
    col = np.float32(tone) * (1 + 0.07 * n + 0.06 * big)
    P.paint(np.stack([col, col, col * 1.03], -1), m)
    # tyre-darkened racing line
    P.paint((0.12, 0.12, 0.13), P.poly(strip(L, R, 0.30, 0.55)) * 0.18)
    if lines:
        P.paint((0.86, 0.86, 0.82), P.poly(strip(L, R, 0.03, 0.06)) * 0.9)
        P.paint((0.86, 0.86, 0.82), P.poly(strip(L, R, 0.94, 0.97)) * 0.9)
    if kerb:
        side = L if kerb == 'L' else R
        other = R if kerb == 'L' else L
        for i in range(len(side) - 1):
            seg_l = [side[i], side[i + 1]]
            seg_r = [other[i], other[i + 1]]
            pts = strip(seg_l, seg_r, -0.06, 0.03)
            P.paint((0.80, 0.10, 0.08) if i % 2 else (0.95, 0.95, 0.93), P.poly(pts))
    return m


def grass(P, base=(0.36, 0.55, 0.18), dry=0.0):
    n = P.noise(4, 4)
    f = P.noise(0.4, 3, 0.7, aspect=3.0)
    g = np.array(base, np.float32)
    d = np.array([0.66, 0.58, 0.30], np.float32)
    mix = np.clip(dry + 0.25 * n, 0, 1)[..., None]
    c = g * (1 - mix) + d * mix
    return np.clip(c * (0.85 + 0.12 * n + 0.08 * f)[..., None], 0, 1)


def rock(P, base=(0.55, 0.45, 0.32), strata=0.35, cell=5):
    n = P.noise(cell * 2, 4)
    r = 1 - np.abs(P.noise(cell, 3, 0.5))           # ridges
    fine = P.noise(0.4, 2)
    band = np.sin(P.y * 1.7 + P.noise(cell * 1.5, 3) * 2.2) * strata
    L = 0.80 + 0.08 * n + 0.10 * smooth(r) + 0.08 * band + 0.04 * fine
    gx = np.zeros_like(n)
    gx[:, 1:] = n[:, 1:] - n[:, :-1]
    L += np.clip(gx * P.f * 1.5, -0.12, 0.12)        # lit from the left
    return np.clip(np.array(base, np.float32) * L[..., None], 0, 1)


def foliage(P, base, light, cell=1.2):
    n = P.noise(cell * 2.0, 4, 0.5)
    t = smooth((n + 0.6) / 2.2)[..., None]
    return np.clip(np.array(base, np.float32) * (1 - t) + np.array(light, np.float32) * t, 0, 1)


def crowd(P, rows=0.9, tint=(1, 1, 1)):
    """Grandstand full of spectators: random colour per seat, darker gaps."""
    h, w = int(P.h * 2.2), int(P.w * 2.2)
    seats = P.rng.random((h, w, 3)).astype(np.float32)
    seats = seats * 0.30 + 0.30 + 0.15 * P.rng.random((h, w, 1)).astype(np.float32)
    big = np.asarray(Image.fromarray((seats * 255).astype(np.uint8)).resize((P.W, P.H), Image.NEAREST),
                     np.float32) / 255
    big = gauss(big, P.f * 0.18)
    gap = 0.75 + 0.25 * np.cos(P.y * math.tau / rows) ** 2
    return np.clip(big * gap[..., None] * np.array(tint, np.float32), 0, 1)


def pines(s, spots):
    for px, py, ph in spots:
        for i in range(4):
            yb = py - i * ph * 0.22
            ww = ph * (0.30 - i * 0.06)
            s.poly([(px, yb - ph * 0.40), (px + ww, yb), (px - ww, yb)])
        s.rect(px - ph * 0.04, py, px + ph * 0.04, py + ph * 0.1)


def bushes(s, spots):
    for x, y, r in spots:
        s.circle(x, y, r)
        s.circle(x - r * 0.6, y + r * 0.2, r * 0.7)
        s.circle(x + r * 0.6, y + r * 0.25, r * 0.65)


def draw_trees(P, kind, spots, base, light, shadow=True):
    fn = pines if kind == 'pine' else bushes
    m = P.mask(lambda s: fn(s, spots))
    if shadow:
        P.paint((0, 0, 0), shifted(gauss(m[..., None], P.f * 0.4)[..., 0], int(P.f * 0.6), int(P.f * 0.9)) * 0.35)
    P.paint(foliage(P, base, light, 0.6), m)
    # lit upper-left rim
    hl = np.clip(m - shifted(m, int(P.f * 0.5), int(P.f * 0.4)), 0, 1)
    P.paint(np.array(light, np.float32) * 1.15, hl * 0.6)


def sky(P, stops, clouds=0.0, cloud_col=(1, 1, 1), y_end=None, aspect=3.0, cell=10):
    c = P.grad(stops)
    if clouds:
        n = P.noise(cell, 5, aspect=1.0 / aspect)
        cm = smooth((n - 0.3) / 1.3) * clouds
        if y_end is not None:
            cm *= smooth((y_end - P.y) / (y_end * 0.4))
        shade = 0.75 + 0.25 * smooth((P.noise(cell * 0.5, 3) + 1) / 2)
        c = c * (1 - cm[..., None]) + np.array(cloud_col, np.float32) * shade[..., None] * cm[..., None]
    P.paint(np.clip(c, 0, 1))


def billboard(P, x0, y0, x1, y1, bg, fg, txt, fname='impact.ttf', legs=True):
    if legs:
        for lx in (x0 + (x1 - x0) * 0.2, x0 + (x1 - x0) * 0.8):
            P.paint((0.18, 0.18, 0.19), P.mask(lambda s: s.rect(lx - 0.4, y1, lx + 0.4, y1 + (y1 - y0) * 0.6)))
    P.paint((0.92, 0.92, 0.9), P.mask(lambda s: s.rect(x0 - 0.5, y0 - 0.5, x1 + 0.5, y1 + 0.5)))
    m = P.mask(lambda s: s.rect(x0, y0, x1, y1))
    v = np.clip((P.y - y0) / max(1, y1 - y0), 0, 1)
    c = np.array(bg, np.float32) * (1.1 - 0.25 * v)[..., None]
    P.paint(np.clip(c, 0, 1), m)
    pad = (y1 - y0) * 0.18
    P.text(txt, fname, (x0 + pad, y0 + pad, x1 - pad, y1 - pad), fg)


# ------------------------------------------------------------------- photos


def photo_night_city(f, seed=101):
    P = Painter(128, 80, f, seed)
    sky(P, [(0, (0.05, 0.03, 0.14)), (40, (0.22, 0.10, 0.34)), (70, (0.32, 0.14, 0.30))])
    st = P.rng.random((P.H, P.W)) > 0.9993
    P.paint((0.9, 0.9, 1.0), gauss(st[..., None].astype(np.float32), f * 0.15)[..., 0] * 4 * (P.y < 30))
    # far tower
    P.paint((0.10, 0.07, 0.14), P.mask(lambda s: s.rect(96, 0, 128, 64)))
    # office block with warm windows
    P.paint((0.16, 0.10, 0.09), P.poly([(62, 10), (124, 2), (124, 66), (62, 66)]))
    lit = P.shapes()
    dim = P.shapes()
    for r in range(11):
        for c in range(8):
            x = 65 + c * 7.2
            top = 10 - (x - 62) * (8 / 62)
            y = top + 3 + r * 5.0
            (lit if P.rng.random() < 0.6 else dim).rect(x, y, x + 4.6, y + 3.0)
    lm = lit.mask()
    warm = P.grad([(62, (1.0, 0.85, 0.45)), (124, (1.0, 0.70, 0.35))], 'x') * (0.8 + 0.2 * P.noise(2, 2))[..., None]
    P.paint(np.clip(warm, 0, 1), lm)
    P.paint((0.22, 0.16, 0.20), dim.mask())
    P.glow(lm, (1.0, 0.6, 0.25), 1.2, 0.35)
    # glass arena on the left: curved facade
    top = lambda x: 4 + (x / 58) ** 1.6 * 10
    face = [(x, top(x)) for x in np.linspace(0, 58, 24)] + [(58, 58), (0, 62)]
    fm = P.poly(face)
    refl = P.grad([(0, (0.10, 0.35, 0.55)), (30, (0.05, 0.20, 0.38)), (60, (0.03, 0.08, 0.16))])
    refl = refl * (0.85 + 0.3 * smooth((P.noise(5, 3, aspect=0.3) + 0.5)))[..., None]
    P.paint(np.clip(refl, 0, 1), fm)
    gl = P.shapes()
    for i in range(1, 10):
        x = i * 6.2
        gl.line([(x, top(x)), (x, 60)], 0.25)
    for j in range(1, 9):
        gl.line([(x, top(x) + j * 5.5) for x in np.linspace(0, 58, 16)], 0.25)
    P.paint((0.65, 0.85, 1.0), gl.mask() * fm * 0.55)
    P.paint((0.85, 0.9, 1.0), P.mask(lambda s: s.line([(x, top(x)) for x in np.linspace(0, 58, 24)], 0.7)))
    # neon signs
    P.paint((0.02, 0.02, 0.03), P.mask(lambda s: s.rect(3, 36, 46, 56, radius=1)))
    m = P.text('DINER', 'impact.ttf', (6, 37.5, 43, 47.5), (1.0, 0.25, 0.25), shear=0.12)
    P.glow(m, (1.0, 0.1, 0.1), 1.5, 1.2)
    m = P.text('OPEN ALL NIGHT', 'arialbi.ttf', (6, 49, 43, 54), (1.0, 0.85, 0.3))
    P.glow(m, (1.0, 0.7, 0.1), 1.0, 0.8)
    P.paint((0.04, 0.02, 0.03), P.mask(lambda s: s.rect(50, 19, 57, 58)))
    vm = np.zeros((P.H, P.W), np.float32)
    for i, ch in enumerate('HOTEL'):
        vm = np.maximum(vm, text_masks(P.W, P.H, f, ch, 'arialbd.ttf', fit_box(ch, 'arialbd.ttf',
                                                                                  (51, 21 + i * 7.3, 56, 27 + i * 7.3)))[0])
    P.paint((1.0, 0.3, 0.7), vm)
    P.glow(vm, (1.0, 0.1, 0.5), 1.4, 1.2)
    # street
    st = P.grad([(62, (0.20, 0.12, 0.18)), (80, (0.45, 0.30, 0.32))])
    st = st * (0.9 + 0.1 * P.noise(1, 3))[..., None]
    P.paint(np.clip(st, 0, 1), P.poly([(0, 62), (58, 58), (128, 66), (128, 80), (0, 80)]))
    kerb = P.mask(lambda s: s.line([(0, 72), (128, 75)], 0.6))
    P.paint((0.6, 0.5, 0.5), kerb)
    for lx in (62, 100):
        P.paint((0.08, 0.06, 0.07), P.mask(lambda s: s.rect(lx - 0.4, 44, lx + 0.4, 73)))
        lamp = P.mask(lambda s: s.circle(lx, 44, 1.3))
        P.paint((1.0, 0.95, 0.8), lamp)
        P.glow(lamp, (1.0, 0.8, 0.5), 4, 0.9)
        pool = P.mask(lambda s: s.ellipse(lx - 9, 70, lx + 9, 78))
        P.paint((1.0, 0.8, 0.55), gauss(pool[..., None], f * 2)[..., 0] * 0.3)
    return P.result()


def photo_canyon_dusk(f, seed=102):
    P = Painter(128, 80, f, seed)
    sky(P, [(0, (0.30, 0.22, 0.24)), (14, (0.62, 0.42, 0.34)), (26, (0.96, 0.74, 0.46)), (34, (1.0, 0.86, 0.6))],
        clouds=0.8, cloud_col=(0.42, 0.30, 0.30), y_end=22, aspect=5, cell=8)
    xs = np.linspace(0, 128, 65)
    h1 = 27 + 2.5 * np.sin(xs * 0.09) + 1.5 * np.sin(xs * 0.23 + 1)
    P.paint((0.38, 0.32, 0.36), P.poly(list(zip(xs, h1)) + [(128, 60), (0, 60)]))
    h2 = 31 + 2 * np.sin(xs * 0.13 + 2) + 1 * np.sin(xs * 0.4)
    P.paint((0.28, 0.24, 0.26), P.poly(list(zip(xs, h2)) + [(128, 60), (0, 60)]))
    slope = [(30, 80), (52, 46), (76, 30), (100, 22), (128, 16), (128, 80)]
    sm = P.poly(slope)
    r = rock(P, (0.62, 0.46, 0.28), 0.4, 4)
    lightx = smooth((P.x - 40) / 90)[..., None]
    P.paint(np.clip(r * (0.75 + 0.45 * lightx) * np.array([1.05, 0.98, 0.9]), 0, 1), sm)
    P.paint((0.95, 0.65, 0.35), P.mask(lambda s: s.line([(52, 46), (76, 30), (100, 22), (128, 16)], 0.5)) * 0.6)
    L, R = road_edges(lambda t: (118 - 66 * t + 6 * math.sin(t * 3), 79 - 42 * t), lambda t: 13 * (1 - t) ** 1.2 + 1.2)
    asphalt(P, L, R, 0.42, lines=False)
    rail = P.shapes()
    rail.line(L, 0.35)
    for i in range(0, len(L), 3):
        x, y = L[i]
        rail.line([(x, y), (x, y + 1.2 * (1 - i / len(L)) + 0.4)], 0.3)
    P.paint((0.80, 0.80, 0.78), rail.mask())
    fg = P.poly([(0, 56), (24, 52), (44, 60), (70, 80), (0, 80)])
    P.paint(grass(P, (0.50, 0.50, 0.20), 0.65), fg)
    blades = P.noise(0.15, 2, aspect=0.15)
    P.paint((0.3, 0.26, 0.12), fg * smooth((blades - 1.0) * 2) * 0.5)
    # billboard at the left
    bm = P.poly([(0, 38), (24, 44), (24, 74), (0, 79)])
    P.paint(np.clip(P.grad([(0, (0.10, 0.18, 0.62)), (24, (0.06, 0.10, 0.40))], 'x'), 0, 1), bm)
    P.paint((0.04, 0.05, 0.2), P.poly([(24, 44), (26, 45), (26, 73), (24, 74)]))
    m, _ = text_masks(P.W, P.H, f, 'DD2', 'impact.ttf', (2, 50, 21, 66), shear=-0.05)
    P.paint((1.0, 0.85, 0.2), m)
    P.paint((0.6, 0.65, 0.7), P.mask(lambda s: s.rect(100.5, 66, 101.3, 70)))   # marshal
    return P.result()


def photo_stadium(f, seed=103):
    P = Painter(128, 80, f, seed)
    sky(P, [(0, (0.62, 0.74, 0.86)), (20, (0.88, 0.90, 0.90))], clouds=0.5, cell=14)
    xs = np.linspace(0, 128, 90)
    top = 10 + 3 * np.sin(xs * 0.2) + 1.5 * np.sin(xs * 0.7 + 1) - xs * 0.03
    tm = P.poly(list(zip(xs, top)) + [(128, 40), (0, 40)])
    P.paint(foliage(P, (0.14, 0.26, 0.08), (0.42, 0.58, 0.16), 0.9), tm)
    P.paint(grass(P, (0.34, 0.56, 0.16), 0.1), P.poly([(0, 30), (128, 26), (128, 80), (0, 80)]))
    # grandstand
    top_e = [(26, 25), (128, 31)]
    bot_e = [(26, 33), (128, 58)]
    gm = P.poly(top_e + bot_e[::-1])
    P.paint(crowd(P, 0.9), gm)
    P.paint((0.25, 0.25, 0.27), P.poly([(25, 23), (128, 28), (128, 32), (25, 26)]))
    wall = P.poly([(26, 33), (128, 58), (128, 63), (26, 35.5)])
    P.paint((0.60, 0.60, 0.62), wall)
    kerb = P.shapes()
    for i in range(24):
        a, b = i / 24, (i + 1) / 24
        p0, p1 = lerp((26, 35.5), (128, 63), a), lerp((26, 35.5), (128, 63), b)
        if i % 2:
            kerb.poly([p0, p1, (p1[0], p1[1] + 1.6 * b + 0.3), (p0[0], p0[1] + 1.6 * a + 0.3)])
    P.paint((0.85, 0.12, 0.1), kerb.mask())
    # the bend
    inner = [(0, 38), (30, 40), (56, 50), (78, 64), (92, 80)]
    outer = [(0, 34), (26, 35.5), (128, 63), (128, 80)]
    rm = P.poly(outer + inner[::-1][:-1] + [(0, 38)])
    n = P.noise(0.35, 3, 0.7)
    col = 0.48 * (1 + 0.07 * n)
    P.paint(np.stack([col, col, col * 1.02], -1), rm)
    P.paint((0.9, 0.9, 0.88), P.mask(lambda s: s.line(inner, 0.6)))
    P.paint((0.2, 0.2, 0.2), P.mask(lambda s: s.line([(28, 37), (70, 50), (110, 72), (118, 80)], 3)) * 0.12)
    spots = [(6, 48, 3.5), (18, 54, 4), (8, 64, 4.5), (30, 62, 4), (22, 74, 5), (46, 70, 4.5), (40, 56, 3),
             (60, 76, 4), (4, 76, 4)]
    draw_trees(P, 'bush', spots, (0.10, 0.25, 0.06), (0.38, 0.58, 0.16))
    return P.result()


def photo_forest_cliff(f, seed=104):
    P = Painter(128, 80, f, seed)
    sky(P, [(0, (0.50, 0.50, 0.50)), (20, (0.74, 0.72, 0.68))], clouds=0.6, cloud_col=(0.85, 0.84, 0.8), cell=16)
    xs = np.linspace(0, 128, 120)
    tl = 15 + 2 * np.sin(xs * 0.3) + 1.2 * np.sin(xs * 1.1)
    P.paint(foliage(P, (0.10, 0.16, 0.08), (0.24, 0.32, 0.14), 0.6), P.poly(list(zip(xs, tl)) + [(128, 40), (0, 40)]))
    P.paint((0.55, 0.55, 0.55), P.mask(lambda s: s.line([(22, 21), (72, 18)], 0.8)))   # footbridge
    for x in range(26, 72, 6):
        P.paint((0.4, 0.4, 0.42), P.mask(lambda s: s.line([(x, 21 - (x - 22) * 0.06), (x, 28)], 0.35)))
    cliff_top = 28 + 3 * np.sin(xs * 0.07) - xs * 0.03
    cliff = list(zip(xs[30:], cliff_top[30:])) + [(128, 58), (28, 58)]
    cm = P.poly(cliff)
    r = rock(P, (0.48, 0.42, 0.34), 0.15, 3)
    cracks = smooth((np.abs(P.noise(1.5, 3, aspect=8.0)) < 0.08).astype(np.float32))
    P.paint(np.clip(r * (1 - 0.35 * cracks[..., None]), 0, 1), cm)
    P.paint(grass(P, (0.28, 0.44, 0.14), 0.2), P.poly([(0, 30), (34, 30), (28, 58), (0, 60)]))
    spots = [(x, cliff_top[min(119, int(x / 128 * 119))] + 1, 10 + 5 * P.rng.random()) for x in
             np.linspace(36, 124, 12)]
    draw_trees(P, 'pine', spots, (0.06, 0.18, 0.06), (0.20, 0.36, 0.12))
    draw_trees(P, 'pine', [(92, 52, 9), (106, 50, 8), (6, 42, 10), (14, 44, 8)],
               (0.08, 0.20, 0.07), (0.24, 0.40, 0.14))
    P.paint(grass(P, (0.32, 0.46, 0.16), 0.3), P.poly([(0, 54), (128, 52), (128, 62), (0, 66)]))
    P.paint(grass(P, (0.30, 0.42, 0.15), 0.35), P.poly([(0, 60), (128, 58), (128, 80), (0, 80)]))
    L, R = road_edges(lambda t: (-4 + 136 * t, 74 - 14 * math.sin(t * 2.6) + 2 * t), lambda t: 22 - 12 * t)
    asphalt(P, L, R, 0.44, lines=True)
    arm = [(0, 75), (38, 56)]
    P.paint((0.1, 0.1, 0.08), P.mask(lambda s: s.line(arm, 2.6)))
    stripes = P.shapes()
    for i in range(10):
        a, b = i / 10, (i + 0.5) / 10
        stripes.line([lerp(*arm, a), lerp(*arm, b)], 2.0, round_caps=False)
    P.paint((0.95, 0.80, 0.10), P.mask(lambda s: s.line(arm, 2.0)))
    P.paint((0.08, 0.08, 0.06), stripes.mask())
    P.paint((0.05, 0.05, 0.05), P.mask(lambda s: s.rect(34, 50, 46, 56)))
    P.paint((0.95, 0.8, 0.1), P.mask(lambda s: s.poly([(36, 55), (40, 51), (44, 55)])))
    return P.result()


def photo_hills(f, seed=105):
    P = Painter(128, 80, f, seed)
    sky(P, [(0, (0.40, 0.58, 0.82)), (14, (0.75, 0.82, 0.88))], clouds=0.4, cell=14)
    xs = np.linspace(0, 128, 100)
    tl = 8 + 2 * np.sin(xs * 0.5) + 1 * np.sin(xs * 1.3)
    P.paint(foliage(P, (0.07, 0.15, 0.06), (0.18, 0.30, 0.10), 0.5), P.poly(list(zip(xs, tl)) + [(128, 30), (0, 30)]))
    hill = list(zip(xs, 14 + 18 * (1 - xs / 128) + 2 * np.sin(xs * 0.1))) + [(128, 80), (0, 80)]
    P.paint(grass(P, (0.52, 0.60, 0.18), 0.5), P.poly(hill))
    draw_trees(P, 'pine', [(4, 46, 14), (14, 54, 12), (22, 62, 14), (56, 34, 9), (66, 30, 10), (70, 36, 8),
                           (88, 22, 8), (96, 26, 9), (114, 18, 7), (8, 74, 14)],
               (0.05, 0.14, 0.05), (0.18, 0.32, 0.10))
    billboard(P, 6, 14, 42, 24, (0.10, 0.30, 0.80), (1, 1, 1), 'WILD RIDE')
    billboard(P, 48, 22, 60, 30, (0.92, 0.92, 0.95), (0.1, 0.2, 0.6), 'DD2', 'arialbd.ttf')
    sign = P.poly([(78, 24), (106, 30), (104, 44), (76, 36)])
    P.paint((0.15, 0.15, 0.15), P.mask(lambda s: (s.rect(86, 38, 87, 50), s.rect(98, 42, 99, 52))))
    P.paint((0.95, 0.95, 0.92), P.poly([(77, 23), (107, 29), (105, 45), (75, 37)]))
    P.paint(np.clip(P.grad([(24, (0.80, 0.10, 0.12)), (44, (0.55, 0.05, 0.08))]), 0, 1), sign)
    m, _ = text_masks(P.W, P.H, f, 'WRECKERS', 'impact.ttf', (80, 28, 102, 37), shear=0.1)
    P.paint((1, 1, 1), np.clip(m * sign, 0, 1))
    L, R = road_edges(lambda t: (52 + 80 * t - 18 * math.sin(t * 2.4), 90 - 50 * t ** 0.9),
                      lambda t: 46 * (1 - t) ** 1.3 + 5)
    P.paint((0.20, 0.20, 0.21), P.poly(strip(L, R, -0.10, 0.0)))
    asphalt(P, L, R, 0.46, lines=False, kerb='L')
    return P.result()


def photo_dirt_canyon(f, seed=106):
    P = Painter(128, 80, f, seed)
    r = rock(P, (0.66, 0.52, 0.34), 0.0, 3)
    hi = smooth(1 - np.abs(P.noise(3.0, 3)))
    r = r * (0.85 + 0.25 * hi[..., None])
    P.paint(np.clip(r, 0, 1))
    dirt = P.poly([(70, 0), (92, 0), (128, 36), (128, 80), (108, 80), (88, 40)])
    dc = np.array([0.50, 0.22, 0.12], np.float32) * (0.85 + 0.12 * P.noise(0.6, 3))[..., None]
    P.paint(np.clip(dc, 0, 1), dirt)
    stand = P.poly([(88, 0), (128, 0), (128, 40)])
    P.paint(crowd(P, 1.1), stand)
    P.paint((0.25, 0.22, 0.22), P.mask(lambda s: s.line([(88, 0), (128, 40)], 1.0)))
    L, R = road_edges(lambda t: (68 + 9 * math.sin(t * 5.2 + 0.4) + 22 * t, -4 + 88 * t), lambda t: 9)
    edge = P.poly(strip(L, R, -0.18, 1.18))
    P.paint((0.80, 0.74, 0.62), edge)
    asphalt(P, L, R, 0.52, lines=False)
    P.paint((0, 0, 0), shifted(gauss(edge[..., None], f * 0.8)[..., 0], int(f), int(f)) * 0.25 * (1 - edge))
    return P.result()


def photo_city_day(f, seed=107):
    P = Painter(128, 80, f, seed)
    sky(P, [(0, (0.70, 0.58, 0.60)), (40, (0.95, 0.88, 0.84))], clouds=0.7, cloud_col=(1.0, 0.95, 0.93), cell=16)
    P.paint((0.70, 0.66, 0.68), P.mask(lambda s: (s.rect(88, 30, 100, 50), s.rect(104, 34, 118, 50))))
    tower = P.mask(lambda s: s.rect(58, 6, 80, 50))
    tc = P.grad([(58, (0.96, 0.96, 0.95)), (80, (0.70, 0.70, 0.74))], 'x')
    P.paint(tc, tower)
    cols = P.shapes()
    for x in np.arange(60, 80, 2.2):
        cols.rect(x, 9, x + 0.9, 50)
    P.paint((0.48, 0.48, 0.52), cols.mask() * 0.8)
    P.paint((0.80, 0.80, 0.82), P.mask(lambda s: s.rect(80, 12, 90, 50)))
    # brick block in perspective
    tl, tr, br, bl = (0, 24), (56, 22), (56, 50), (0, 58)
    P.paint(np.clip(np.array([0.62, 0.30, 0.22], np.float32) * (0.9 + 0.1 * P.noise(0.5, 2))[..., None], 0, 1),
            P.poly([tl, tr, br, bl]))
    win = P.shapes()
    for j in range(6):
        a, b = 0.08 + j * 0.15, 0.08 + j * 0.15 + 0.07
        win.poly([lerp(tl, bl, a), lerp(tr, br, a), lerp(tr, br, b), lerp(tl, bl, b)])
    wm = win.mask()
    P.paint(np.clip(P.grad([(0, (0.62, 0.72, 0.82)), (56, (0.85, 0.88, 0.92))], 'x'), 0, 1), wm)
    mull = P.shapes()
    for x in np.arange(2, 56, 3):
        mull.line([(x, 22), (x, 60)], 0.35)
    P.paint((0.5, 0.25, 0.2), mull.mask() * wm)
    P.paint((0.15, 0.55, 0.85), P.poly([(0, 48), (5, 47), (5, 62), (0, 63)]))
    draw_trees(P, 'bush', [(x, 49 + P.rng.random(), 2.2 + P.rng.random()) for x in np.arange(58, 128, 5)],
               (0.12, 0.22, 0.08), (0.36, 0.48, 0.16), shadow=False)
    P.paint(grass(P, (0.48, 0.40, 0.22), 0.7), P.poly([(0, 58), (56, 50), (128, 50), (128, 80), (0, 80)]))
    L, R = road_edges(lambda t: (18 + 120 * t ** 0.85, 92 - 52 * t ** 0.6), lambda t: 44 * (1 - t) ** 1.6 + 2.5)
    asphalt(P, L, R, 0.52, lines=False)
    fence = P.shapes()
    for i in range(0, len(L) - 2, 2):
        x, y = L[i]
        hgt = 3.5 * (1 - i / len(L)) + 0.8
        fence.line([(x, y - 0.5), (x, y - hgt)], 0.25 + 0.4 * (1 - i / len(L)))
    fence.line([(x, y - (3.5 * (1 - i / len(L)) + 0.8) * 0.8) for i, (x, y) in enumerate(L[:-2])], 0.25)
    P.paint((0.18, 0.18, 0.2), fence.mask())
    return P.result()


# -------------------------------------------------------------------- cards


def card_base(f, seed, tone=(0.84, 0.82, 0.78)):
    P = Painter(256, 128, f, seed)
    t = np.ones((P.H, P.W, 3), np.float32) * np.array(tone, np.float32)
    P.paint(concrete(P.W, P.H, f, t, seed, cracks=False, stains=0.35))
    return P


def feather(s, root, tip, w0, w1, bend):
    pts_l, pts_r = [], []
    dx, dy = tip[0] - root[0], tip[1] - root[1]
    d = math.hypot(dx, dy)
    nx, ny = -dy / d, dx / d
    for i in range(21):
        t = i / 20
        c = (root[0] + dx * t + nx * bend * math.sin(t * math.pi), root[1] + dy * t + ny * bend * math.sin(t * math.pi))
        w = (w0 + (w1 - w0) * t) * (1 - t ** 6) / 2
        pts_l.append((c[0] + nx * w, c[1] + ny * w))
        pts_r.append((c[0] - nx * w, c[1] - ny * w))
    s.poly(pts_l + pts_r[::-1])


def card_chalk_canyon(f, seed=201):
    P = card_base(f, seed)
    cx, cy = 128, 52
    outer, inner = P.shapes(), P.shapes()
    for side in (-1, 1):
        for i in range(6):
            root = (cx + side * (8 + i * 2.5), cy - 2 - i * 1.5)
            tip = (cx + side * (14 + i * 7.5), 4 + i * 6.5)
            feather(outer, root, tip, 7.5, 3.5, side * 3)
            feather(inner, (root[0] - side * 1.2, root[1] + 1), (tip[0] - side * 1.5, tip[1] + 8), 2.6, 1.2, side * 3)
    om, im = outer.mask(), inner.mask()
    P.paint((0, 0, 0), shifted(gauss(om[..., None], f * 0.8)[..., 0], int(f * 1.2), int(f * 1.5)) * 0.35)
    wing = P.grad([(0, (0.62, 0.66, 0.76)), (40, (0.22, 0.26, 0.46)), (60, (0.10, 0.12, 0.30))])
    wing = wing * (0.9 + 0.12 * P.noise(0.5, 2, aspect=0.3))[..., None]
    P.paint(np.clip(wing, 0, 1), om)
    edge = np.clip(om - shifted(om, int(f * 0.5), int(-f * 0.3)), 0, 1)
    P.paint((0.95, 0.96, 1.0), edge * 0.7)
    P.paint(np.clip(P.grad([(10, (0.95, 0.25, 0.20)), (50, (0.65, 0.05, 0.08))]), 0, 1), im)
    ring = P.mask(lambda s: s.ring(cx, cy, 14, 19))
    disc = P.mask(lambda s: s.circle(cx, cy, 19.5))
    P.paint((0, 0, 0), shifted(gauss(disc[..., None], f)[..., 0], int(f * 1.2), int(f * 1.5)) * 0.4)
    P.paint((0.93, 0.93, 0.95), disc)
    P.paint(np.clip(P.grad([(33, (0.22, 0.26, 0.62)), (71, (0.04, 0.06, 0.28))]), 0, 1), ring)
    P.paint((1, 1, 1), P.mask(lambda s: s.arc(cx, cy, 18, 200, 290, 0.8)) * 0.6)
    P.text('CC', 'georgiaz.ttf', (cx - 11, cy - 9, cx + 11, cy + 9), (0.75, 0.08, 0.10), stroke=0.6,
           outline=(0.04, 0.06, 0.28))
    P.text('CHALK CANYON', 'bahnschrift.ttf', (24, 90, 232, 116), (0.06, 0.10, 0.36), stroke=1.0,
           outline=(0.97, 0.97, 0.98), variation='Bold', shadow=(0.8, 0.6, 0.5))
    return P.result()


def card_motorplex(f, seed=202):
    P = Painter(256, 128, f, seed)
    P.paint(P.grad([(0, (1.0, 1.0, 1.0)), (128, (0.92, 0.93, 0.95))]))
    shield = [(8, 6), (66, 6), (66, 96), (37, 122), (8, 96)]
    sm = P.poly(shield)
    P.paint((0, 0, 0), shifted(gauss(sm[..., None], f)[..., 0], int(f * 1.5), int(f * 2)) * 0.3)
    P.paint(np.clip(P.grad([(6, (0.14, 0.14, 0.16)), (122, (0.02, 0.02, 0.03))]), 0, 1), sm)
    P.text('SCA', 'impact.ttf', (12, 10, 62, 38), (1, 1, 1), shear=0.18)
    sun = P.mask(lambda s: s.circle(37, 76, 22))
    sc = P.grad([(54, (1.0, 0.86, 0.25)), (76, (1.0, 0.45, 0.08)), (98, (0.85, 0.08, 0.06))])
    slits = P.shapes()
    for i in range(6):
        y = 78 + i * 3.6
        slits.rect(0, y, 80, y + 0.6 + i * 0.35)
    P.paint(sc, np.clip(sun - slits.mask(), 0, 1) * sm)
    P.glow(sun * 0.5, (1.0, 0.4, 0.1), 3, 0.25)
    m = P.text('MOTORPLEX', 'impact.ttf', (74, 30, 250, 74), (1, 1, 1), stroke=1.2, outline=(0.25, 0.02, 0.02),
               shear=0.1, shadow=(1.0, 0.8, 0.5))
    fill = P.grad([(34, (1.0, 0.75, 0.15)), (54, (1.0, 0.38, 0.05)), (72, (0.80, 0.08, 0.04))])
    P.paint(fill, m)
    P.paint((1, 1, 1), m * smooth((44 - P.y) / 6) * 0.35)
    P.text('THE HOME OF STOCK CAR RACING', 'arialbi.ttf', (96, 78, 250, 88), (0.55, 0.05, 0.04))
    return P.result()


def card_black_sail(f, seed=203):
    P = Painter(256, 128, f, seed)
    P.paint(P.grad([(0, (1.0, 1.0, 1.0)), (64, (0.88, 0.92, 0.97)), (80, (0.55, 0.72, 0.90)),
                    (128, (0.20, 0.42, 0.72))]))
    n = P.noise(22, 4, 0.5, aspect=0.35)
    cm = smooth((n + 0.2) / 1.1) * smooth((P.y - 70) / 12)
    shade = 0.80 + 0.20 * smooth((P.noise(10, 3, 0.5) + 1) / 2) - 0.15 * smooth((P.y - 100) / 28)
    P.paint(np.stack([shade, shade, shade * 1.02], -1), cm)
    for k, (dx, col, a) in enumerate([(-10, (0.65, 0.92, 0.95), 0.55), (-5, (0.35, 0.82, 0.88), 0.75),
                                      (0, (0.05, 0.62, 0.72), 1.0)]):
        mast_top, foot = (156 + dx, 6), (178 + dx, 100)
        belly = [(mast_top[0] - 34 * math.sin(t * math.pi) ** 0.9 + (foot[0] - mast_top[0]) * t,
                  mast_top[1] + (foot[1] - mast_top[1]) * t) for t in np.linspace(0, 1, 30)]
        back = [(foot[0] - 4 - 6 * math.sin(t * math.pi), foot[1] - (foot[1] - mast_top[1]) * t)
                for t in np.linspace(0, 1, 20)]
        m = P.poly(belly + back)
        g = P.grad([(100 + dx * 2, np.array(col) * 0.6), (150 + dx, col), (180, np.array(col) * 1.1)], 'x')
        P.paint(np.clip(g, 0, 1), m * a)
    P.paint((0.04, 0.08, 0.16), P.mask(lambda s: s.line([(160, 4), (181, 100)], 0.7)))
    P.text('Black Sail', 'trebuc.ttf', (58, 50, 176, 76), (0.04, 0.42, 0.62), stroke=0.7,
           outline=(1, 1, 1), shadow=(0.6, 0.6, 0.35))
    P.text('VALLEY', 'bahnschrift.ttf', (150, 74, 250, 92), (0.04, 0.08, 0.36), stroke=0.7, outline=(1, 1, 1),
           variation='Bold')
    return P.result()


def card_ccr(f, seed=204):
    P = Painter(256, 128, f, seed)
    grain = (0.96 + 0.05 * P.noise(0.6, 3))[..., None]
    P.paint(np.clip(np.array([0.95, 0.38, 0.05], np.float32) * grain, 0, 1), P.mask(lambda s: s.rect(0, 0, 142, 62)))
    P.paint(np.clip(np.array([0.98, 0.60, 0.08], np.float32) * grain, 0, 1),
            P.mask(lambda s: s.rect(142, 0, 256, 62)))
    sheen = smooth((P.x - P.y * 0.6 - 40) / 60) * smooth((200 - P.x + P.y * 0.6) / 60)
    P.paint((1, 1, 0.9), sheen * (P.y < 62) * 0.12)
    navy = P.grad([(62, (0.05, 0.10, 0.40)), (128, (0.02, 0.04, 0.22))])
    P.paint(navy, P.mask(lambda s: s.rect(0, 62, 256, 128)))
    P.paint((1.0, 0.78, 0.30), P.mask(lambda s: s.rect(0, 61.2, 256, 62.6)))
    m = P.text('CCR', 'bahnschrift.ttf', (6, 20, 196, 70), (0.42, 0.05, 0.05), variation='Bold',
               shadow=(1.2, 1.0, 0.45))
    P.paint((0.62, 0.12, 0.08), m * smooth((40 - P.y) / 20) * 0.6)
    for txt, y in (('CAPRIO', 72), ('COUNTY', 88)):
        P.text(txt, 'bahnschrift.ttf', (146, y, 246, y + 13), (1, 1, 1), variation='Bold', align='l')
    P.text('RACEWAY', 'bahnschrift.ttf', (146, 106, 230, 118), (0.98, 0.58, 0.08), variation='Bold', align='l')
    return P.result()


def card_ultimate(f, seed=205):
    P = card_base(f, seed)
    P.text('THE', 'arialbd.ttf', (54, 8, 74, 16), (0.08, 0.12, 0.45))
    om = P.mask(lambda s: (s.ellipse(54, 12, 202, 70), s.ellipse(62, 18, 194, 64, fill=0)))
    P.paint((0, 0, 0), shifted(gauss(om[..., None], f)[..., 0], int(f), int(f * 1.2)) * 0.35)
    P.paint(np.clip(P.grad([(12, (0.20, 0.26, 0.70)), (70, (0.04, 0.06, 0.32))]), 0, 1), om)
    P.text('SCA', 'arialbi.ttf', (82, 22, 174, 62), (0.08, 0.12, 0.48), stroke=0.9, outline=(1, 1, 1),
           variation=None, shadow=(0.8, 0.6, 0.4))
    P.text('Ultimate Destruction', 'arialbd.ttf', (12, 76, 244, 98), (0.05, 0.05, 0.06), shadow=(0.6, 0.5, 0.35))
    P.text('SpeedWay', 'segoescb.ttf', (84, 98, 172, 120), (0.85, 0.08, 0.06), shear=0.1, stroke=0.5,
           outline=(0.35, 0.02, 0.02))
    return P.result()


def goose(s, x, y, sc, ang, wing_up=1.0):
    ca, sa = math.cos(ang), math.sin(ang)
    T = lambda pts: [(x + (px * ca - py * sa) * sc, y + (px * sa + py * ca) * sc) for px, py in pts]
    body = [(9 * math.cos(t), 2.8 * math.sin(t)) for t in np.linspace(0, math.tau, 28)]
    s.poly(T(body))
    s.poly(T([(6, -1.4), (16, -3.6), (17, -2.2), (7, 1.0)]))
    s.poly(T([(16.5 + 2.4 * math.cos(t), -3.1 + 1.5 * math.sin(t)) for t in np.linspace(0, math.tau, 16)]))
    s.poly(T([(18.5, -3.6), (21.5, -3.0), (18.5, -2.4)]))
    s.poly(T([(-8, -1), (-13, -0.4), (-12.5, 1.6), (-8, 1.4)]))
    w = wing_up
    s.poly(T([(-3, -2), (4, -2.4), (0, -9 * w), (-6, -18 * w), (-12, -22 * w), (-8, -12 * w)]))
    s.poly(T([(-2, 1.5), (3, 1.8), (-4, 8 * w), (-10, 10 * w)]))


def card_liberty(f, seed=206):
    P = card_base(f, seed, (0.86, 0.84, 0.80))
    sh = P.shapes()
    goose(sh, 82, 40, 1.45, -0.32, 1.0)
    goose(sh, 132, 28, 1.25, -0.40, 0.7)
    goose(sh, 178, 14, 1.0, -0.30, 1.1)
    m = sh.mask()
    P.paint((0, 0, 0), shifted(gauss(m[..., None], f * 1.2)[..., 0], int(f * 1.5), int(f * 2)) * 0.25)
    P.paint(np.clip(P.grad([(0, (0.16, 0.15, 0.14)), (60, (0.03, 0.03, 0.03))]), 0, 1), m)
    lm = P.text('Liberty City', 'georgia.ttf', (30, 60, 226, 92), (1, 1, 1), shadow=(0.7, 0.6, 0.35))
    P.paint(np.clip(P.grad([(62, (0.86, 0.58, 0.36)), (92, (0.62, 0.32, 0.18))]), 0, 1), lm)
    P.paint((0.10, 0.08, 0.06), P.mask(lambda s: s.rect(34, 95.2, 222, 95.8)))
    P.text('the worlds premier street raceway', 'georgia.ttf', (36, 98, 220, 108), (0.08, 0.06, 0.05))
    return P.result()


# ------------------------------------------------------------ arena cards
# The four Destruction Derby arenas, drawn new in the spirit of each original
# logo: Red Pike's weathered stencil on red, The Colosseum carved in stone,
# The Pit glowing green in the dark, Death Bowl's neon stripes.


def card_red_pike(f, seed=207):
    P = Painter(256, 128, f, seed)
    n = P.noise(6, 4, 0.55)
    base = P.grad([(0, (0.62, 0.08, 0.07)), (128, (0.40, 0.04, 0.05))])
    base = base * (0.85 + 0.22 * n)[..., None]
    P.paint(np.clip(base, 0, 1))
    # scuffed paint and rust streaks
    streak = smooth((P.noise(1.5, 3, 0.5, aspect=0.15) - 0.6) * 2.5)
    P.paint((0.20, 0.03, 0.03), streak * 0.5)
    chips = smooth((P.noise(2.5, 4) - 1.1) * 3)
    P.paint((0.78, 0.66, 0.50), chips * 0.35)
    P.paint((0, 0, 0), P.mask(lambda s: s.rect(0, 0, 256, 3)) * 0.4)
    P.paint((0, 0, 0), P.mask(lambda s: s.rect(0, 125, 256, 128)) * 0.4)
    cream = (0.95, 0.88, 0.70)
    P.text('RED PIKE', 'impact.ttf', (70, 8, 186, 34), cream, stroke=1.0, outline=(0.12, 0.02, 0.02),
           shadow=(1.4, 0.8, 0.7))
    m = P.text('ARENA', 'impact.ttf', (14, 34, 242, 122), cream, stroke=1.6, outline=(0.12, 0.02, 0.02),
               shadow=(2.4, 1.2, 0.75))
    # weathered letters: worn patches show the red through
    wear = smooth((P.noise(5, 3) - 1.0) * 2.0) * m
    P.paint((0.60, 0.16, 0.10), wear * 0.30)
    P.paint((0.55, 0.42, 0.28), m * smooth((P.y - 60) / 60) * 0.35)
    return P.result()


def card_colosseum(f, seed=208):
    P = card_base(f, seed, (0.80, 0.78, 0.74))
    def carve(txt, fname, box, depth=1.0):
        b = fit_box(txt, fname, box)
        m, _ = text_masks(P.W, P.H, P.f, txt, fname, b)
        hi = shifted(m, int(-0.6 * f * depth), int(-0.6 * f * depth))
        lo = shifted(m, int(0.6 * f * depth), int(0.6 * f * depth))
        P.paint((1.0, 0.99, 0.96), np.clip(lo - m, 0, 1) * 0.8)     # lit lower-right rim
        P.paint((0.20, 0.19, 0.17), np.clip(hi - m, 0, 1) * 0.9)    # shadowed upper-left rim
        P.paint((0.48, 0.46, 0.42), m)                               # recessed face
        return m
    carve('THE', 'times.ttf', (108, 10, 148, 28))
    carve('COLOSSEUM', 'times.ttf', (10, 30, 246, 80), 1.4)
    P.paint((0.30, 0.29, 0.27), P.mask(lambda s: s.rect(40, 86, 216, 87.2)) * 0.8)
    carve('VENI  VIDI  VICI', 'times.ttf', (70, 92, 186, 106), 0.7)
    # chisel marks and grime in the hollows
    P.paint((0.25, 0.23, 0.20), smooth((P.noise(4, 4) - 0.9) * 2) * 0.25)
    return P.result()


def card_pit(f, seed=209):
    P = Painter(256, 128, f, seed)
    n = P.noise(10, 5, 0.55)
    dark = np.stack([0.03 + 0.03 * n, 0.06 + 0.05 * n, 0.04 + 0.03 * n], -1)
    P.paint(np.clip(dark, 0, 1))
    moss = smooth((P.noise(3, 4) - 0.4) * 1.5) * smooth((P.y - 70) / 50)
    P.paint((0.05, 0.16, 0.07), moss * 0.6)
    green = (0.30, 1.0, 0.55)
    m1 = P.text('The', 'georgiaz.ttf', (12, 10, 92, 52), (0.10, 0.35, 0.18), stroke=0.8, outline=(0, 0, 0))
    m2 = P.text('PIT', 'georgiab.ttf', (86, 18, 244, 118), (0.10, 0.35, 0.18), stroke=1.2, outline=(0, 0, 0))
    m = np.clip(m1 + m2, 0, 1)
    P.glow(m, green, 6, 0.55)
    P.glow(m, green, 1.5, 0.6)
    inner = np.clip(m - shifted(m, int(1.2 * f), int(1.2 * f)), 0, 1)
    P.paint((0.70, 1.0, 0.78), inner * 0.7)
    P.paint((0.02, 0.10, 0.04), smooth((P.noise(2.0, 3) - 1.0) * 2) * m * 0.25)   # grime on the letters
    return P.result()


def card_death_bowl(f, seed=210):
    P = Painter(256, 128, f, seed)
    # vertical neon stripes
    k = np.floor(P.x / 6.0)
    rnd = (np.sin(k * 12.9898) * 43758.5453) % 1.0
    stripe = np.stack([0.02 + 0.10 * rnd, 0.30 + 0.45 * rnd, 0.32 + 0.38 * rnd], -1)
    edge = smooth(np.abs((P.x % 6.0) - 3.0) - 2.2)
    stripe = stripe * (1 - 0.6 * edge[..., None])
    stripe *= (0.55 + 0.45 * smooth((90 - P.y) / 90))[..., None]
    P.paint(np.clip(stripe, 0, 1))
    P.paint((0.85, 0.35, 0.05), P.mask(lambda s: s.rect(0, 96, 256, 128)) * smooth((P.y - 96) / 32) * 0.6)
    # emblem: a ring with swept wings
    em = P.mask(lambda s: (s.ring(128, 92, 13, 18),
                           s.poly([(110, 92), (70, 80), (40, 86), (78, 96), (110, 98)]),
                           s.poly([(146, 92), (186, 80), (216, 86), (178, 96), (146, 98)])))
    P.paint((0, 0, 0), shifted(gauss(em[..., None], f)[..., 0], int(f), int(f * 1.5)) * 0.5)
    P.paint((0.80, 0.95, 0.98), em)
    eye = P.mask(lambda s: (s.circle(123, 90, 2.6), s.circle(133, 90, 2.6)))
    P.paint((0.02, 0.06, 0.08), eye)
    for txt, box in (('DEATH', (34, 8, 150, 44)), ('BOWL', (104, 34, 226, 70))):
        m = P.text(txt, 'bahnschrift.ttf', box, (0.92, 0.98, 1.0), stroke=1.2, outline=(0.02, 0.14, 0.18),
                   variation='Bold', shear=0.12, shadow=(1.2, 0.8, 0.6))
        P.glow(m, (0.2, 0.9, 1.0), 3, 0.35)
    return P.result()


# ------------------------------------------------- photos from screenshots
# A screenshot of the HD renderer (2000x1125, 16:9) of each track gives a
# better photo than a painted scene: the view is cropped below the HUD, the
# player's car is replaced by the road beside it, and the minimap and
# position marker are kept outside the frame. Values are screenshot pixels.

SHOT_W, SHOT_H = 2000, 1125
SHOTS = {   # track name: (x0, y0, width, car box or None, texture side)
    "pine_hills": (790, 222, 920, (770, 640, 1210, 800), 'right'),
    "chalk_canyon": (652, 218, 696, None, None),
    "motorplex": (532, 222, 920, (745, 640, 1215, 800), 'left'),
    "ccr": (532, 222, 920, (745, 640, 1215, 800), 'left'),
    "black_sail": (532, 222, 920, (740, 640, 1210, 800), 'left'),
    "liberty_city": (532, 222, 920, (745, 640, 1215, 800), 'left'),
    "ultimate": (532, 222, 920, (745, 640, 1215, 800), 'left'),
}
# photo upload hash prefix -> track (the track select uploads each track's
# small card right before its photo)
PHOTO_TRACK = {"9d4737c5": "pine_hills", "a5f42a63": "chalk_canyon", "c719c6d0": "motorplex",
               "7284df91": "ccr", "97ee1b38": "black_sail", "3905ea8f": "liberty_city",
               "6de6c4a6": "ultimate",
               # arenas: rendered by tools/hd_scenes.py only (no screenshot crop / painting)
               "df9a742a": "red_pike", "cd2c3e61": "colosseum", "eccc3fd2": "the_pit", "55e218a5": "death_bowl"}


def _remove_car(a, box, side):
    x0, y0, x1, y1 = box
    w = x1 - x0
    L = a[y0:y1, x0 - 8:x0].mean(1)
    R = a[y0:y1, x1:x1 + 8].mean(1)
    t = np.linspace(0, 1, w, dtype=np.float32)[None, :, None]
    base = L[:, None] * (1 - t) + R[:, None] * t
    src = a[y0:y1, x0 - w:x0] if side == 'left' else a[y0:y1, x1:x1 + w][:, ::-1]
    fill = base + 0.7 * (src - gauss(src, 6))
    m = np.clip(np.arange(y1 - y0, dtype=np.float32) / 12.0, 0, 1)[:, None, None]
    a[y0:y1, x0:x1] = fill * m + a[y0:y1, x0:x1] * (1 - m)


def photo_from_shot(path, name, f, w=128, h=80):
    x0, y0, cw, car, side = SHOTS[name]
    im = Image.open(path).convert('RGB')
    if im.size != (SHOT_W, SHOT_H):
        im = im.resize((SHOT_W, SHOT_H), Image.LANCZOS)
    a = np.asarray(im, np.float32).copy()
    if car:
        _remove_car(a, car, side)
    ch = int(round(cw * h / w))
    crop = Image.fromarray(np.clip(a + 0.5, 0, 255).astype(np.uint8)).crop((x0, y0, x0 + cw, y0 + ch))
    rgb = np.asarray(crop.resize((w * f, h * f), Image.LANCZOS), np.float32) / 255.0
    return np.concatenate([rgb, np.ones(rgb.shape[:2] + (1,), np.float32)], -1)


def find_shot(folder, name):
    if not folder:
        return None
    for ext in ('.png', '.webp', '.jpg', '.bmp'):
        p = os.path.join(folder, name + ext)
        if os.path.exists(p):
            return p
    return None


# hash prefixes (NTSC-U) -> painter; 'small' cards are the 128x64 versions
# of the same logos, drawn from the same layout at half the texel density.
CARDS = {
    "170b702b": card_chalk_canyon, "447d734d": card_chalk_canyon,
    "19a8357a": card_motorplex, "8917375d": card_motorplex,
    "618ebfa5": card_black_sail, "3e7bbb36": card_black_sail,
    "a85a6977": card_ccr, "7e1439f4": card_ccr,
    "d2dde84d": card_ultimate, "90a60b55": card_ultimate,
    "feac823f": card_liberty, "3f326c9c": card_liberty,
    "140d4553": pine_hills_card, "e0936e98": pine_hills_card,
    # arenas: 128x64 track-select cards, then the 256x128 loading cards
    "b0869973": card_red_pike, "43aff1a8": card_colosseum, "12c55976": card_pit, "b7200e00": card_death_bowl,
    "29da1a78": card_red_pike, "8a723946": card_colosseum, "f29e39c3": card_pit, "040f58b6": card_death_bowl,
}
PHOTOS = {
    "3905ea8f": photo_night_city, "6de6c4a6": photo_canyon_dusk, "7284df91": photo_stadium,
    "97ee1b38": photo_forest_cliff, "9d4737c5": photo_hills, "a5f42a63": photo_dirt_canyon,
    "c719c6d0": photo_city_day,
}


def from_render(path, f, w=128, h=80):
    im = Image.open(path).convert('RGB').resize((w * f, h * f), Image.LANCZOS)
    rgb = np.asarray(im, np.float32) / 255.0
    return np.concatenate([rgb, np.ones(rgb.shape[:2] + (1,), np.float32)], -1)


def draw(prefix, w, f, shots=None, renders=None):
    """Artwork for the upload with this hash prefix, native width w (128 or
    256), at f output px per native texel; None if not a track image.
    renders: folder of 3D-rendered track photos (tools/hd_scenes.py,
    <track>.png); shots: folder of track screenshots (<track>.webp/png, see
    SHOTS) to cut photos from. A photo uses its render, else its
    screenshot, else a painted scene."""
    p = prefix[:8]
    if p in PHOTO_TRACK:
        rp = renders and os.path.join(renders, PHOTO_TRACK[p] + '.png')
        if rp and os.path.exists(rp):
            return from_render(rp, f)
        sp = find_shot(shots, PHOTO_TRACK[p])
        if sp:
            return photo_from_shot(sp, PHOTO_TRACK[p], f)
        if PHOTO_TRACK[p] not in SHOTS:
            return None
    if p in CARDS:
        fn = CARDS[p]
        ff = f * w / 256.0
        ff = int(ff) if float(ff).is_integer() else ff
        return fn(ff, 51) if fn is pine_hills_card else fn(ff)
    if p in PHOTOS:
        return PHOTOS[p](f)
    return None


def main():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('--scale', type=int, default=8)
    ap.add_argument('--shots', help='folder of track screenshots')
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    seen = set()
    for p, fn in list(CARDS.items()) + list(PHOTOS.items()):
        if fn in seen:
            continue
        seen.add(fn)
        img = draw(p, 256 if p in CARDS else 128, a.scale, a.shots)
        name = PHOTO_TRACK.get(p, fn.__name__) if find_shot(a.shots, PHOTO_TRACK.get(p, '')) else fn.__name__
        save(os.path.join(a.out, f'{name}.png'), img)
        print(name, img.shape[1], 'x', img.shape[0])


if __name__ == '__main__':
    main()
