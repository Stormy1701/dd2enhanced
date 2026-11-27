"""Controller pictures for the front end's Controller screen.

The game shows a 3D model of a NeGcon / PlayStation pad there (untextured
polygons); the runtime hides it and draws one of these pictures in its place,
fitted into the model's screen box: hd/ui_pad_xbox.png (an Xbox Series pad)
or hd/ui_pad_dualsense.png (a DualSense), whichever the button prompts follow.

Top-down views drawn from vector shapes like the rest of tools/hd_art.py, in
a 136 x 100 texel frame (the model spans about 131 x 101 texels), with the
d-pad and face buttons where the game's labels point (left / right), the
shoulder buttons along the top. No logos.
"""
import math

import numpy as np

from hd_art import Shapes, canvas, emboss, gauss, over, shifted, text_masks

FW, FH = 136, 100


def curve(pts, n=12):
    """Closed Catmull-Rom curve through pts."""
    out = []
    m = len(pts)
    for i in range(m):
        p0, p1, p2, p3 = pts[i - 1], pts[i], pts[(i + 1) % m], pts[(i + 2) % m]
        for k in range(n):
            t = k / n
            t2, t3 = t * t, t * t * t
            out.append(tuple(0.5 * ((2 * p1[j]) + (-p0[j] + p2[j]) * t + (2 * p0[j] - 5 * p1[j] + 4 * p2[j] - p3[j]) * t2 +
                                    (-p0[j] + 3 * p1[j] - 3 * p2[j] + p3[j]) * t3) for j in range(2)))
    return out


def mirrored(right):
    """Right half outline (top centre to bottom centre) -> closed outline."""
    left = [(FW - x, y) for x, y in reversed(right[1:-1])]
    return right + left


def mask_of(f, draw):
    s = Shapes(FW, FH, f)
    draw(s)
    return s.mask()


def plastic(out, m, base, f, top=1.10, bottom=0.78, bevel=1.6, depth=0.32, gloss=0.0):
    """Fill shape m with moulded plastic: lit from the top left, a soft
    rounded edge and an optional glossy highlight band."""
    H, W = m.shape
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    rows = np.where(m.max(1) > 0.01)[0]
    y0, y1 = (rows[0], rows[-1]) if len(rows) else (0, H)
    v = np.clip((yy - y0) / max(1, y1 - y0), 0, 1)
    shade = top + (bottom - top) * v
    rgb = np.asarray(base, np.float32) * shade[..., None]
    if gloss:
        rgb += (gloss * np.exp(-((v - 0.18) / 0.10) ** 2))[..., None]
    rgb = emboss(np.clip(rgb, 0, 1), m, f * bevel, depth)
    # a darker inner edge where the shape curves away
    inner = gauss(m, f * bevel * 1.4)
    rgb *= (0.80 + 0.20 * np.clip(inner * 1.6 - 0.3, 0, 1))[..., None]
    over(out, np.clip(rgb, 0, 1), m)


def drop_shadow(out, m, f, k=2.2, alpha=0.6, blur=1.6):
    d = int(round(k * f))
    over(out, (0, 0, 0), gauss(shifted(m, d, int(d * 0.8)), f * blur) * alpha)


def well(out, f, cx, cy, r, col=(0.03, 0.03, 0.035)):
    m = mask_of(f, lambda s: s.circle(cx, cy, r))
    over(out, col, m)
    # lit lower-right lip of the hole
    lip = mask_of(f, lambda s: s.ring(cx, cy, r - 0.5, r + 0.35))
    H, W = m.shape
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    ang = np.arctan2(yy / f - cy, xx / f - cx)
    over(out, (0.6, 0.6, 0.62), lip * np.clip(np.cos(ang - 0.8), 0, 1) * 0.35)


def stick(out, f, cx, cy, r, cap=(0.16, 0.16, 0.17)):
    """Thumbstick from above: a domed rim with a concave, textured top."""
    H, W = int(FH * f), int(FW * f)
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    dx, dy = xx / f - cx, yy / f - cy
    d = np.hypot(dx, dy) / r
    m = mask_of(f, lambda s: s.circle(cx, cy, r))
    over(out, (0, 0, 0), gauss(shifted(m, int(f * 0.9), int(f * 0.7)), f * 0.8) * 0.7)
    base = np.asarray(cap, np.float32)
    # rim: convex (light top-left), centre: concave (light bottom-right)
    lx, ly = -0.55, -0.65
    nrm = np.clip((dx * lx + dy * ly) / r, -1, 1)
    rim = np.clip((d - 0.68) / 0.32, 0, 1)
    v = np.where(d > 0.68, 1.0 + 0.55 * nrm * np.sin(rim * math.pi), 0.85 - 0.35 * nrm * (d / 0.68))
    rgb = base * v[..., None]
    # grip ring of fine ridges on the rim
    ridges = 0.5 + 0.5 * np.cos(np.arctan2(dy, dx) * 48)
    rgb *= (1 - 0.18 * ridges * (d > 0.72) * (d < 0.97))[..., None]
    # soft highlight on the rim
    rgb += (0.22 * np.exp(-((d - 0.84) / 0.07) ** 2) * np.clip(nrm, 0, 1))[..., None]
    over(out, np.clip(rgb, 0, 1), m)


def round_button(out, f, cx, cy, r, col, gloss=0.30):
    m = mask_of(f, lambda s: s.circle(cx, cy, r))
    over(out, (0, 0, 0), gauss(shifted(m, int(f * 0.7), int(f * 0.55)), f * 0.6) * 0.7)
    H, W = m.shape
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    dx, dy = (xx / f - cx) / r, (yy / f - cy) / r
    rgb = np.asarray(col, np.float32) * (1.15 - 0.35 * np.clip(dy * 0.5 + 0.5, 0, 1))[..., None]
    spec = np.exp(-(((dx + 0.32) / 0.32) ** 2 + ((dy + 0.42) / 0.20) ** 2))
    rgb += (gloss * spec)[..., None]
    rgb = emboss(np.clip(rgb, 0, 1), m, f * 0.6, 0.35)
    over(out, np.clip(rgb, 0, 1), m)
    return m


# ------------------------------------------------------------------ Xbox

XBOX_BODY = [(68, 21.5), (84, 20.5), (100, 18.5), (113, 19), (123, 23.5), (129.5, 32), (132.5, 45), (134, 59),
             (134, 73), (131.5, 85.5), (125.5, 94), (116.5, 97.5), (108, 94.5), (101, 85), (94, 75), (86, 69.5),
             (68, 68.5)]
XBOX_LETTERS = {'Y': ((101.5, 34.2), (0.98, 0.78, 0.10)), 'A': ((101.5, 49.8), (0.40, 0.82, 0.25)),
                'X': ((93.7, 42.0), (0.25, 0.55, 0.98)), 'B': ((109.3, 42.0), (0.94, 0.26, 0.22))}


def xbox_pad(f):
    out = canvas(FH * f, FW * f)
    body = mirrored(XBOX_BODY)

    def shoulders(s, which):
        for sg in (1, -1):
            X = lambda x: x if sg > 0 else FW - x
            if which == 'trigger':
                s.poly(curve([(X(99), 17), (X(102.5), 9.5), (X(110), 7.2), (X(118), 9.5), (X(121), 15), (X(116), 19)], 8))
            else:
                s.poly(curve([(X(90), 21), (X(99), 15.2), (X(112), 14), (X(122), 17), (X(127.5), 23),
                              (X(124), 25), (X(113), 20), (X(100), 20.5)], 8))
    trig = mask_of(f, lambda s: shoulders(s, 'trigger'))
    bump = mask_of(f, lambda s: shoulders(s, 'bumper'))
    bm = mask_of(f, lambda s: s.poly(curve(body)))
    drop_shadow(out, np.maximum(np.maximum(bm, bump), trig), f)
    plastic(out, trig, (0.11, 0.11, 0.12), f, bevel=0.9, gloss=0.10)
    plastic(out, bump, (0.15, 0.155, 0.165), f, bevel=0.8, gloss=0.18)
    plastic(out, bm, (0.17, 0.175, 0.185), f, bevel=2.2, depth=0.30, gloss=0.07)
    # sticks and d-pad
    for cx, cy in ((40.5, 42.0), (84.0, 62.5)):
        well(out, f, cx, cy, 11.2)
        stick(out, f, cx, cy, 9.0)
    well(out, f, 53.0, 62.5, 8.6)
    dp = mask_of(f, lambda s: (s.rect(50.6, 54.5, 55.4, 70.5, radius=1.2), s.rect(45.0, 60.1, 61.0, 64.9, radius=1.2)))
    plastic(out, dp, (0.26, 0.265, 0.28), f, bevel=0.7, depth=0.45, gloss=0.12)
    over(out, (0.12, 0.12, 0.13), mask_of(f, lambda s: s.circle(53.0, 62.5, 1.3)) * 0.8)
    # face buttons: dark glossy caps with coloured letters
    for letter, ((cx, cy), col) in XBOX_LETTERS.items():
        round_button(out, f, cx, cy, 4.1, (0.08, 0.08, 0.09), gloss=0.35)
        m, _ = text_masks(out.shape[1], out.shape[0], f, letter, 'segoeuib.ttf',
                          (cx - 2.2, cy - 2.2, cx + 2.2, cy + 2.2), keep_aspect=True)
        over(out, np.asarray(col) * 0.5, gauss(m, f * 0.35) * 0.6)
        over(out, col, m)
    # guide button: a glossy dark disc in a bright ring (no logo)
    gm = round_button(out, f, 68.0, 30.0, 5.6, (0.10, 0.10, 0.11), gloss=0.25)
    ring = mask_of(f, lambda s: s.ring(68.0, 30.0, 4.4, 5.1))
    over(out, (0.86, 0.88, 0.92), ring * 0.85)
    over(out, (1, 1, 1), gauss(ring, f * 0.5) * 0.25 * gm)
    # view / menu / share
    for cx in (59.0, 77.0):
        round_button(out, f, cx, 43.5, 2.4, (0.08, 0.08, 0.09), gloss=0.2)
    ic = Shapes(FW, FH, f)
    ic.rect(57.6, 42.3, 59.6, 43.9, 0)
    ic.rect(58.3, 43.0, 60.4, 44.6, 0)
    vm = Shapes(FW, FH, f)
    vm.rect(57.6, 42.3, 59.6, 43.9)
    vm.rect(58.3, 43.0, 60.4, 44.6)
    for y in (42.6, 43.5, 44.4):
        vm.line([(76.1, y), (77.9, y)], 0.35)
    over(out, (0.80, 0.80, 0.82), vm.mask() * 0.9)
    over(out, (0.08, 0.08, 0.09), mask_of(f, lambda s: s.rect(58.55, 43.25, 60.15, 44.35)))
    sm = mask_of(f, lambda s: s.rect(66.0, 50.4, 70.0, 53.0, radius=1.3))
    plastic(out, sm, (0.09, 0.09, 0.10), f, bevel=0.4, gloss=0.2)
    over(out, (0.80, 0.80, 0.82), mask_of(f, lambda s: (s.poly([(68, 50.9), (69.0, 51.9), (67.0, 51.9)]),
                                                         s.rect(67.75, 51.8, 68.25, 52.5))) * 0.9)
    return out


# ------------------------------------------------------------------ DualSense

DS_BODY = [(68, 17.5), (88, 17.5), (104, 15.8), (116, 17.5), (125, 22.5), (130.5, 32), (133.5, 46), (135, 61),
           (135, 75), (132.5, 87.5), (126, 95), (117, 97.5), (108.5, 93.5), (101.5, 83.5), (95.5, 74.5),
           (86, 70.5), (68, 70.5)]
DS_PLATE = [(68, 45.5), (88, 45.5), (96.5, 49.5), (100.5, 57), (100, 67), (95, 74.5), (86, 73.5), (68, 73.5)]


def ds_symbol(s, kind, cx, cy, r, lw):
    if kind == 'cross':
        d = r * 0.62
        s.line([(cx - d, cy - d), (cx + d, cy + d)], lw)
        s.line([(cx - d, cy + d), (cx + d, cy - d)], lw)
    elif kind == 'circle':
        s.ring(cx, cy, r * 0.62 - lw / 2, r * 0.62 + lw / 2)
    elif kind == 'square':
        d = r * 0.56
        s.rect(cx - d, cy - d, cx + d, cy + d)
        s.rect(cx - d + lw, cy - d + lw, cx + d - lw, cy + d - lw, 0)
    elif kind == 'triangle':
        d = r * 0.72
        pts = [(cx, cy - d), (cx + d * 0.88, cy + d * 0.55), (cx - d * 0.88, cy + d * 0.55)]
        s.line(pts + [pts[0], pts[1]], lw)


def dualsense_pad(f):
    out = canvas(FH * f, FW * f)
    body = mirrored(DS_BODY)

    def shoulders(s, which):
        for sg in (1, -1):
            X = lambda x: x if sg > 0 else FW - x
            if which == 'trigger':
                s.poly(curve([(X(100), 16.5), (X(103), 8.5), (X(111), 6.5), (X(119), 9), (X(121.5), 15), (X(116), 18)], 8))
            else:
                s.poly(curve([(X(96), 17.5), (X(103), 12.6), (X(114), 12.2), (X(123), 15.8), (X(127.5), 22),
                              (X(124), 23.5), (X(114), 18.5), (X(102), 18.0)], 8))
    trig = mask_of(f, lambda s: shoulders(s, 'trigger'))
    bump = mask_of(f, lambda s: shoulders(s, 'bumper'))
    bm = mask_of(f, lambda s: s.poly(curve(body)))
    drop_shadow(out, np.maximum(np.maximum(bm, bump), trig), f)
    plastic(out, trig, (0.80, 0.80, 0.82), f, bevel=0.9, gloss=0.06)
    plastic(out, bump, (0.86, 0.86, 0.88), f, bevel=0.8, gloss=0.08)
    plastic(out, bm, (0.90, 0.90, 0.915), f, top=1.06, bottom=0.80, bevel=2.4, depth=0.26, gloss=0.04)
    # black centre section with the sticks
    pm = mask_of(f, lambda s: s.poly(curve(mirrored(DS_PLATE))))
    plastic(out, pm, (0.10, 0.10, 0.11), f, bevel=1.2, depth=0.35, gloss=0.05)
    # touchpad with the light bar along its sides
    tp = mask_of(f, lambda s: s.rect(47.0, 18.6, 89.0, 43.2, radius=4.0))
    over(out, (0, 0, 0), gauss(tp, f * 0.5) * 0.25)
    plastic(out, tp, (0.86, 0.86, 0.875), f, top=1.08, bottom=0.92, bevel=0.6, depth=0.22)
    for x in (47.6, 88.4):
        lb = mask_of(f, lambda s: s.line([(x, 22.0), (x - (0.5 if x < 68 else -0.5), 40.5)], 0.7))
        over(out, (0.25, 0.55, 1.0), gauss(lb, f * 1.0) * 0.55)
        over(out, (0.65, 0.85, 1.0), lb)
    # create / options
    for x, sg in ((42.5, -1), (93.5, 1)):
        cm = mask_of(f, lambda s: s.line([(x - sg * 0.4, 21.0), (x + sg * 0.4, 25.2)], 1.8))
        plastic(out, cm, (0.14, 0.14, 0.15), f, bevel=0.3, gloss=0.2)
    # d-pad: four separate arrow buttons
    cx, cy = 32.5, 40.5
    dpad = Shapes(FW, FH, f)
    for ang in (0, 90, 180, 270):
        a = math.radians(ang)
        ca, sa = math.cos(a), math.sin(a)
        P = lambda u, v: (cx + u * ca - v * sa, cy + u * sa + v * ca)
        dpad.poly([P(2.4, 0), P(4.2, -2.4), P(9.6, -2.4), P(9.6, 2.4), P(4.2, 2.4)])
    dm = dpad.mask()
    over(out, (0, 0, 0), gauss(shifted(dm, int(f * 0.6), int(f * 0.5)), f * 0.5) * 0.45)
    plastic(out, dm, (0.80, 0.80, 0.82), f, bevel=0.5, depth=0.45, gloss=0.10)
    # face buttons: dark caps with light grey symbols
    for kind, (bx, by) in {'triangle': (103.5, 32.8), 'cross': (103.5, 48.2), 'square': (95.8, 40.5),
                           'circle': (111.2, 40.5)}.items():
        round_button(out, f, bx, by, 4.0, (0.13, 0.13, 0.145), gloss=0.32)
        sy = Shapes(FW, FH, f)
        ds_symbol(sy, kind, bx, by, 4.0, 0.55)
        over(out, (0.78, 0.80, 0.84), sy.mask())
    # sticks, PS button (plain), mute button
    for sx in (52.0, 84.0):
        well(out, f, sx, 61.5, 10.4)
        stick(out, f, sx, 61.5, 8.6, cap=(0.15, 0.15, 0.16))
    round_button(out, f, 68.0, 62.5, 2.6, (0.16, 0.16, 0.17), gloss=0.3)
    mm = mask_of(f, lambda s: s.rect(65.6, 68.2, 70.4, 70.0, radius=0.9))
    plastic(out, mm, (0.20, 0.20, 0.21), f, bevel=0.3, gloss=0.15)
    over(out, (0.95, 0.45, 0.25), mask_of(f, lambda s: s.circle(68.0, 69.1, 0.45)) * 0.8)
    return out


if __name__ == '__main__':
    import sys
    from hd_art import save
    f = int(sys.argv[2]) if len(sys.argv) > 2 else 8
    save(sys.argv[1] + '/ui_pad_xbox.png', xbox_pad(f))
    save(sys.argv[1] + '/ui_pad_dualsense.png', dualsense_pad(f))
