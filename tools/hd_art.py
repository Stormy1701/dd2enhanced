"""Draw new high-resolution front-end artwork (menu background, buttons,
logos, pad glyphs, loading screen) for the runtime's HD asset loader.

Usage:
    py tools/hd_art.py <hd_dump folder> <output folder> [--scale 8] [--only hash,...]

Unlike tools/hd_redraw.py, which filters and enlarges the original images,
nothing here is resampled from the game's pixels: every asset is drawn from
scratch as vector shapes (supersampled), procedural concrete and shaded
chrome, using fonts that ship with Windows. The dump made with DD2_HDDUMP=1
is only used for
  * which images exist and their sizes (the output covers the same texels),
  * the overall light and colour of the backdrop (a 20x16 average, so the
    vignette and dark top of the wall stay where the game expects them),
  * where the socket of each round button is, and whether it is a dimmed
    variant,
  * the reference palette mean of each image (written to refmean.txt), which
    the runtime uses to follow palette fades.

Copy the output folder to build/bin/hd.
"""
import argparse
import collections
import colorsys
import glob
import math
import os
import re
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont

SS = 4                       # supersampling for vector shapes
FONTS = os.path.join(os.environ.get('WINDIR', r'C:\Windows'), 'Fonts')

# ---------------------------------------------------------------- basics


def load(path):
    return np.asarray(Image.open(path).convert('RGBA'), dtype=np.float32) / 255.0


def save(path, prem):
    """prem: premultiplied float RGBA -> straight-alpha PNG."""
    a = prem[..., 3:4]
    rgb = np.where(a > 1e-4, prem[..., :3] / np.maximum(a, 1e-4), 0)
    out = np.concatenate([rgb, a], -1)
    Image.fromarray(np.clip(out * 255.0 + 0.5, 0, 255).astype(np.uint8), 'RGBA').save(path)


def luma(rgb):
    return rgb[..., 0] * 0.299 + rgb[..., 1] * 0.587 + rgb[..., 2] * 0.114


def smooth(t):
    t = np.clip(t, 0, 1)
    return t * t * (3 - 2 * t)


def box_blur(a, r):
    if r <= 0:
        return a
    p = np.pad(a.astype(np.float64), ((r, r), (r, r)) + ((0, 0),) * (a.ndim - 2), mode='edge')
    c = np.cumsum(np.cumsum(p, 0), 1)
    c = np.pad(c, ((1, 0), (1, 0)) + ((0, 0),) * (a.ndim - 2))
    n = 2 * r + 1
    h, w = a.shape[:2]
    return ((c[n:n + h, n:n + w] - c[:h, n:n + w] - c[n:n + h, :w] + c[:h, :w]) / (n * n)).astype(np.float32)


def gauss(a, sigma):
    r = max(1, int(round(sigma * 1.2)))
    for _ in range(3):
        a = box_blur(a, r)
    return a


def grad(m):
    gy = np.zeros_like(m)
    gx = np.zeros_like(m)
    gy[1:-1] = (m[2:] - m[:-2]) * 0.5
    gx[:, 1:-1] = (m[:, 2:] - m[:, :-2]) * 0.5
    return gx, gy


def shifted(a, dy, dx):
    out = np.zeros_like(a)
    h, w = a.shape[:2]
    ys, yd = (slice(0, h - dy), slice(dy, h)) if dy >= 0 else (slice(-dy, h), slice(0, h + dy))
    xs, xd = (slice(0, w - dx), slice(dx, w)) if dx >= 0 else (slice(-dx, w), slice(0, w + dx))
    out[yd, xd] = a[ys, xs]
    return out


def canvas(h, w):
    return np.zeros((h, w, 4), np.float32)


def over(dst, rgb, a):
    """Composite colour rgb (3-vector or HxWx3) with coverage a (HxW) over a
    premultiplied canvas."""
    a = np.clip(a, 0, 1)[..., None]
    dst[..., :3] = np.asarray(rgb, np.float32) * a + dst[..., :3] * (1 - a)
    dst[..., 3:4] = a + dst[..., 3:4] * (1 - a)


def over_img(dst, src, x=0, y=0):
    """Premultiplied src over dst at integer offset (clipped)."""
    h, w = src.shape[:2]
    H, W = dst.shape[:2]
    x0, y0, x1, y1 = max(0, x), max(0, y), min(W, x + w), min(H, y + h)
    if x1 <= x0 or y1 <= y0:
        return
    s = src[y0 - y:y1 - y, x0 - x:x1 - x]
    d = dst[y0:y1, x0:x1]
    d[:] = s + d * (1 - s[..., 3:4])


class Shapes:
    """Supersampled vector drawing into an output-resolution coverage mask.
    Coordinates are in native texels (the game's), f output px per texel."""

    def __init__(self, w, h, f):
        self.f = f
        self.W, self.H = int(round(w * f)), int(round(h * f))
        self.im = Image.new('L', (self.W * SS, self.H * SS), 0)
        self.d = ImageDraw.Draw(self.im)
        self.k = f * SS

    def P(self, pts):
        return [(x * self.k, y * self.k) for x, y in pts]

    def poly(self, pts, fill=255):
        self.d.polygon(self.P(pts), fill=fill)

    def circle(self, cx, cy, r, fill=255):
        k = self.k
        self.d.ellipse([(cx - r) * k, (cy - r) * k, (cx + r) * k, (cy + r) * k], fill=fill)

    def ellipse(self, x0, y0, x1, y1, fill=255):
        k = self.k
        self.d.ellipse([x0 * k, y0 * k, x1 * k, y1 * k], fill=fill)

    def ring(self, cx, cy, r0, r1, fill=255):
        self.circle(cx, cy, r1, fill)
        self.circle(cx, cy, r0, 0 if fill else 255)

    def rect(self, x0, y0, x1, y1, fill=255, radius=0):
        k = self.k
        if radius > 0:
            self.d.rounded_rectangle([x0 * k, y0 * k, x1 * k, y1 * k], radius=radius * k, fill=fill)
        else:
            self.d.rectangle([x0 * k, y0 * k, x1 * k, y1 * k], fill=fill)

    def line(self, pts, width, fill=255, round_caps=True):
        k = self.k
        P = self.P(pts)
        self.d.line(P, fill=fill, width=max(1, int(round(width * k))), joint='curve')
        if round_caps:
            r = width * k / 2
            for x, y in (P[0], P[-1]):
                self.d.ellipse([x - r, y - r, x + r, y + r], fill=fill)

    def arc(self, cx, cy, r, a0, a1, width, fill=255):
        n = max(8, int(abs(a1 - a0) / 4))
        pts = [(cx + r * math.cos(math.radians(a0 + (a1 - a0) * i / n)),
                cy + r * math.sin(math.radians(a0 + (a1 - a0) * i / n))) for i in range(n + 1)]
        self.line(pts, width, fill)

    def mask(self):
        return np.asarray(self.im.resize((self.W, self.H), Image.BOX), np.float32) / 255.0


# ----------------------------------------------------------------- text


def font(name, size, variation=None):
    ft = ImageFont.truetype(os.path.join(FONTS, name), size)
    if variation:
        try:
            ft.set_variation_by_name(variation)
        except Exception:
            pass
    return ft


def text_masks(W, H, f, text, fname, box, shear=0.0, stroke=0.0, variation=None, keep_aspect=False):
    """Coverage masks (fill, stroked) at output size W x H of `text` whose ink
    fills `box` (native x0,y0,x1,y1; including the italic lean). stroke: outline
    width in texels."""
    k = f * SS
    x0, y0, x1, y1 = box
    bh, bw = (y1 - y0) * k, (x1 - x0) * k
    probe = font(fname, 400, variation)
    l, t, r, b = ImageDraw.Draw(Image.new('L', (1, 1))).textbbox((0, 0), text, font=probe)
    size = max(4, int(400 * bh / (b - t)))
    ft = font(fname, size, variation)
    st = int(round(stroke * k))
    l, t, r, b = ImageDraw.Draw(Image.new('L', (1, 1))).textbbox((0, 0), text, font=ft)
    pad = st + 8
    iw, ih = r - l + 2 * pad, b - t + 2 * pad
    outs = []
    for sw in (0, st):
        im = Image.new('L', (iw, ih), 0)
        ImageDraw.Draw(im).text((pad - l, pad - t), text, font=ft, fill=255,
                                stroke_width=sw, stroke_fill=255)
        outs.append(im)
    ink_h = b - t
    target_w = bw - ink_h * shear
    sx = 1.0 if keep_aspect else target_w / (r - l)
    nw = max(1, int(round(iw * sx)))
    res = []
    for im in outs:
        im = im.resize((nw, ih), Image.LANCZOS)
        if shear:
            ext = int(math.ceil(ih * shear))
            im = im.transform((nw + ext, ih), Image.AFFINE, (1, shear, -shear * ih, 0, 1, 0), Image.BICUBIC)
        # place: ink top-left at (x0, y0) in ss px; pad scaled in x by sx
        px = x0 * k - pad * sx - (pad * shear if shear else 0) + (pad * shear if shear else 0)
        py = y0 * k - pad
        if keep_aspect:   # centre in the box
            px += (bw - (r - l) - ink_h * shear) / 2
        res.append(place(im, px, py, W, H))
    return res


def place(im, px, py, W, H):
    """L image at supersampled position (px, py) -> coverage at output size."""
    ox, oy = int(math.floor(px / SS)), int(math.floor(py / SS))
    fx, fy = int(round(px - ox * SS)), int(round(py - oy * SS))
    tw = (im.width + fx + SS - 1) // SS * SS
    th = (im.height + fy + SS - 1) // SS * SS
    tmp = Image.new('L', (tw, th), 0)
    tmp.paste(im, (fx, fy))
    small = np.asarray(tmp.resize((tw // SS, th // SS), Image.BOX), np.float32) / 255.0
    out = np.zeros((H, W), np.float32)
    h, w = small.shape
    x0, y0, x1, y1 = max(0, ox), max(0, oy), min(W, ox + w), min(H, oy + h)
    if x1 > x0 and y1 > y0:
        out[y0:y1, x0:x1] = small[y0 - oy:y1 - oy, x0 - ox:x1 - ox]
    return out


# ----------------------------------------------------------------- noise


def value_noise(h, w, cy, cx, rng):
    """Smooth noise with features cy x cx output pixels (anisotropic)."""
    cy, cx = max(1, int(cy)), max(1, int(cx))
    gh, gw = h // cy + 3, w // cx + 3
    g = rng.standard_normal((gh, gw)).astype(np.float32)
    big = np.asarray(Image.fromarray(g, 'F').resize((gw * cx, gh * cy), Image.BICUBIC))
    oy, ox = rng.integers(0, cy), rng.integers(0, cx)
    return big[oy:oy + h, ox:ox + w]


def fbm(h, w, cell, octaves, rng, gain=0.55, aspect=1.0):
    n = np.zeros((h, w), np.float32)
    amp, tot = 1.0, 0.0
    c = cell
    for _ in range(octaves):
        n += amp * value_noise(h, w, c * aspect, c, rng)
        tot += amp
        amp *= gain
        c = max(1, c / 2)
    n /= tot
    return n / (n.std() + 1e-6)


def concrete(W, H, f, tone, seed, cracks=True, stains=1.0):
    """Weathered concrete wall at W x H output px. tone: HxWx3 base colour."""
    rng = np.random.default_rng(seed)
    big = fbm(H, W, f * 28, 4, rng)                       # cloudy variation
    mid = fbm(H, W, f * 5, 4, rng)                        # mottling
    fine = fbm(H, W, max(2, f * 0.7), 3, rng, gain=0.7)  # aggregate grain
    streak = fbm(H, W, f * 3, 3, rng, aspect=14.0)        # rain streaks running down
    L = 1.0 + 0.07 * big + 0.06 * mid + 0.045 * fine
    st = smooth((big * 0.6 + mid * 0.4 - 0.9) / 1.1) * stains   # grime patches
    sk = smooth((streak - 0.8) / 1.4) * smooth((big + 0.6) / 1.5) * stains
    L -= 0.18 * st + 0.10 * sk
    rgb = tone * L[..., None]
    grime = np.array([0.30, 0.22, 0.14], np.float32)
    rgb = rgb * (1 - 0.35 * st[..., None]) + grime * (0.35 * st[..., None]) * luma(tone)[..., None] * 1.6
    # pits: small dark pores with a lit lower lip
    n = int(W * H / (f * f * 40))
    sh = Shapes(W / f, H / f, f)
    lit = Shapes(W / f, H / f, f)
    xs, ys = rng.random(n) * W / f, rng.random(n) * H / f
    rs = 0.06 + rng.random(n) ** 4 * 0.45
    for x, y, r in zip(xs, ys, rs):
        sh.circle(x, y, r)
        lit.circle(x + r * 0.35, y + r * 0.45, r * 0.9)
    pit = sh.mask()
    lip = np.clip(lit.mask() - pit, 0, 1)
    rgb *= (1 - 0.30 * pit)[..., None]
    rgb += (0.10 * lip)[..., None] * luma(tone)[..., None]
    if cracks:
        cr = Shapes(W / f, H / f, f)
        crl = Shapes(W / f, H / f, f)
        for _ in range(int(W * H / (f * f * 2500)) + 2):
            x, y = rng.random() * W / f, rng.random() * H / f
            ang = rng.random() * math.tau
            pts = [(x, y)]
            for _ in range(rng.integers(12, 45)):
                ang += rng.normal(0, 0.45)
                x += math.cos(ang) * 1.6
                y += math.sin(ang) * 1.6
                pts.append((x, y))
            w = 0.12 + rng.random() * 0.12
            cr.line(pts, w)
            crl.line([(px + 0.18, py + 0.22) for px, py in pts], w * 0.8)
        c = cr.mask()
        rgb *= (1 - 0.5 * c)[..., None]
        rgb += (0.06 * np.clip(crl.mask() - c, 0, 1))[..., None]
    return np.clip(rgb, 0, 1)


def tone_from(img, f, cells=(16, 20)):
    """Very low-frequency colour of an image (the light and tint of the wall),
    at output size."""
    h, w = img.shape[:2]
    rgb = img[..., :3]
    small = np.asarray(Image.fromarray((rgb * 255).astype(np.uint8)).resize((cells[1], cells[0]), Image.BOX),
                       np.float32) / 255
    out = np.empty((int(h * f), int(w * f), 3), np.float32)
    for c in range(3):
        out[..., c] = np.asarray(Image.fromarray(small[..., c], 'F').resize((out.shape[1], out.shape[0]),
                                                                           Image.BICUBIC))
    return np.clip(gauss(out, f * 4), 0, 1)


# ------------------------------------------------------------ chrome buttons

LIGHT = np.array([-0.5, -0.62, 0.6], np.float32)
LIGHT /= np.linalg.norm(LIGHT)


def sphere(W, H, cx, cy, R):
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    x = (xx + 0.5 - cx) / R
    y = (yy + 0.5 - cy) / R
    r2 = x * x + y * y
    z = np.sqrt(np.clip(1 - r2, 0, 1))
    cov = np.clip((1 - np.sqrt(r2)) * R + 0.5, 0, 1)
    return x, y, z, r2, cov


def chrome(x, y, z):
    """Polished dark steel reflecting a dim room with one soft key light."""
    Rx, Ry, Rz = 2 * z * x, 2 * z * y, 2 * z * z - 1
    rl = Rx * LIGHT[0] + Ry * LIGHT[1] + Rz * LIGHT[2]
    spec = np.exp((rl - 1) * 22) * 0.8
    broad = np.exp((rl - 1) * 3.5)
    back = np.clip(-Rz, 0, 1)
    lower = np.clip(Ry * 0.5 + 0.6, 0, 1)
    v = 0.15 + 0.10 * np.clip(-Ry, 0, 1) + 0.34 * broad
    warm = 0.80 * back ** 1.4 * lower
    rgb = np.stack([v + warm * 0.95, v + warm * 0.86, v + warm * 0.74], -1)
    rgb += (1.05 * spec)[..., None] * np.array([1.0, 0.98, 0.94], np.float32)
    # horizon line of the reflected room, a classic chrome cue
    hz = np.exp(-((Ry - 0.05) / 0.05) ** 2) * np.clip(Rz + 0.4, 0, 1)
    rgb += (0.10 * hz)[..., None]
    return rgb


def engrave(rgb, m, f, depth=0.6, base=0.06, env=None):
    """Recess shape m into a shaded surface: matte dark floor, a lit lower-right
    wall and a shadowed upper-left wall."""
    mb = gauss(m, f * 0.35)
    gx, gy = grad(mb)
    k = 1.0 / (np.abs(gx) + np.abs(gy) + 1e-6).max()
    d = -(gx * LIGHT[0] + gy * LIGHT[1]) * k * 2.2     # >0: wall facing the light
    floor = base + (0.10 * luma(env) if env is not None else 0)
    out = rgb * (1 - m[..., None]) + floor[..., None] * m[..., None] if np.ndim(floor) else \
        rgb * (1 - m[..., None]) + floor * m[..., None]
    wall_lit = np.clip(d, 0, 1) * m
    wall_dark = np.clip(-d, 0, 1)
    out = out + (depth * 0.9 * wall_lit)[..., None]
    out = out * (1 - 0.6 * depth * wall_dark)[..., None]
    return np.clip(out, 0, 1)


def emboss(rgb, m, f, depth=0.5):
    """Raised edges of shape m: lit upper-left, dark lower-right."""
    mb = gauss(m, f * 0.3)
    gx, gy = grad(mb)
    k = 1.0 / ((np.abs(gx) + np.abs(gy)).max() + 1e-6)
    d = (gx * LIGHT[0] + gy * LIGHT[1]) * k * -2.0
    out = rgb + (depth * np.clip(-d, 0, 1) * m)[..., None]
    out = out * (1 - depth * 0.8 * np.clip(d, 0, 1) * m)[..., None]
    return np.clip(out, 0, 1)


# Icons: drawn in a frame where the dome is the unit circle centred at 0.

def icon_shapes(kind, s, cx, cy, R):
    """Draw icon `kind` into Shapes s (native coords, dome centre cx,cy radius
    R texels). Returns an optional second Shapes of light paint."""
    T = lambda x, y: (cx + x * R, cy + y * R)
    TT = lambda pts: [T(x, y) for x, y in pts]
    paint = None
    if kind == 'trophy':
        s.poly(TT([(-0.40, -0.52), (0.40, -0.52), (0.36, -0.22), (0.22, 0.02), (0.08, 0.10), (-0.08, 0.10),
                   (-0.22, 0.02), (-0.36, -0.22)]))
        for sg in (-1, 1):
            s.arc(*T(sg * 0.40, -0.30), 0.16 * R, -90 if sg > 0 else 90, 90 if sg > 0 else 270, 0.07 * R)
        s.poly(TT([(-0.07, 0.08), (0.07, 0.08), (0.06, 0.32), (-0.06, 0.32)]))
        s.poly(TT([(-0.30, 0.32), (0.30, 0.32), (0.34, 0.46), (-0.34, 0.46)]))
    elif kind == 'steering':
        s.ring(*T(0, 0), 0.46 * R, 0.60 * R)
        s.circle(*T(0, 0.04), 0.17 * R)
        s.poly(TT([(-0.5, -0.06), (-0.12, -0.04), (-0.10, 0.14), (-0.5, 0.12)]))
        s.poly(TT([(0.5, -0.06), (0.12, -0.04), (0.10, 0.14), (0.5, 0.12)]))
        s.poly(TT([(-0.10, 0.10), (0.10, 0.10), (0.14, 0.52), (-0.14, 0.52)]))
    elif kind == 'wheel':
        s.ring(*T(0, 0), 0.42 * R, 0.62 * R)
        s.ring(*T(0, 0), 0.30 * R, 0.36 * R)
        pts = []
        for i in range(10):
            a = math.radians(-90 + i * 36)
            r = 0.30 if i % 2 == 0 else 0.13
            pts.append((math.cos(a) * r, math.sin(a) * r))
        s.poly(TT(pts))
        s.circle(*T(0, 0), 0.06 * R, 0)
        for i in range(5):   # wheel nuts
            a = math.radians(-54 + i * 72)
            s.circle(*T(math.cos(a) * 0.22, math.sin(a) * 0.22), 0.025 * R, 0)
    elif kind == 'car':
        body = [(-0.78, 0.14), (-0.76, 0.00), (-0.64, -0.06), (-0.36, -0.10), (-0.18, -0.30), (0.20, -0.30),
                (0.40, -0.10), (0.70, -0.06), (0.80, 0.02), (0.80, 0.16), (-0.78, 0.18)]
        s.poly(TT(body))
        s.poly(TT([(-0.13, -0.24), (0.00, -0.24), (0.00, -0.11), (-0.28, -0.11)]), 0)
        s.poly(TT([(0.05, -0.24), (0.17, -0.24), (0.31, -0.11), (0.05, -0.11)]), 0)
        for wx in (-0.46, 0.50):
            s.circle(*T(wx, 0.18), 0.21 * R, 0)
            s.circle(*T(wx, 0.18), 0.16 * R)
            s.circle(*T(wx, 0.18), 0.06 * R, 0)
    elif kind == 'track':
        pts = [(-0.55, -0.30), (0.45, -0.48), (0.60, -0.40), (0.30, 0.42), (-0.50, 0.42), (-0.62, 0.30)]
        s.line(TT(pts + [pts[0], pts[1]]), 0.13 * R)
    elif kind in ('memcard', 'memsave'):
        # memsave: a smaller card raised above an arrow pointing up into it
        k_, oy = (0.78, -0.14) if kind == 'memsave' else (1.0, 0.0)
        C = lambda x, y: T(x * k_, y * k_ + oy)
        CC = lambda pts: [C(x, y) for x, y in pts]
        s.rect(*C(-0.34, -0.50), *C(0.34, 0.50), radius=0.07 * R * k_)
        s.poly(CC([(0.34, -0.50), (0.34, -0.32), (0.16, -0.50)]), 0)
        s.poly(CC([(-0.08, -0.34), (0.00, -0.44), (0.08, -0.34)]), 0)
        s.rect(*C(-0.04, -0.36), *C(0.04, -0.24), 0)
        for i in range(6):
            x = -0.25 + i * 0.1
            s.rect(*C(x, 0.36), *C(x + 0.05, 0.46), 0)
        if kind == 'memsave':
            s.poly(TT([(-0.22, 0.62), (0.0, 0.36), (0.22, 0.62)]))
    elif kind == 'people':
        for ox, sc_ in ((-0.30, 0.95), (0.28, 1.0)):
            s.circle(*T(ox, -0.20), 0.18 * R * sc_)
            s.ellipse(*T(ox - 0.30 * sc_, 0.02), *T(ox + 0.30 * sc_, 0.62), 255)
        s.rect(*T(-0.8, 0.40), *T(0.8, 0.8), 0)
    elif kind == 'stopwatch':
        c = (0, 0.08)
        s.ring(*T(*c), 0.38 * R, 0.50 * R)
        s.rect(*T(-0.08, -0.62), *T(0.08, -0.46))
        s.rect(*T(-0.16, -0.68), *T(0.16, -0.60), radius=0.02 * R)
        s.line(TT([(0.33, -0.36), (0.44, -0.47)]), 0.09 * R)
        for i in range(12):
            a = math.radians(i * 30)
            r0 = 0.28 if i % 3 == 0 else 0.31
            s.line(TT([(c[0] + math.cos(a) * r0, c[1] + math.sin(a) * r0),
                       (c[0] + math.cos(a) * 0.35, c[1] + math.sin(a) * 0.35)]), 0.035 * R)
        s.line(TT([c, (0.15, -0.14)]), 0.05 * R)
        s.circle(*T(*c), 0.05 * R)
    elif kind == 'ff':
        s.poly(TT([(-0.58, -0.17), (-0.32, 0.0), (-0.58, 0.17)]))
        s.poly(TT([(-0.30, -0.22), (0.02, 0.0), (-0.30, 0.22)]))
        s.poly(TT([(0.06, -0.36), (0.60, 0.0), (0.06, 0.36)]))
    elif kind == 'burst':
        rng = np.random.default_rng(5)
        pts = []
        n = 11
        for i in range(2 * n):
            a = math.radians(-90 + i * 180 / n + rng.normal(0, 4))
            r = (0.60 + rng.normal(0, 0.05)) if i % 2 == 0 else (0.27 + rng.normal(0, 0.03))
            pts.append((math.cos(a) * r, math.sin(a) * r))
        s.poly(TT(pts))
    elif kind == 'tree':   # Race Type: Practice (a lone broadleaf tree)
        for x, y, r in ((0.0, -0.30, 0.26), (-0.24, -0.14, 0.20), (0.25, -0.12, 0.21), (-0.10, 0.00, 0.20),
                        (0.14, 0.02, 0.19), (-0.30, -0.36, 0.13), (0.30, -0.36, 0.14), (0.02, -0.52, 0.15)):
            s.circle(*T(x, y), r * R)
        s.poly(TT([(-0.06, 0.10), (0.06, 0.10), (0.10, 0.50), (-0.10, 0.50)]))
        s.poly(TT([(-0.04, 0.12), (-0.20, 0.00), (-0.17, -0.03), (-0.02, 0.06)]))
        s.poly(TT([(0.04, 0.16), (0.20, 0.04), (0.17, 0.01), (0.02, 0.10)]))
        s.rect(*T(-0.42, 0.48), *T(0.42, 0.56), radius=0.03 * R)
    elif kind == 'dd':
        for ox, oy in ((-0.16, -0.10), (0.14, 0.12)):
            # italic D: outer and inner contours
            def D(x0, y0, w, h, sl=0.18):
                pts = []
                for i in range(19):
                    a = math.radians(-90 + i * 10)
                    pts.append((x0 + w * 0.45 + math.cos(a) * w * 0.55, y0 + h / 2 + math.sin(a) * h / 2))
                pts += [(x0, y0 + h), (x0, y0)]
                return [(x - (y - (y0 + h / 2)) * sl, y) for x, y in pts]
            s.poly(TT(D(ox - 0.34, oy - 0.42, 0.66, 0.76)), 0)
            s.poly(TT(D(ox - 0.30, oy - 0.38, 0.60, 0.68)))
            s.poly(TT(D(ox - 0.16, oy - 0.22, 0.36, 0.36)), 0)
    elif kind == 'wrench':
        a = math.radians(-45)
        ux, uy = math.cos(a), math.sin(a)
        nx, ny = -uy, ux
        p0, p1 = (-0.40, 0.40), (0.30, -0.30)
        w = 0.08
        s.poly(TT([(p0[0] + nx * w, p0[1] + ny * w), (p1[0] + nx * w, p1[1] + ny * w),
                   (p1[0] - nx * w, p1[1] - ny * w), (p0[0] - nx * w, p0[1] - ny * w)]))
        s.circle(*T(0.36, -0.36), 0.20 * R)
        s.poly(TT([(0.36, -0.36), (0.36 + ux * 0.4 + nx * 0.09, -0.36 + uy * 0.4 + ny * 0.09),
                   (0.36 + ux * 0.4 - nx * 0.09, -0.36 + uy * 0.4 - ny * 0.09)]), 0)
        s.circle(*T(0.36 + ux * 0.02, -0.36 + uy * 0.02), 0.085 * R, 0)
        s.circle(*T(-0.42, 0.42), 0.17 * R)
        s.circle(*T(-0.42, 0.42), 0.08 * R, 0)
    elif kind == 'flag':
        s.line(TT([(-0.52, -0.52), (-0.30, 0.62)]), 0.07 * R)
        paint = Shapes(s.W / s.f, s.H / s.f, s.f)
        nx_, ny_ = 6, 4

        def fp(u, v):
            x = -0.46 + u * 0.98
            y = -0.50 + v * 0.62 + math.sin(u * 4.2 + 0.4) * 0.07 + u * 0.10
            return x - v * 0.08, y
        for i in range(nx_):
            for j in range(ny_):
                q = [fp(i / nx_, j / ny_), fp((i + 1) / nx_, j / ny_), fp((i + 1) / nx_, (j + 1) / ny_),
                     fp(i / nx_, (j + 1) / ny_)]
                (s if (i + j) % 2 == 0 else paint).poly(TT(q))
    elif kind == 'podium':   # winners' podium: 3 | 1 | 2, numbers cut out of the blocks
        bot = 0.40
        blocks = (('3', -0.60, -0.20, 0.06), ('1', -0.20, 0.20, -0.30), ('2', 0.20, 0.60, -0.08))
        for _, x0, x1, top in blocks:
            s.rect(*T(x0, top), *T(x1, bot))
        ft = font('arialbd.ttf', max(8, int(0.30 * R * s.k)))
        for num, x0, x1, top in blocks:
            px, py = T((x0 + x1) / 2, top + min(0.20, (bot - top) / 2))
            s.d.text((px * s.k, py * s.k), num, font=ft, fill=0, anchor='mm')
    elif kind == 'list':
        s.rect(*T(-0.36, -0.50), *T(0.36, 0.50), radius=0.05 * R)
        for j in range(7):
            y = -0.38 + j * 0.12
            for i, (a, b) in enumerate(((-0.27, -0.12), (-0.07, 0.27))):
                s.rect(*T(a, y), *T(b, y + 0.06), 0)
    elif kind == 'play':
        s.poly(TT([(-0.22, -0.36), (0.40, 0.0), (-0.22, 0.36)]))
    elif kind == 'left':
        s.poly(TT([(0.24, -0.36), (-0.38, 0.0), (0.24, 0.36)]))
    elif kind == 'stop':
        s.rect(*T(-0.28, -0.28), *T(0.28, 0.28), radius=0.03 * R)
    elif kind in ('prev', 'next'):
        sg = -1 if kind == 'prev' else 1
        X = lambda x: sg * x
        s.poly(TT([(X(-0.42), -0.30), (X(-0.02), 0.0), (X(-0.42), 0.30)]))
        s.poly(TT([(X(-0.04), -0.30), (X(0.34), 0.0), (X(-0.04), 0.30)]))
        a, b = sorted((X(0.34), X(0.44)))
        s.rect(*T(a, -0.30), *T(b, 0.30))
    elif kind in ('joypad', 'padsave'):
        oy = 0.10 if kind == 'padsave' else 0.0
        s.rect(*T(-0.50, -0.20 + oy), *T(0.50, 0.12 + oy), radius=0.14 * R)
        for sg in (-1, 1):
            s.poly(TT([(sg * 0.50, -0.10 + oy), (sg * 0.62, 0.30 + oy), (sg * 0.50, 0.42 + oy),
                       (sg * 0.30, 0.40 + oy), (sg * 0.20, 0.10 + oy)]))
        s.rect(*T(-0.40, -0.07 + oy), *T(-0.18, -0.01 + oy), 0)     # d-pad
        s.rect(*T(-0.32, -0.15 + oy), *T(-0.26, 0.07 + oy), 0)
        for dx, dy in ((0.29, -0.13), (0.29, 0.03), (0.21, -0.05), (0.37, -0.05)):
            s.circle(*T(dx, dy + oy), 0.04 * R, 0)
        s.rect(*T(-0.10, -0.06 + oy), *T(-0.03, -0.03 + oy), 0)
        s.rect(*T(0.03, -0.06 + oy), *T(0.10, -0.03 + oy), 0)
        if kind == 'padsave':   # a memory card above the pad
            s.rect(*T(-0.16, -0.58), *T(0.16, -0.18), radius=0.03 * R)
            s.poly(TT([(0.16, -0.58), (0.16, -0.48), (0.06, -0.58)]), 0)
            for i in range(4):
                x = -0.11 + i * 0.06
                s.rect(*T(x, -0.27), *T(x + 0.03, -0.21), 0)
    elif kind == 'music':   # two beamed eighth notes
        for x in (-0.26, 0.22):
            s.ellipse(*T(x - 0.17, 0.22), *T(x + 0.13, 0.42))
            s.rect(*T(x + 0.05, -0.38), *T(x + 0.12, 0.34))
        s.poly(TT([(-0.21, -0.38), (0.34, -0.50), (0.34, -0.36), (-0.21, -0.24)]))
    elif kind == 'analogpad':   # a dual-stick pad: grips, d-pad, two sticks, face buttons
        s.rect(*T(-0.52, -0.24), *T(0.52, 0.10), radius=0.14 * R)
        for sg in (-1, 1):
            s.poly(TT([(sg * 0.52, -0.14), (sg * 0.64, 0.28), (sg * 0.52, 0.42), (sg * 0.32, 0.40), (sg * 0.20, 0.08)]))
        s.rect(*T(-0.42, -0.12), *T(-0.22, -0.06), 0)
        s.rect(*T(-0.35, -0.19), *T(-0.29, 0.01), 0)
        for dx, dy in ((0.31, -0.18), (0.31, -0.02), (0.23, -0.10), (0.39, -0.10)):
            s.circle(*T(dx, dy), 0.035 * R, 0)
        for sx_ in (-0.17, 0.17):
            s.circle(*T(sx_, 0.08), 0.10 * R, 0)
            s.circle(*T(sx_, 0.08), 0.06 * R)
    elif kind == 'negcon':   # the twist pad: two halves joined by a swivel
        for sg in (-1, 1):
            X = lambda x: sg * x
            s.poly(TT([(X(0.12), -0.26), (X(0.52), -0.24), (X(0.62), -0.04), (X(0.56), 0.36), (X(0.40), 0.40),
                       (X(0.28), 0.10), (X(0.12), 0.08)]))
        s.rect(*T(-0.10, -0.30), *T(0.10, 0.14), radius=0.06 * R)
        s.rect(*T(-0.44, -0.12), *T(-0.24, -0.06), 0)
        s.rect(*T(-0.37, -0.19), *T(-0.31, 0.01), 0)
        for dx, dy in ((0.30, -0.16), (0.40, -0.06), (0.32, 0.02), (0.22, -0.08)):
            s.circle(*T(dx, dy), 0.04 * R, 0)
    elif kind == 'curve':   # steering curve: an arc rising to an arrow head, fading dashes
        pts = [(-0.38 + 0.72 * t, 0.30 - 0.55 * math.sin(t * math.pi / 2) ** 1.4) for t in np.linspace(0, 0.75, 12)]
        s.line(TT(pts), 0.14 * R)
        s.poly(TT([(0.12, -0.38), (0.42, -0.24), (0.14, -0.06)]))
        for i in range(3):   # dashes trailing off to the right
            x = 0.24 + i * 0.12
            s.rect(*T(x, 0.02 + i * 0.07), *T(x + 0.06, 0.10 + i * 0.07))
    elif kind == 'arrowlist':   # an arrow pointing into a column of lines
        s.rect(*T(-0.48, -0.06), *T(-0.10, 0.06))
        s.poly(TT([(-0.12, -0.20), (0.10, 0.0), (-0.12, 0.20)]))
        for j in range(5):
            y = -0.30 + j * 0.15
            w_ = 0.16 if j in (0, 4) else 0.24
            s.rect(*T(0.18, y - 0.035), *T(0.18 + w_, y + 0.035))
    elif kind in ('film', 'filmsave'):   # a strip of film; filmsave: a memory card behind it
        if kind == 'filmsave':
            s.rect(*T(-0.50, -0.58), *T(0.06, 0.10), radius=0.05 * R)
            s.poly(TT([(0.06, -0.58), (0.06, -0.42), (-0.10, -0.58)]), 0)
            s.poly(TT([(-0.30, -0.36), (-0.22, -0.46), (-0.14, -0.36)]), 0)
            s.rect(*T(-0.25, -0.38), *T(-0.19, -0.24), 0)
            ox, oy, k_ = 0.16, 0.16, 0.74
        else:
            ox, oy, k_ = 0.0, 0.0, 1.0
        F = lambda x, y: T(ox + x * k_, oy + y * k_)
        if kind == 'filmsave':   # a gap between the card and the film
            s.rect(*F(-0.38, -0.54), *F(0.38, 0.54), 0)
        s.rect(*F(-0.34, -0.50), *F(0.34, 0.50), radius=0.03 * R)
        for j in range(7):   # sprocket holes down both edges
            y = -0.42 + j * 0.14
            for x in (-0.29, 0.23):
                s.rect(*F(x, y), *F(x + 0.06, y + 0.07), 0)
        for y0, y1 in ((-0.42, -0.03), (0.03, 0.42)):   # two frames
            s.rect(*F(-0.17, y0), *F(0.17, y1), 0)
    elif kind == 'speaker':
        s.rect(*T(-0.46, -0.14), *T(-0.26, 0.14))
        s.poly(TT([(-0.27, -0.14), (-0.02, -0.38), (-0.02, 0.38), (-0.27, 0.14)]))
        for r_ in (0.16, 0.30, 0.44):
            s.arc(*T(0.0, 0.0), r_ * R, -50, 50, 0.07 * R)
    elif kind == 'head':
        prof = [(0.06, -0.56), (0.24, -0.50), (0.34, -0.36), (0.36, -0.22), (0.44, -0.10), (0.36, -0.06),
                (0.38, 0.06), (0.32, 0.12), (0.30, 0.22), (0.16, 0.24), (0.12, 0.38), (0.36, 0.50), (0.50, 0.62),
                (-0.50, 0.62), (-0.40, 0.42), (-0.24, 0.34), (-0.26, 0.16), (-0.36, -0.04), (-0.34, -0.32),
                (-0.18, -0.52)]
        s.poly(TT(prof))
    elif kind == 'trash':
        s.poly(TT([(-0.30, -0.26), (0.30, -0.26), (0.24, 0.48), (-0.24, 0.48)]))
        s.rect(*T(-0.38, -0.40), *T(0.38, -0.30), radius=0.02 * R)
        s.rect(*T(-0.10, -0.50), *T(0.10, -0.40), radius=0.02 * R)
        for x in (-0.14, 0.0, 0.14):
            s.rect(*T(x - 0.03, -0.16), *T(x + 0.03, 0.38), 0)
    elif kind == 'corners':
        L, w_ = 0.18, 0.07 * R
        for sx_ in (-1, 1):
            for sy_ in (-1, 1):
                x, y = sx_ * 0.38, sy_ * 0.34
                s.line(TT([(x - sx_ * L, y), (x, y), (x, y - sy_ * L)]), w_, round_caps=False)
        s.line(TT([(-0.06, 0), (0.06, 0)]), 0.03 * R)
        s.line(TT([(0, -0.06), (0, 0.06)]), 0.03 * R)
    elif kind == 'laptime':
        # digital "0:45", slanted seven-segment digits
        segs = {'0': 'abcdef', '4': 'bcfg', '5': 'acdfg'}
        def digit(ch, x0, w, h, y0):
            t = w * 0.22
            sl = 0.12
            P = lambda x, y: (x0 + x - (y - y0 - h / 2) * sl, y)
            on = segs[ch]
            bars = {'a': (0, 0, w, t), 'g': (0, h / 2 - t / 2, w, t), 'd': (0, h - t, w, t),
                    'f': (0, 0, t, h / 2), 'b': (w - t, 0, t, h / 2), 'e': (0, h / 2, t, h / 2),
                    'c': (w - t, h / 2, t, h / 2)}
            for k_, (bx, by, bw, bh) in bars.items():
                if k_ in on:
                    s.poly(TT([P(bx, y0 + by), P(bx + bw, y0 + by), P(bx + bw, y0 + by + bh), P(bx, y0 + by + bh)]))
        h, w = 0.40, 0.20
        digit('0', -0.56, w, h, -0.20)
        s.rect(*T(-0.28, -0.08), *T(-0.22, -0.02))
        s.rect(*T(-0.30, 0.06), *T(-0.24, 0.12))
        digit('4', -0.14, w, h, -0.20)
        digit('5', 0.16, w, h, -0.20)
    return paint


def cd_disc(W, H, cx, cy, R):
    """A compact disc (rainbow sheen) seen face-on: premultiplied RGBA."""
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    dx, dy = xx + 0.5 - cx, yy + 0.5 - cy
    d = np.hypot(dx, dy) / R
    ang = np.arctan2(dy, dx)
    cov = np.clip((1 - d) * R + 0.5, 0, 1) * np.clip((d - 0.13) * R + 0.5, 0, 1)
    hue = (ang / math.tau * 2 + d * 0.6) % 1.0
    rgbr = np.empty(hue.shape + (3,), np.float32)
    # fast HSV->RGB
    h6 = hue * 6
    c = 0.45
    xk = c * (1 - np.abs(h6 % 2 - 1))
    z = np.zeros_like(hue)
    sel = [(np.floor(h6) % 6) == i for i in range(6)]
    comb = [(c, xk, z), (xk, c, z), (z, c, xk), (z, xk, c), (xk, z, c), (c, z, xk)]
    for i in range(3):
        rgbr[..., i] = sum(np.where(sel[j], comb[j][i], 0) for j in range(6)) + (1 - c)
    sheen = 0.5 + 0.5 * np.abs(np.cos(ang * 2 + 0.8)) ** 4
    silver = 0.55 + 0.25 * np.cos(ang * 2 - 1.2)
    rgb = silver[..., None] * (0.55 + 0.45 * rgbr * sheen[..., None])
    hub = (d < 0.36)
    rgb = np.where(hub[..., None], (0.78 + 0.1 * np.cos(ang * 2 - 1.2))[..., None] * np.array([1, 1, 1.02]), rgb)
    rim = np.exp(-((d - 0.36) / 0.02) ** 2) + np.exp(-((d - 0.985) / 0.02) ** 2)
    rgb = rgb * (1 - 0.35 * rim[..., None])
    out = np.concatenate([rgb * cov[..., None], cov[..., None]], -1).astype(np.float32)
    return out


def button(w, h, f, socket, kind, bright=1.0, seed=0):
    """A round menu button: chrome dome with an engraved icon, sitting in a
    socket cut into the wall. Transparent outside the socket's lip."""
    cx, cy, r = socket
    # The lip reaches r * 1.2 past the socket centre; the original sockets sit
    # off-centre in their tile, so shrink the button until the lip fits
    # inside the tile instead of being cut off flat at its edges.
    room = min(cx, cy, w - cx, h - cy) - 0.75
    if r * 1.2 > room:
        r = room / 1.2
    W, H = int(w * f), int(h * f)
    out = canvas(H, W)
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    d = np.hypot((xx + 0.5) / f - cx, (yy + 0.5) / f - cy)   # texels from socket centre
    ux = ((xx + 0.5) / f - cx) / np.maximum(d, 1e-3)
    uy = ((yy + 0.5) / f - cy) / np.maximum(d, 1e-3)
    lipw = max(2.0, r * 0.16)
    # lip: rounded edge of the hole, lit on the far (lower-right) side
    t = np.clip((d - r) / lipw, 0, 1)
    face = (ux * -LIGHT[0] + uy * -LIGHT[1])           # +1 on the lower-right
    prof = np.clip(np.sin(t * math.pi), 0, 1) ** 0.8
    lipv = 0.36 + 0.28 * face * prof + 0.10 * prof
    lip_rgb = np.stack([lipv * 1.02, lipv * 0.97, lipv * 0.90], -1)
    lip_a = smooth((r + lipw * 1.25 - d) / (lipw * 0.6))
    over(out, lip_rgb, lip_a)
    # socket: deep gap around the dome, darkest where the lip shades it
    gap = np.clip((r - d) * f + 0.5, 0, 1)
    gv = 0.035 + 0.05 * np.clip(face, 0, 1) * smooth((d - r * 0.7) / (r * 0.3))
    over(out, np.stack([gv, gv, gv * 1.05], -1), gap)
    # dome
    Rd = r * 0.93
    dcx, dcy = cx - r * 0.015, cy - r * 0.02
    x, y, z, r2, cov = sphere(W, H, dcx * f, dcy * f, Rd * f)
    rgb = chrome(x, y, z)
    s = Shapes(w, h, f)
    paint = None
    if kind not in ('cd', None):
        paint = icon_shapes(kind, s, dcx, dcy, Rd)
        m = s.mask() * cov
        rgb = engrave(rgb, m, f, env=rgb)
        if paint is not None:
            pm = paint.mask() * cov
            prgb = np.full(rgb.shape, 0.82, np.float32) * (0.75 + 0.35 * z[..., None])
            prgb = emboss(prgb, pm, f, 0.25)
            rgb = rgb * (1 - pm[..., None]) + prgb * pm[..., None]
    rgb = rgb * bright
    # ambient occlusion where the dome meets the socket
    rgb *= (0.55 + 0.45 * smooth((1 - r2) / 0.12))[..., None]
    over(out, rgb, cov)
    if kind == 'cd':
        disc = cd_disc(W, H, dcx * f, dcy * f, Rd * 0.62 * f)
        disc[..., :3] *= bright
        over_img(out, disc)
    return out


# ------------------------------------------------------------------ logo

ORANGE_STOPS = [(0.0, (0.86, 0.13, 0.03)), (0.35, (0.97, 0.36, 0.04)), (0.7, (1.0, 0.62, 0.06)),
                (1.0, (1.0, 0.86, 0.16))]


def ramp(u, stops=ORANGE_STOPS):
    u = np.clip(u, 0, 1)
    out = np.zeros(u.shape + (3,), np.float32)
    xs = [s[0] for s in stops]
    for c in range(3):
        out[..., c] = np.interp(u, xs, [s[1][c] for s in stops])
    return out


LOGO_STACKED = {   # native layout of the logo in a 256 x 128 frame
    'size': (256, 128),
    'words': [('DESTRUCTION', (40, 11, 216, 48)), ('DERBY', (34, 50, 120, 88))],
    'two': (168, 54, 214, 117),
    'speed': [  # (x_outer, x_inner, y, width)
        (12, 44, 30, 1.6), (6, 42, 40, 1.3), (20, 40, 46, 1.0), (14, 36, 64, 1.6), (4, 34, 72, 1.3),
        (22, 34, 80, 1.0), (10, 30, 92, 1.4),
        (252, 214, 70, 1.5), (246, 212, 80, 1.2), (250, 206, 96, 1.6), (238, 208, 106, 1.2), (248, 214, 112, 1.0)],
    'shards': [  # triangles (native), orange
        [(16, 18), (30, 22), (22, 26)], [(200, 2), (214, 6), (208, 12)], [(6, 100), (30, 92), (24, 102)],
        [(132, 72), (160, 62), (154, 68)], [(134, 76), (162, 82), (156, 76)], [(62, 90), (78, 89), (70, 93)],
        [(116, 50), (124, 54), (118, 56)], [(150, 54), (158, 52), (156, 57)]],
    'specks': [(40, 6, 1.2), (46, 8, 0.8), (36, 4, 0.7), (150, 6, 1.0), (158, 8, 0.7), (128, 86, 1.0),
               (134, 90, 0.8), (140, 84, 0.6), (122, 64, 0.9), (210, 88, 1.0), (216, 86, 0.8), (222, 90, 0.7)],
}
LOGO_WIDE = {      # the 320 x 59 strip shown above the main menu
    'size': (320, 59),
    'words': [('DESTRUCTION', (54, 3, 230, 31)), ('DERBY', (48, 32, 132, 56))],
    'two': (236, 2, 280, 55),
    'speed': [(320, 276, 18, 1.2), (314, 278, 26, 1.0), (318, 280, 36, 1.4), (308, 276, 44, 1.0),
              (26, 56, 40, 1.2), (34, 54, 48, 1.0), (236, 222, 30, 1.0), (231, 216, 38, 1.2)],
    'shards': [[(30, 8), (46, 10), (38, 14)], [(226, 0), (236, 2), (230, 6)], [(26, 54), (48, 50), (42, 57)],
               [(140, 40), (168, 36), (160, 41)], [(142, 44), (170, 48), (162, 44)],
               [(132, 33), (138, 35), (134, 37)]],
    'specks': [(60, 2, 0.8), (148, 50, 0.9), (154, 52, 0.7), (282, 46, 0.8), (288, 46, 0.6), (294, 46, 0.6)],
}


def logo(layout, f, frame=None):
    """The game's title lettering, drawn anew: heavy italic capitals with a
    red-orange to yellow fill, dark rim, hard drop shadow, speed lines and
    flying debris. Returns premultiplied RGBA at frame size (native, default
    the layout's own)."""
    lw, lh = layout['size']
    fw, fh = frame or (lw, lh)
    sx, sy = fw / lw, fh / lh
    W, H = int(round(fw * f)), int(round(fh * f))
    SH = 0.24
    B = lambda b: (b[0] * sx, b[1] * sy, b[2] * sx, b[3] * sy)
    fill = np.zeros((H, W), np.float32)
    rim = np.zeros((H, W), np.float32)
    colour = np.zeros((H, W, 3), np.float32)
    xs0 = min(b[0] for _, b in layout['words']) * sx
    xs1 = layout['two'][2] * sx
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    u = ((xx / f) - xs0) / (xs1 - xs0)
    parts = [(t, B(b), 'Impact', 0.0) for t, b in layout['words']] + [('2', B(layout['two']), 'ariblk.ttf', 0.0)]
    for text, box, fname, _ in parts:
        fn = 'impact.ttf' if fname == 'Impact' else fname
        stroke = 1.4 * min(sx, sy) ** 0.5
        m, ms = text_masks(W, H, f, text, fn, box, shear=SH, stroke=stroke)
        v = ((yy / f) - box[1]) / (box[3] - box[1])
        if text == '2':
            c = ramp(0.95 - v * 0.55)
        elif text == 'DERBY':
            c = ramp(u * 0.75 - 0.05)
        else:
            c = ramp(u * 1.05)
        c = c * (1.12 - 0.30 * v)[..., None]
        # a glint band across the top third of the letters
        c += (0.12 * np.exp(-((v - 0.22) / 0.09) ** 2))[..., None]
        colour = colour * (1 - m[..., None]) + c * m[..., None]
        fill = np.maximum(fill, m)
        rim = np.maximum(rim, ms)
    # debris
    sh = Shapes(fw, fh, f)
    shr = Shapes(fw, fh, f)
    for tri in layout['shards']:
        pts = [(x * sx, y * sy) for x, y in tri]
        sh.poly(pts)
        cxp = sum(p[0] for p in pts) / 3
        cyp = sum(p[1] for p in pts) / 3
        shr.poly([(cxp + (x - cxp) * 1.25 + 0.0, cyp + (y - cyp) * 1.25) for x, y in pts])
    for x, y, r in layout['specks']:
        sh.circle(x * sx, y * sy, r * min(sx, sy) ** 0.5)
        shr.circle(x * sx, y * sy, r * min(sx, sy) ** 0.5 + 0.5)
    dm, dr = sh.mask(), shr.mask()
    dc = ramp(np.clip(u, 0, 1) * 0.8 + 0.1)
    colour = colour * (1 - dm[..., None]) + dc * dm[..., None]
    fill = np.maximum(fill, dm)
    rim = np.maximum(rim, dr)
    # speed lines
    sl = Shapes(fw, fh, f)
    for xo, xi, y, w in layout['speed']:
        w = w * sy ** 0.5
        xo, xi, y = xo * sx, xi * sx, y * sy
        sl.poly([(xo, y - 0.12), (xi, y - w / 2), (xi, y + w / 2), (xo, y + 0.12)])
    slm = sl.mask()
    out = canvas(H, W)
    # drop shadow of the whole sign, cast down-right onto the wall
    k = int(round(2.2 * f * min(sx, sy) ** 0.5))
    shadow = gauss(shifted(np.maximum(rim, slm * 0.8), k, int(k * 0.9)), f * 0.6)
    over(out, (0.0, 0.0, 0.0), shadow * 0.70)
    over(out, (0.03, 0.02, 0.02), slm * 0.92)
    # rim and fill
    over(out, (0.36, 0.03, 0.0), rim)
    colour = emboss(colour, fill, f * 0.8, 0.30)
    over(out, np.clip(colour, 0, 1), fill)
    return out


# ------------------------------------------------------------ race markers

GOLD_STOPS = [(0.0, (1.0, 0.98, 0.80)), (0.38, (1.0, 0.80, 0.30)), (0.70, (0.96, 0.56, 0.08)),
              (1.0, (0.70, 0.30, 0.02))]
SILVER_STOPS = [(0.0, (1.0, 1.0, 1.0)), (0.38, (0.86, 0.88, 0.92)), (0.70, (0.58, 0.61, 0.67)),
                (1.0, (0.30, 0.32, 0.37))]
BRONZE_STOPS = [(0.0, (1.0, 0.90, 0.76)), (0.38, (0.90, 0.60, 0.36)), (0.70, (0.68, 0.38, 0.17)),
                (1.0, (0.40, 0.19, 0.06))]
MARKER_METAL = {1: (GOLD_STOPS, (0.10, 0.05, 0.01)),     # gradient, rim colour
                2: (SILVER_STOPS, (0.05, 0.06, 0.08)),
                3: (BRONZE_STOPS, (0.09, 0.04, 0.01))}
MARKER_SUFFIX = {1: 'ST', 2: 'ND', 3: 'RD'}


def race_marker(f, rank):
    """Race position marker, 31 x 25 texels: the rank in heavy italic gold with
    a small suffix ("1ST"), gold / silver / bronze by rank, a dark rim and a down arrow pointing at the car.
    Drawn by the runtime as hd/race_marker<rank>.png in place of the game's
    sprite (raw texels, so these colours are shown as they are)."""
    w, h = 31, 25
    W, H = w * f, h * f
    SH = 0.24
    yy = np.mgrid[0:H, 0:W][0].astype(np.float32) / f
    md, rd = text_masks(W, H, f, str(rank), 'ariblk.ttf', (2.2, 1.7, 13.4, 14.4), shear=SH, stroke=1.25)
    ms, rs = text_masks(W, H, f, MARKER_SUFFIX[rank], 'ariblk.ttf', (12.4, 5.8, 29.4, 14.4), shear=SH,
                        stroke=1.25)
    # arrow: a short stem and a wide head pointing down at the car
    cx = 15.0
    arrow = [(cx - 2.6, 15.8), (cx + 2.6, 15.8), (cx + 2.6, 17.7), (cx + 5.8, 17.7), (cx, 23.0),
             (cx - 5.8, 17.7), (cx - 2.6, 17.7)]
    sa, sr = Shapes(w, h, f), Shapes(w, h, f)
    sa.poly(arrow)
    sr.poly(arrow)
    sr.line(arrow + [arrow[0]], 2.5, round_caps=True)
    ma, ra = sa.mask(), sr.mask()
    sl = Shapes(w, h, f)   # the arrow's left facet catches the light
    sl.poly([(cx - 2.6, 15.8), (cx, 15.8), (cx, 23.0), (cx - 5.8, 17.7), (cx - 2.6, 17.7)])
    ml = sl.mask()
    fill = np.maximum(np.maximum(md, ms), ma)
    rim = np.maximum(np.maximum(rd, rs), ra)
    stops, rim_col = MARKER_METAL[rank]
    v_txt = (yy - 1.7) / 12.7
    c_txt = ramp(v_txt, stops)
    c_txt += (0.16 * np.exp(-((v_txt - 0.2) / 0.08) ** 2))[..., None]   # glint across the top
    c_arr = ramp(0.25 + (yy - 15.8) / 7.2 * 0.75, stops)
    c_arr = c_arr * (0.78 + 0.22 * ml)[..., None]
    t = np.maximum(md, ms)[..., None]
    colour = c_txt * t + c_arr * (1 - t)
    out = canvas(H, W)
    k = max(1, int(round(0.9 * f)))
    over(out, (0.0, 0.0, 0.0), gauss(shifted(rim, k, k), f * 0.35) * 0.55)   # drop shadow
    over(out, rim_col, rim)
    colour = emboss(colour, fill, f * 0.6, 0.30)
    over(out, np.clip(colour, 0, 1), fill)
    return out


# ------------------------------------------------------------ small glyphs


# Prompt glyphs are drawn this much smaller than their 16x16 sprite: the
# game shows a 15-texel window that can sit a texel off the upload, which cut
# the full-size cap at its top and left edges.
GLYPH_K = 0.86


def gl(v):
    """A 16x16 glyph coordinate pulled towards the centre by GLYPH_K."""
    return 8 + (v - 8) * GLYPH_K


def face_button(f, kind, sym):
    """16x16 controller face button: bevelled slate cap and its symbol."""
    W = H = int(16 * f)
    out = canvas(H, W)
    s = Shapes(16, 16, f)
    s.circle(8, 8, 7.6 * GLYPH_K)
    rim = s.mask()
    x, y, z, r2, cov = sphere(W, H, 8 * f, 8 * f, 7.0 * GLYPH_K * f)
    over(out, (0.07, 0.09, 0.13), rim)
    v = 0.33 + 0.22 * np.clip(-(x * 0.5 + y * 0.8), -1, 1) + 0.08 * z
    cap = np.stack([v * 0.92, v * 0.97, v * 1.12], -1)
    over(out, cap, cov)
    sy_ = Shapes(16, 16, f)
    lw = 1.25 * GLYPH_K
    P = lambda pts: [(gl(a), gl(b)) for a, b in pts]
    if kind == 'cross':
        sy_.line(P([(4.8, 4.8), (11.2, 11.2)]), lw)
        sy_.line(P([(4.8, 11.2), (11.2, 4.8)]), lw)
    elif kind == 'circle':
        r = 3.7 * GLYPH_K
        sy_.ring(8, 8, r - lw / 2, r + lw / 2)
    elif kind == 'square':
        a, b = gl(4.6), gl(11.4)
        sy_.rect(a, a, b, b)
        sy_.rect(a + lw, a + lw, b - lw, b - lw, 0)
    elif kind == 'triangle':
        pts = P([(8, 4.0), (12.0, 11.0), (4.0, 11.0)])
        sy_.line(pts + [pts[0], pts[1]], lw)
    m = sy_.mask()
    over(out, np.array(sym) * 0.5, gauss(m, f * 0.3) * 0.6)   # glow into the cap
    over(out, np.array(sym), m)
    return out


# PlayStation face button -> the Xbox button in the same place, and its colour
XBOX = {'cross': ('A', (0.38, 0.80, 0.24)), 'circle': ('B', (0.92, 0.24, 0.20)),
        'square': ('X', (0.22, 0.52, 0.96)), 'triangle': ('Y', (0.98, 0.78, 0.10))}


def xbox_button(f, kind):
    """16x16 Xbox face button (written as <hash>@xbox.png): the same bevelled
    dark cap with the coloured letter, like a current Xbox pad."""
    letter, col = XBOX[kind]
    W = H = int(16 * f)
    out = canvas(H, W)
    s = Shapes(16, 16, f)
    s.circle(8, 8, 7.6 * GLYPH_K)
    rim = s.mask()
    x, y, z, r2, cov = sphere(W, H, 8 * f, 8 * f, 7.0 * GLYPH_K * f)
    over(out, (0.05, 0.06, 0.07), rim)
    v = 0.20 + 0.16 * np.clip(-(x * 0.5 + y * 0.8), -1, 1) + 0.06 * z
    cap = np.stack([v, v * 1.02, v * 1.06], -1)
    over(out, cap, cov)
    m, _ = text_masks(W, H, f, letter, 'segoeuib.ttf', (gl(4.6), gl(4.2), gl(11.4), gl(11.8)), keep_aspect=True)
    over(out, np.array(col) * 0.6, gauss(m, f * 0.35) * 0.7)   # glow into the cap
    over(out, np.array(col), m)
    return out


def start_button(f, xbox):
    """16x16 Start glyph (the game's ACCEPT prompt on the Controller screen):
    the Xbox Menu button (round, three lines) or the PlayStation Options
    button (a small slanted pill with three lines)."""
    W = H = int(16 * f)
    out = canvas(H, W)
    s = Shapes(16, 16, f)
    if xbox:
        s.circle(8, 8, 7.0 * GLYPH_K)
    else:
        s.line([(gl(7.2), gl(4.2)), (gl(8.8), gl(11.8))], 5.6 * GLYPH_K)   # a capsule leaning right
    rim = s.mask()
    over(out, (0.05, 0.06, 0.07), np.clip(gauss(rim, f * 0.4) * 2.0, 0, 1))
    yy = np.mgrid[0:H, 0:W][0].astype(np.float32) / H
    v = 0.30 - 0.14 * yy
    cap = np.stack([v, v * 1.02, v * 1.08], -1)
    cap = emboss(cap, rim, f * 0.5, 0.35)
    over(out, cap, rim)
    g = Shapes(16, 16, f)
    for i, y in enumerate((5.6, 8.0, 10.4)):
        dx = 0 if xbox else (y - 8.0) * 0.12
        pts = [(5.4 + dx, y), (10.6 + dx, y)] if xbox else [(7.2 + dx, y), (9.6 + dx, y)]
        g.line([(gl(a), gl(b)) for a, b in pts], 1.0 * GLYPH_K)
    m = g.mask()
    over(out, (0.9, 0.92, 0.96), m)
    return out


def pad_shape(s, x0, y0, x1, y1, flat):
    """A d-pad arm: rounded at its outer end, flat at its inner end."""
    rr = min(x1 - x0, y1 - y0) * 0.5
    s.rect(x0, y0, x1, y1, radius=rr * 0.85)
    if flat == 'l':
        s.rect(x0, y0, x0 + rr, y1, radius=0.6)
    elif flat == 'r':
        s.rect(x1 - rr, y0, x1, y1, radius=0.6)
    elif flat == 't':
        s.rect(x0, y0, x1, y0 + rr, radius=0.6)
    elif flat == 'b':
        s.rect(x0, y1 - rr, x1, y1, radius=0.6)


def slate(out, m, f, base=(0.34, 0.36, 0.42)):
    """Fill shape m with bevelled slate-blue plastic and a dark outline."""
    dil = np.clip(gauss(m, f * 0.45) * 2.2, 0, 1)
    over(out, (0.05, 0.06, 0.09), dil)
    yy = np.mgrid[0:m.shape[0], 0:m.shape[1]][0].astype(np.float32) / m.shape[0]
    rgb = np.array(base, np.float32) * (1.15 - 0.3 * yy)[..., None] * np.ones(m.shape + (3,), np.float32)
    rgb = emboss(rgb, m, f * 0.6, 0.35)
    over(out, rgb, m)


def dpad(f):
    W = H = int(24 * f)
    out = canvas(H, W)
    s = Shapes(24, 24, f)
    pad_shape(s, 8.2, 0.8, 15.8, 9.0, 'b')
    pad_shape(s, 8.2, 15.0, 15.8, 23.2, 't')
    pad_shape(s, 0.8, 8.2, 9.0, 15.8, 'r')
    pad_shape(s, 15.0, 8.2, 23.2, 15.8, 'l')
    slate(out, s.mask(), f)
    return out


def lr_pads(f):
    W = H = int(24 * f)
    out = canvas(H, W)
    s = Shapes(24, 24, f)
    pad_shape(s, 1.0, 8.2, 8.6, 15.8, 'l')
    pad_shape(s, 14.6, 8.2, 22.2, 15.8, 'r')
    slate(out, s.mask(), f)
    return out


def corners(f):
    """24x17 selection cursor: four cyan corner brackets with white tips.
    The original brackets fill only the top-left 16x16 of the image (the
    name-entry keyboard squeezes it to its 16-texel key pitch), so these do
    too; drawn across all 24x17 they reached over the neighbouring keys."""
    W, H = int(24 * f), int(17 * f)
    out = canvas(H, W)
    s, t = Shapes(24, 17, f), Shapes(24, 17, f)
    L = 3.4
    for (x, y, dx, dy) in ((0.6, 0.6, 1, 1), (15.4, 0.6, -1, 1), (0.6, 15.4, 1, -1), (15.4, 15.4, -1, -1)):
        s.line([(x + dx * L, y + dy * 0.1), (x + dx * 0.1, y + dy * 0.1), (x + dx * 0.1, y + dy * L)], 1.35,
               round_caps=False)
        t.circle(x + dx * 0.5, y + dy * 0.5, 0.8)
    m = s.mask()
    # (stands out over the name-entry keycaps as well as the bare wall)
    over(out, (0.0, 0.0, 0.0), np.clip(gauss(m, f * 0.6) * 1.6, 0, 1) * 0.5)
    over(out, (0.0, 0.70, 1.0), np.clip(gauss(m, f * 0.8) * 1.8, 0, 1) * 0.6)
    over(out, (0.0, 0.76, 0.97), m)
    over(out, (1, 1, 1), t.mask() * m)
    return out


# Name entry: the game draws its letter grid as one 256x92 4-bit image
# (upload ed42bbb4) and moves the bracket cursor (corners) over it, so the
# keys must stay where the original letters are: 14 columns 16 texels apart
# (centres x = 24 + 16 col), 5 rows ~17.4 apart; DEL / END are columns 12 / 13
# of the last row, column 11 there is empty.
KEYS = ["ABCDEFGHIJKLMN", "OPQRSTUVWXYZab", "cdefghijklmnop", "qrstuvwxyz1234", "567890!?-.,"]


def keyboard(f):
    """The name-entry on-screen keyboard: translucent dark panel, bevelled
    slate keycaps, letters in the menu font (Bahnschrift bold, slanted like
    the runtime's text). Drawn with its own alpha (the runtime does not halve
    it as the PS1 blend would)."""
    w, h = 256, 92
    W, H = w * f, h * f
    out = canvas(H, W)
    s = Shapes(w, h, f)
    s.rect(4.5, 0.6, 251.5, 91.4, radius=4.0)
    pm = s.mask()
    yy = np.mgrid[0:H, 0:W][0].astype(np.float32) / H
    panel = np.stack([0.05 + 0.03 * yy, 0.07 + 0.03 * yy, 0.11 + 0.04 * yy], -1)
    over(out, panel, pm * 0.72)
    e = Shapes(w, h, f)
    e.rect(4.5, 0.6, 251.5, 91.4, radius=4.0)
    e.rect(5.2, 1.3, 250.8, 90.7, 0, radius=3.4)
    over(out, (0.30, 0.62, 0.80), e.mask() * 0.7)

    cy = lambda j: 10.4 + 17.4 * j
    cells = [(i, j, ch) for j, row in enumerate(KEYS) for i, ch in enumerate(row)]
    cells += [(12, 4, 'DEL'), (13, 4, 'END')]
    k = Shapes(w, h, f)
    for i, j, _ in cells:
        x, y = 24 + 16 * i, cy(j)
        k.rect(x - 7.1, y - 7.7, x + 7.1, y + 7.7, radius=2.2)
    km = k.mask()
    # per-key vertical gradient: brighter top of each cap
    ky = np.zeros((H, W), np.float32)
    for j in range(5):
        y0, y1 = int((cy(j) - 7.7) * f), int((cy(j) + 7.7) * f)
        t = np.linspace(0, 1, max(1, y1 - y0), dtype=np.float32)
        ky[max(0, y0):y1] = t[:min(y1, H) - max(0, y0)][:, None]
    cap = np.stack([0.34 - 0.14 * ky, 0.37 - 0.15 * ky, 0.45 - 0.18 * ky], -1)
    cap = emboss(cap, km, f * 0.5, 0.45)
    over(out, (0.0, 0.0, 0.0), np.clip(gauss(km, f * 0.6) - km, 0, 1) * 0.6)   # soft shadow
    over(out, cap, km * 0.94)

    # glyphs: rendered at output size, slanted, white with a faint shadow
    big = font('bahnschrift.ttf', int(11.6 * f), 'Bold')
    small = font('bahnschrift.ttf', int(6.2 * f), 'Bold')
    sh = 0.18
    for i, j, ch in cells:
        x, y = (24 + 16 * i) * f, cy(j) * f
        ft = small if len(ch) > 1 else big
        cap_h = (ft.getbbox('H', anchor='ls')[3] - ft.getbbox('H', anchor='ls')[1])
        G = Image.new('L', (int(16 * f), int(18 * f)), 0)
        gd = ImageDraw.Draw(G)
        gx, gy = G.width / 2, G.height / 2 + abs(cap_h) / 2
        gd.text((gx, gy), ch, font=ft, fill=255, anchor='ms')
        # slant around the cell centre (x' = x + sh * (cy - y))
        G = G.transform(G.size, Image.AFFINE, (1, sh, -sh * G.height / 2, 0, 1, 0), Image.BICUBIC)
        g = np.asarray(G, np.float32) / 255.0
        x0, y0 = int(round(x - G.width / 2)), int(round(y - G.height / 2))
        tile = np.zeros((H, W), np.float32)
        ys0, xs0 = max(0, y0), max(0, x0)
        ys1, xs1 = min(H, y0 + G.height), min(W, x0 + G.width)
        tile[ys0:ys1, xs0:xs1] = g[ys0 - y0:ys1 - y0, xs0 - x0:xs1 - x0]
        col = (1.0, 0.55, 0.50) if ch == 'DEL' else (0.55, 1.0, 0.70) if ch == 'END' else (0.97, 0.98, 1.0)
        over(out, (0.0, 0.0, 0.0), shifted(tile, int(0.5 * f), int(0.4 * f)) * 0.55)
        over(out, col, tile)
    return out


def red_cross(f):
    W, H = int(32 * f), int(30 * f)
    out = canvas(H, W)
    s = Shapes(32, 30, f)
    # two brush strokes, slightly tapered
    for a, b in (((2.5, 2.0), (29.5, 28.0)), ((29.5, 2.0), (2.5, 28.0))):
        ax, ay = a
        bx, by = b
        dx, dy = bx - ax, by - ay
        n = math.hypot(dx, dy)
        nx, ny = -dy / n, dx / n
        w0, w1 = 1.5, 2.2
        s.poly([(ax + nx * w0, ay + ny * w0), (bx + nx * w1, by + ny * w1), (bx - nx * w1, by - ny * w1),
                (ax - nx * w0, ay - ny * w0)])
        s.circle(ax, ay, w0)
        s.circle(bx, by, w1)
    m = s.mask()
    yy = np.mgrid[0:H, 0:W][0] / H
    rgb = np.stack([0.80 + 0.12 * (1 - yy), 0.02 + 0 * yy, 0.02 + 0 * yy], -1).astype(np.float32)
    rgb = emboss(rgb, m, f * 0.6, 0.25)
    over(out, rgb, m)
    return out


def bar(f):
    """256x12 loading bar: glossy blue gradient."""
    W, H = int(256 * f), int(12 * f)
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    u, v = xx / W, yy / H
    left, right = np.array([0.58, 0.80, 0.92]), np.array([0.22, 0.42, 0.70])
    rgb = left * (1 - u[..., None]) + right * u[..., None]
    rgb = rgb * (1.08 - 0.22 * v)[..., None] + (0.16 * np.exp(-((v - 0.22) / 0.12) ** 2))[..., None]
    rgb *= (1 - 0.35 * np.exp(-((v - 1.0) / 0.08) ** 2))[..., None]
    out = canvas(H, W)
    over(out, np.clip(rgb, 0, 1), np.ones((H, W), np.float32))
    return out


def ring(f, size, ref):
    """Additive selection ring (opaque, black background): its radius and
    width are measured from the original, the profile is drawn smooth."""
    h, w = ref.shape[:2]
    L = luma(ref[..., :3])
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32) + 0.5
    cx, cy = (xx * L).sum() / L.sum(), (yy * L).sum() / L.sum()
    d = np.hypot(xx - cx, yy - cy)
    on = L > L.max() * 0.4
    r0, r1 = np.percentile(d[on], 3), np.percentile(d[on], 97)
    # The original ring reaches past the button's socket (outer edge at 94%
    # of the sprite's half-size, the socket rim at 84%) and read as far too
    # big at 1440p (still so when ended on the rim, at 86%): lay it on the
    # grey bezel itself, thinner, with a tight glow.
    r1n = min(r1, 0.76 * min(w, h) / 2)
    r0, r1 = r1n - (r1 - r0) * 0.45, r1n
    # The game places the ring for the original sockets, which sit low-right
    # in their tiles; the redrawn buttons are centred on the fitted socket,
    # so the ring landed ~0.6% of its size right and ~4% low of them (measured
    # in 1080p shots: 64 ring +0.4,+2.5 texels, 48 ring +0.3,+1.7). Pull it
    # back onto the button. (The game's offset differs per screen, so the
    # renderer also snaps each ring's centre onto the button under it:
    # align_ring in runtime/render_d3d11.cpp.)
    cx -= 0.006 * w
    cy -= 0.038 * h
    col = ref[..., :3][on].mean(0)
    col = col / col.max() * 0.78
    W, H = int(w * f), int(h * f)
    Y, X = np.mgrid[0:H, 0:W].astype(np.float32)
    D = np.hypot((X + 0.5) / f - cx, (Y + 0.5) / f - cy)
    core = smooth((D - r0) * 2 + 0.5) * smooth((r1 - D) * 2 + 0.5)
    mid = (r0 + r1) / 2
    hl = np.exp(-((D - (mid - (r1 - r0) * 0.15)) / ((r1 - r0) * 0.22)) ** 2)
    glow = np.exp(-((D - mid) / ((r1 - r0) * 0.8)) ** 2) * 0.15
    rgb = col * (core * (0.80 + 0.25 * hl) + glow)[..., None]
    out = np.concatenate([np.clip(rgb, 0, 1), np.ones((H, W, 1), np.float32)], -1)
    return out


# ------------------------------------------------------------ boards / cards


def plate(f, ref, seed):
    """128x64 bevelled concrete block, its right side painted yellow."""
    w, h = 128, 64
    W, H = w * f, h * f
    tone = np.ones((H, W, 3), np.float32) * np.array([0.66, 0.63, 0.56], np.float32)
    rgb = concrete(W, H, f, tone, seed, cracks=True, stains=0.6)
    rng = np.random.default_rng(seed + 1)
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    paint_n = fbm(H, W, f * 14, 3, rng)
    wear = fbm(H, W, f * 3, 3, rng)
    edge = (xx / W - 0.40) * 9 + paint_n * 0.9
    paint = smooth(edge) * (1 - 0.6 * smooth((wear - 1.0) * 1.5))
    yellow = np.array([0.80, 0.62, 0.14], np.float32) * (0.9 + 0.12 * fbm(H, W, f * 2, 3, rng))[..., None]
    rgb = rgb * (1 - paint[..., None]) + yellow * luma(rgb)[..., None] * 1.6 * paint[..., None]
    # bevel: 5 texel chamfer, lit top/left, dark bottom/right
    bx = np.minimum(xx, W - 1 - xx) / f
    by = np.minimum(yy, H - 1 - yy) / f
    bev = 5.0
    inb = np.minimum(bx, by) < bev
    side_top = (by < bx) & (yy < H / 2)
    side_left = (bx <= by) & (xx < W / 2)
    side_bot = (by < bx) & (yy >= H / 2)
    light = np.where(side_top, 1.25, np.where(side_left, 1.12, np.where(side_bot, 0.45, 0.6)))
    rgb = np.where(inb[..., None], rgb * light[..., None], rgb)
    out = canvas(H, W)
    over(out, np.clip(rgb, 0, 1), np.ones((H, W), np.float32))
    return out


def track_card(f, seed):
    """256x128 track logo card for Pine Hills: a painted roadside scene and
    the name, on pale concrete."""
    w, h = 256, 128
    W, H = w * f, h * f
    tone = np.ones((H, W, 3), np.float32) * np.array([0.84, 0.82, 0.78], np.float32)
    rgb = concrete(W, H, f, tone, seed, cracks=False, stains=0.35)
    out = canvas(H, W)
    over(out, rgb, np.ones((H, W), np.float32))
    # the picture
    x0, y0, x1, y1 = 21, 24, 78, 103
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    v = ((yy / f) - y0) / (y1 - y0)
    sky = np.stack([0.30 + 0.25 * v, 0.72 + 0.12 * v, 0.88 + 0.04 * v], -1)
    s = Shapes(w, h, f)
    s.rect(x0, y0, x1, y1)
    frame_m = s.mask()
    over(out, sky, frame_m)

    def layer(draw, colour, shade=0.0):
        sh = Shapes(w, h, f)
        draw(sh)
        m = sh.mask() * frame_m
        c = np.array(colour, np.float32) * (1 + shade * (v - 0.5))[..., None]
        over(out, np.clip(c, 0, 1), m)
    # far hill and pines
    layer(lambda s: s.poly([(x0, 52), (40, 44), (60, 40), (x1, 34), (x1, y1), (x0, y1)]), (0.28, 0.64, 0.24))

    def pines(s, spots):
        for px, py, ph in spots:
            for i in range(3):
                yb = py - i * ph * 0.28
                ww = ph * (0.36 - i * 0.08)
                s.poly([(px, yb - ph * 0.45), (px + ww, yb), (px - ww, yb)])
            s.rect(px - 0.6, py, px + 0.6, py + ph * 0.12)
    layer(lambda s: pines(s, [(61, 44, 12), (67, 42, 14), (73, 40, 11), (26, 52, 12), (31, 54, 10)]),
          (0.12, 0.38, 0.14))
    layer(lambda s: s.poly([(x0, 60), (34, 58), (50, 62), (x1, 52), (x1, y1), (x0, y1)]), (0.36, 0.78, 0.22), -0.3)
    layer(lambda s: s.poly([(x0, 62), (30, 70), (40, 84), (x0, 90)]), (0.22, 0.55, 0.16))

    def road(s):
        L, Rr = [], []
        for i in range(41):
            t = i / 40
            cx_ = 44 + 22 * math.sin(t * 2.3 - 0.4) * (1 - t * 0.2) - 10 * t
            cy_ = 56 + t * 52
            hw = 1.0 + 11 * t ** 1.3
            L.append((cx_ - hw, cy_))
            Rr.append((cx_ + hw, cy_))
        s.poly(L + Rr[::-1])
    layer(road, (0.55, 0.55, 0.56), -0.2)
    # name
    m, ms = text_masks(W, H, f, 'PINE  HILLS', 'bahnschrift.ttf', (87, 34, 243, 51), stroke=0.8,
                       variation='Bold')
    over(out, (0.03, 0.16, 0.22), ms * 0.85)
    yv = np.clip(((yy / f) - 34) / 17, 0, 1)
    teal = np.stack([0.05 + 0.08 * (1 - yv), 0.42 + 0.14 * (1 - yv), 0.55 + 0.12 * (1 - yv)], -1)
    over(out, teal, m)
    m, _ = text_masks(W, H, f, 'Raceway', 'segoescb.ttf', (110, 58, 214, 86), shear=0.12)
    sw = Shapes(w, h, f)
    pts = []
    for i in range(41):
        t = i / 40
        pts.append((118 + t * 98, 101 - t * 22 + math.sin(t * math.pi) * 3))
    sw.line(pts, 1.4)
    loop = [(160 + 7 * math.cos(a), 92 + 3.2 * math.sin(a)) for a in np.linspace(0.6, math.tau + 1.6, 30)]
    sw.line(loop, 1.1)
    ink = np.maximum(m, sw.mask())
    over(out, (0.04, 0.04, 0.05), ink)
    return out


def banner(f, tone_img, seed):
    """320x64 concrete strip with 'DD2' carved into it."""
    w, h = 320, 64
    W, H = w * f, h * f
    tone = tone_from(tone_img, f, (4, 20))
    rgb = concrete(W, H, f, tone, seed)
    m, _ = text_masks(W, H, f, 'DD2', 'ariblk.ttf', (55, 9, 262, 54))
    carved = rgb * np.array([0.62, 0.56, 0.50], np.float32)
    rgb = rgb * (1 - m[..., None]) + carved * m[..., None]
    mb = gauss(m, f * 0.8)
    gx, gy = grad(mb)
    k = 1.0 / ((np.abs(gx) + np.abs(gy)).max() + 1e-6)
    dd = -(gx * LIGHT[0] + gy * LIGHT[1]) * k * 2.2
    rgb = rgb + (0.22 * np.clip(dd, 0, 1) * m)[..., None]
    rgb = rgb * (1 - 0.55 * np.clip(-dd, 0, 1))[..., None]
    # inner shadow under the upper-left walls
    sh = gauss(shifted(1 - m, int(1.6 * f), int(1.4 * f)), f * 0.8) * m
    rgb *= (1 - 0.45 * sh)[..., None]
    out = canvas(H, W)
    over(out, np.clip(rgb, 0, 1), np.ones((H, W), np.float32))
    # fade top and bottom into the wall behind
    t = np.minimum(np.arange(H), H - 1 - np.arange(H)) / (5 * f)
    out *= smooth(t)[:, None, None]
    return out


def loading_screen(f, tone_img, cd_socket, seed, copyright=True):
    """The 320x256 loading screen (a 15-bit picture uploaded whole), and its
    widescreen side strips (left, right): the wall continued SIDE texels.
    The one shown after a race is the same picture without the copyright line."""
    w, h = 320, 256
    W, H = w * f, h * f
    E = SIDE * f
    tone = np.pad(tone_from(tone_img, f), ((0, 0), (E, E), (0, 0)), mode='edge')
    wall = concrete(W + 2 * E, H, f, tone, seed)
    sides = []
    for xs in (slice(0, E), slice(E + W, None)):
        sd = canvas(H, E)
        over(sd, wall[:, xs], np.ones((H, E), np.float32))
        sides.append(sd)
    rgb = wall[:, E:E + W]
    out = canvas(H, W)
    over(out, rgb, np.ones((H, W), np.float32))
    # disc button, top left
    bw = 40
    b = button(bw, bw, f, (bw / 2, bw / 2, 12.5), 'cd', 1.0, seed)
    over_img(out, b, int((32 - bw / 2) * f), int((42 - bw / 2) * f))
    # "Loading": white italic with a dark offset shadow and an underline
    m, _ = text_masks(W, H, f, 'Loading', 'bahnschrift.ttf', (57, 32, 150, 52), shear=0.22, variation='Bold')
    ul = Shapes(w, h, f)
    ul.poly([(56, 51.5), (151, 51.5), (150.4, 54.0), (55.4, 54.0)])
    ink = np.maximum(m, ul.mask())
    k = int(1.6 * f)
    over(out, (0.02, 0.02, 0.02), gauss(shifted(ink, k, k), f * 0.4) * 0.85)
    over(out, (0.97, 0.97, 0.96), ink)
    # title
    lg = logo(LOGO_STACKED, f, frame=(256 * 0.95, 128 * 1.10))
    over_img(out, lg, int(40 * f), int(67 * f))
    if copyright:
        m, _ = text_masks(W, H, f, '(C)Psygnosis LTD. 1996. All Rights Reserved.', 'verdanaz.ttf',
                          (64, 206, 260, 215))
        over(out, (0.85, 0.82, 0.76), shifted(m, int(0.5 * f), int(0.5 * f)) * 0.5)
        over(out, (0.06, 0.05, 0.05), m)
    bb = bar(f)
    over_img(out, bb, int(32 * f), int(217 * f))
    return out, sides


# ------------------------------------------------------------ the catalogue
# NTSC-U (SCUS-94350) front-end artwork, by upload hash (prefixes).

BG_TILES = [
    "46a809c70a2fde9f 361df01d578adb3c 82867a63538751be 96e8bffd06fe68a2 0dd40891de015621 5e944e0d9fae434c e9354316182dc717 845fe048915f8f82 f0d02d3401fe2434 2e6c747692ec64de",
    "84f1da4693b66198 74004f48554bbc54 956c4c49afbe3147 c852e21d4200ee99 08ebbddb67212e73 c5f9c7d5529b8346 2dd8372ac5fbdc01 5a52d3b99b12f71f abc4d939250ba94c ea7b43a9e9f997f1",
    "1180abfd2a694bd0 1a0af8d58e7e74cd fd7561b2dd4243bb f429d52498601511 e5e2cfb98d9728de ee294bc1bdba6e99 91ec3988d1d5594b caa71296d7861afc e9949eb4af25b170 2344b64ba92c90a0",
    "db929fccaa31440b 3c5d0e2c4dadcdfc 57cf2a3da4d2621d 48eaba3c4c70f408 a03ddfcfddfb4983 e34b91a1e9566d09 3772420d2e55a7df 4e749e190a29eb10 133ef3fdac61691e a64b03c48b6fb7ce",
    "8fd5789c6ba509d1 055da4870e320743 a7c6fbdf2da171df ca95cdcfdaacb148 23f6ab20d590ac79 39c2aa35dcacd1ce 2e84036351aa3dbd 02d2df323ffa7716 1a5e58f112ad1f78 f407c0d8f776f582",
    "2ef060a523aaf3f4 411a3a1a9e96f194 011788049cf997bc d3604065243d45d9 babb3f5b959f3c3c f8703a77a42bac6a d7acf4db87db6d4e 553da25485e31b80 ffc97fc16fdf4da0 b3d8566046fe4a7a",
    "732e623d7fb4003e 4f9d9b5459625a90 ca94e18989ff1f18 1a4a6abdd05f997c 0a12b99ce943683f 7bd345a555226cb7 a665ad8843191229 4a820e261611c072 7ff355ee54509428 e626a7141906ea49",
    "896fe7148515e6e2 5bb6ac5eabbb1218 90cf1f9f46fe2569 888a1850651d7278 9f90b523500080e4 69fee2496b748cd6 7877175b6cc62dc3 cec514ce294751a4 3ff94fbbd0999ab6 86e3e2b9c7348984",
]
SIDE = 56                    # widescreen side strips: texels past each screen edge (16:9 needs 53.3)
BANNER = ["9f5b643ed1f5fa8b", "f03909ad09cf23d0", "5bc5ffd361b44362", "3ca504a7137bcddf", "dbb106a363860b61",
          "fecd9802a9e50f40", "08273131e1961d52", "427a8ffa6ed4b374", "78f81de60142c354", "d8c265540748fd0d"]
LOGO_SPLIT = ["cd29b3f749266919", "20c38b04a9d439af"]
LOGO_MAIN = "58aa106b781a206b"
LOADING = "af17f1106880255a"
LOADING_RACE = "4cad5da1dab37702"   # after a race: no copyright line
BUTTONS = {
    "00f4e3f0": 'list', "03860f04": 'trophy', "0e18d0cc": 'steering', "0f015fb2": 'wheel', "2052ae7a": 'ff',
    "2d8a9b6d": 'cd', "2e3cbe30": 'cd', "3480389a": 'people', "73010114": 'stopwatch', "755aeb46": 'car',
    "831f0f8b": 'trophy', "921bc373": 'trophy', "9a09b0f3": 'wheel', "a653a1af": 'ff', "b8ff6750": 'burst',
    "c5dedbb0": 'wheel', "d3d575e1": 'memcard', "d85bc2fa": 'dd', "e6b29534": 'burst', "e894aa45": 'wrench',
    "f0d1a838": 'track', "f870e1d7": 'flag',
    # sub-menus: CD player, information, configuration, memory card, credits
    "016ee9fa": 'memcard', "035238f8": 'list', "07be0ab1": 'play', "0b18db6e": 'play', "0f1c7e32": 'corners',
    "17c624d6": 'track', "1b0d6a5e": 'memcard', "1bd170a8": 'padsave', "208ac1e2": 'list', "233ba09a": 'joypad',
    "24c26198": 'wrench', "3558fc17": 'next', "52ba6be3": 'head', "556b2fa6": 'prev', "68ab98b3": 'prev',
    "8d79436c": 'play', "8e181995": 'wrench', "96306f0b": 'play', "9d1b0d4b": 'car', "9ea3d1af": 'memcard',
    "a05b8411": 'trash', "a23cc7b2": 'left', "ac3ad21f": 'joypad', "addb4048": 'cd', "b57298dc": 'laptime',
    "b61d479b": 'speaker', "b9e1af08": 'track', "c7ee5904": 'joypad', "cfd5e196": 'stop', "cfde8f16": 'car',
    "d1381977": 'head', "d80a4419": 'list',
    # memory card save button, save-configuration pad (dark), header wheel
    "8994efeb": 'memsave', "cf1e380b": 'padsave', "b73cd0f4": 'wheel',
    # Controller screen (pad type, layout options) and Audio Volume screen
    "18b33eb5": 'analogpad', "8b60646f": 'negcon', "02e61c1e": 'left', "03e3d669": 'curve',
    "d3ab3986": 'arrowlist', "44b1bef6": 'speaker', "a2ecb739": 'speaker', "4bf48680": 'music',
    "8a4398c0": 'burst',
    # practice Race Over: view replay, save replay
    "3d8b73b9": 'film', "f3ed3f74": 'filmsave',
    # Information: View Lap Times button while pressed, Fastest Laps header icon
    "e52b59d5": 'laptime', "6af1ba73": 'laptime',
    # Race Type (championship, practice) and the Destruction Derby race mode
    "4180caac": 'steering', "5c690d80": 'steering', "fad73084": 'tree', "b3e59a88": 'dd',
    # pressed (dark) versions the game uploads only while the button is held:
    # Race Mode stock car, Centre Screen, memory card load / save / delete,
    # Controller previous option
    "1d174942": 'flag', "f24aee7e": 'corners', "1eac8d2e": 'memcard', "3a167e97": 'memsave',
    "e9ca9c4d": 'trash', "7d5427e1": 'left',
    # Race Type practice / time trial / multiplayer (Wrecking Racing and Stock
    # Car share them), Total Destruction, CD player stop / next track
    "79269cb1": 'steering', "4490f445": 'stopwatch', "d587ea61": 'people', "0ddb5595": 'tree',
    "020b14cf": 'stop', "ceaa6be6": 'next',
    # championship Race Over: view results, league, replay, memory card,
    # statistics, the header icon, and the pressed versions of the five buttons
    "84d19759": 'podium', "1b9d2907": 'trophy', "c032b3e8": 'film', "0987555b": 'memcard', "80aa9d3c": 'list',
    "9b0af7ee": 'podium',
    "56b68697": 'podium', "47b64293": 'trophy', "68fb3004": 'film', "bab7b823": 'memcard', "47df3b2c": 'list',
}
# Never dimmed: the brightness test takes their dark wall for a pressed button
# (championship Race Over header icon).
FULL_BRIGHT = {"9b0af7ee"}
# Header icons drawn without a socket (32x32, transparent corners): a fixed
# dome filling the tile instead of a socket fit.
FIXED_SOCKET = {(32, 32): (16.0, 16.0, 13.0)}
FACE = {"dcd6ff8d": ('cross', (0.62, 0.68, 0.82)), "cb09214b": ('circle', (0.90, 0.30, 0.62)),
        "7370b574": ('square', (0.92, 0.50, 0.95)), "a0322678": ('triangle', (0.12, 0.86, 0.76))}
# NeGcon prompts (shown when the controller is a NeGcon, the default): the
# pad button that does the same in menus - I = Cross / A (select), II =
# Square / X, B = Triangle / Y (back), A = Circle / B.
NEGCON_FACE = {"df07e516": 'cross', "c0940f11": 'square', "7a6f7320": 'triangle', "ae5c277c": 'circle'}
START_GLYPHS = {"ea732259", "2d76bc29"}   # Start: digital pad, NeGcon
RINGS = {"210c9f54", "ae746176"}
SKIP = {"ed278220", "19da1267"}   # font sheets: the runtime's vector font draws text
NO_UPSCALE = {"fe5ed830"}   # car-select model texture (one per car colour)


def fit_socket(imgs):
    """Centre and radius (texels) of the dark socket common to same-size
    button images (least-squares circle through the socket's outer edge)."""
    M = np.mean([luma(i[..., :3]) for i in imgs], axis=0)
    M = gauss(M[..., None], 0.7)[..., 0]
    h, w = M.shape
    border = np.concatenate([M[0], M[-1], M[:, 0], M[:, -1]])
    thr = (np.median(border) + np.percentile(M, 5)) * 0.5
    cx, cy = w / 2, h / 2
    pts = []
    for t in np.linspace(0, 2 * np.pi, 72, endpoint=False):
        last = None
        for r in np.arange(1, max(w, h), 0.25):
            x, y = cx + np.cos(t) * r, cy + np.sin(t) * r
            if not (0 <= x < w - 1 and 0 <= y < h - 1):
                break
            if M[int(y), int(x)] < thr:
                last = (x, y)
        if last:
            pts.append(last)
    p = np.array(pts)
    A = np.c_[p[:, 0], p[:, 1], np.ones(len(p))]
    b = -(p[:, 0] ** 2 + p[:, 1] ** 2)
    for _ in range(2):
        D, E, F = np.linalg.lstsq(A, b, rcond=None)[0]
        fx, fy = -D / 2, -E / 2
        fr = np.sqrt(max(fx * fx + fy * fy - F, 1.0))
        err = np.abs(np.hypot(p[:, 0] - fx, p[:, 1] - fy) - fr)
        keep = err <= np.percentile(err, 80)
        A, b, p = A[keep], b[keep], p[keep]
    return fx, fy, fr


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('dump')
    ap.add_argument('out')
    ap.add_argument('--scale', type=int, default=8)
    ap.add_argument('--only', help='comma-separated hash prefixes to process')
    ap.add_argument('--renders', help='folder of rendered track photos from tools/hd_scenes.py (<track>.png)')
    ap.add_argument('--shots', help='folder of HD screenshots of each track (tools/hd_tracks.py SHOTS) for the track photos')
    ap.add_argument('--no-upscale', action='store_true', help='only the redrawn artwork, no filtered upscales of the rest')
    args = ap.parse_args()
    f = args.scale
    os.makedirs(args.out, exist_ok=True)

    by_key = collections.defaultdict(list)
    for p in sorted(glob.glob(os.path.join(args.dump, '*.png'))):
        stem = os.path.splitext(os.path.basename(p))[0].lower()
        m = re.fullmatch(r'([0-9a-f]{16})(?:_([0-9a-f]{8}))?', stem)
        if m:
            by_key[m.group(1)].append((m.group(2), p))
    # Reference image per upload: its brightest palette (fades darken it).
    ref = {}
    for k, vs in by_key.items():
        best = None
        for clut, p in vs:
            a = load(p)
            op = a[..., :3][a[..., 3] > 0.5]
            mean = op.mean(0) if len(op) else np.zeros(3)
            if best is None or luma(mean) > luma(best[1]):
                best = (a, mean, clut)
        ref[k] = best

    def key(prefix):
        for k in by_key:
            if k.startswith(prefix):
                return k
        return None
    only = args.only.split(',') if args.only else None
    want = lambda k: only is None or any(k.startswith(o) for o in only)
    refmeans = {}
    written = 0
    emitted = set()

    def emit(k, img):
        nonlocal written
        emitted.add(k)
        save(os.path.join(args.out, f'{k}.png'), img)
        if ref[k][2] is not None:   # palette art: the runtime follows fades relative to this
            refmeans[k] = ref[k][1] * 255.0
        written += 1

    # 1. backdrop: one wall, cut into the game's 10 x 8 tiles
    grid = [r.split() for r in BG_TILES]
    have_bg = all(k in ref for r in grid for k in r)
    mosaic = None
    if have_bg:
        mosaic = np.zeros((256, 320, 4), np.float32)
        for r, row in enumerate(grid):
            for c, k in enumerate(row):
                mosaic[r * 32:(r + 1) * 32, c * 32:(c + 1) * 32] = ref[k][0]
    if have_bg and any(want(k) for r in grid for k in r):
        # The wall is drawn SIDE texels wider on each side than the screen:
        # the outer strips (<tile>_l.png / <tile>_r.png next to the first and
        # last tile of each row) fill the pillarbox bars of a 16:9 window.
        E = SIDE * f
        tone = np.pad(tone_from(mosaic, f), ((0, 0), (E, E), (0, 0)), mode='edge')
        wall = concrete((320 + 2 * SIDE) * f, 256 * f, f, tone, seed=7)
        T = 32 * f
        ones = lambda w_: np.ones((T, w_), np.float32)
        for r, row in enumerate(grid):
            for c, k in enumerate(row):
                t = canvas(T, T)
                over(t, wall[r * T:(r + 1) * T, E + c * T:E + (c + 1) * T], ones(T))
                emit(k, t)
            sl, sr = canvas(T, E), canvas(T, E)
            over(sl, wall[r * T:(r + 1) * T, :E], ones(E))
            over(sr, wall[r * T:(r + 1) * T, E + 320 * f:], ones(E))
            save(os.path.join(args.out, f'{row[0]}_l.png'), sl)
            save(os.path.join(args.out, f'{row[-1]}_r.png'), sr)
        print('background: 80 tiles + 16 widescreen side strips')

    # 2. logos
    if all(k in ref for k in LOGO_SPLIT) and any(want(k) for k in LOGO_SPLIT):
        lg = logo(LOGO_WIDE, f)
        emit(LOGO_SPLIT[0], lg[:, :256 * f])
        emit(LOGO_SPLIT[1], lg[:, 256 * f:])
        print('logo strip')
    if LOGO_MAIN in ref and want(LOGO_MAIN):
        emit(LOGO_MAIN, logo(LOGO_STACKED, f))
        print('logo')
    for k, cr in ((LOADING, True), (LOADING_RACE, False)):
        if k in ref and want(k) and mosaic is not None:
            ls, (sl, sr) = loading_screen(f, mosaic, None, 21, copyright=cr)
            emit(k, ls)
            save(os.path.join(args.out, f'{k}_l.png'), sl)
            save(os.path.join(args.out, f'{k}_r.png'), sr)
            print('loading screen' + ('' if cr else ' (after a race)'))
    if all(k in ref for k in BANNER) and any(want(k) for k in BANNER) and mosaic is not None:
        bn = banner(f, mosaic[96:160], 31)
        for i, k in enumerate(BANNER):
            emit(k, bn[:, i * 32 * f:(i + 1) * 32 * f])
        print('DD2 banner')

    # 3. buttons, grouped by size for the socket fit
    groups = collections.defaultdict(list)
    # (every button of a size takes part in the socket fit and the brightness
    # reference, also with --only, so a partial run matches the others)
    for pre, kind in BUTTONS.items():
        k = key(pre)
        if k:
            groups[ref[k][0].shape[:2]].append((k, kind))
    for shape, items in groups.items():
        if not any(want(k) for k, _ in items):
            continue
        imgs = [ref[k][0] for k, _ in items]
        sock = FIXED_SOCKET.get(shape) or fit_socket(imgs)
        cx, cy, r = sock
        h, w = shape
        yy, xx = np.mgrid[0:h, 0:w]
        inner = np.hypot(xx + 0.5 - cx, yy + 0.5 - cy) < r * 0.75
        lum = [luma(im[..., :3])[inner].mean() for im in imgs]
        top = max(lum)
        print(f'buttons {w}x{h}: {len(items)}, socket {cx:.1f},{cy:.1f} r {r:.1f}')
        for (k, kind), L in zip(items, lum):
            if not want(k):
                continue
            br = 1.0 if L > top * 0.8 or k[:8] in FULL_BRIGHT else max(0.35, L / top)
            emit(k, button(w, h, f, sock, kind, br, seed=hash(k) & 0xffff))

    # 4. glyphs and cards
    for pre, (kind, col) in FACE.items():
        k = key(pre)
        if k and want(k):
            emit(k, face_button(f, kind, col))
            save(os.path.join(args.out, f'{k}@xbox.png'), xbox_button(f, kind))
    face_col = {kind: col for kind, col in FACE.values()}
    for pre, kind in NEGCON_FACE.items():
        k = key(pre)
        if k and want(k):
            emit(k, face_button(f, kind, face_col[kind]))
            save(os.path.join(args.out, f'{k}@xbox.png'), xbox_button(f, kind))
    for pre in START_GLYPHS:
        k = key(pre)
        if k and want(k):
            emit(k, start_button(f, False))
            save(os.path.join(args.out, f'{k}@xbox.png'), start_button(f, True))
    for pre in RINGS:
        k = key(pre)
        if k and want(k):
            emit(k, ring(f, None, ref[k][0]))
    simple = {"c8d73af8": dpad, "e59b5003": lr_pads, "e1a5e1cd": corners, "74ac7642": red_cross,
              "462e4ff6": bar, "ed42bbb4": keyboard}
    for pre, fn in simple.items():
        k = key(pre)
        if k and want(k):
            emit(k, fn(f))
    k = key("0e76392d")
    if k and want(k):
        emit(k, plate(f, ref[k][0], 41))
    # race position markers: named images (the runtime finds the sprites itself,
    # they need nothing from the dump)
    if want('race_marker'):
        for rank in (1, 2, 3):
            save(os.path.join(args.out, f'race_marker{rank}.png'), race_marker(f, rank))
            written += 1
        print('race position markers')
    # Controller screen: pictures of an Xbox pad and a DualSense (named images)
    if want('ui_pad'):
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import hd_pads
        save(os.path.join(args.out, 'ui_pad_xbox.png'), hd_pads.xbox_pad(f))
        save(os.path.join(args.out, 'ui_pad_dualsense.png'), hd_pads.dualsense_pad(f))
        written += 2
        print('controller pictures')
    # track select: logo cards (256x128 and 128x64) and track photos (128x80),
    # all painted new by tools/hd_tracks.py, never upscaled from the dump
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import hd_tracks
    n_tr = 0
    for k in sorted(by_key):
        if want(k) and (k[:8] in hd_tracks.CARDS or k[:8] in hd_tracks.PHOTOS or k[:8] in hd_tracks.PHOTO_TRACK):
            img = hd_tracks.draw(k, ref[k][0].shape[1], f, args.shots, args.renders)
            if img is not None:
                emit(k, img)
                n_tr += 1
    if n_tr:
        print(f'track cards and photos: {n_tr}')

    # 5. everything else the game drew on a 2D screen (memory card pieces,
    # car select pieces, small labels): the filtering upscaler of
    # tools/hd_redraw.py, with the original colours (no refmean entry).
    if not args.no_upscale:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import hd_redraw
        n_up = 0
        for k, vs in sorted(by_key.items()):
            if k in emitted or k[:8] in SKIP or k[:8] in NO_UPSCALE or not want(k):
                continue
            if os.path.exists(os.path.join(args.out, f'{k}.png')):
                continue
            for i, (clut, p) in enumerate(vs):
                a = hd_redraw.load(p)
                big = a.shape[0] * a.shape[1] >= 128 * 64
                hd = hd_redraw.redraw(a, f, seed=300 + i, detail=0.6 if big else 0.3)
                name = f'{k}.png' if len(vs) == 1 or clut is None else f'{k}_{clut}.png'
                hd_redraw.save(os.path.join(args.out, name), hd)
                n_up += 1
            written += 1
        if n_up:
            print(f'{n_up} other images upscaled (hd_redraw)')

    if refmeans:
        path = os.path.join(args.out, 'refmean.txt')
        old = {}
        if os.path.exists(path):
            for line in open(path):
                p = line.split()
                if len(p) == 4:
                    old[p[0]] = p[1:]
        for k, m in refmeans.items():
            old[k] = [f'{v:.2f}' for v in m]
        with open(path, 'w') as fh:
            fh.write('# reference palette mean (0-255) of each image, for following palette fades\n')
            for k in sorted(old):
                fh.write(f'{k} {" ".join(old[k])}\n')
    print(f'{written} images written to {args.out}')


if __name__ == '__main__':
    main()
