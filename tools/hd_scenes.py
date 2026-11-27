"""Rendered track photos for the track-select screen: each track rebuilt as a
small 3D scene and ray-marched with modern lighting (sun and soft shadows,
sky light, distance haze, perspective clouds, bloom, filmic tone curve).

The layout and mood of every scene follow an HD screenshot of the real track
(road shape, walls, grandstands, rock, buildings, time of day), but nothing
is taken from the screenshots or the game's pixels: terrain, materials and
signs are procedural, and signs carry made-up names.

    py tools/hd_scenes.py <out folder> [--only pine_hills,...] [--size 1024x640]

Rendering runs on all CPU cores (rows are split between processes).
"""
import argparse
import math
import os
import sys
import time
from concurrent.futures import ProcessPoolExecutor

import numpy as np
from PIL import Image, ImageDraw, ImageFont

FONTS = os.path.join(os.environ.get('WINDIR', r'C:\Windows'), 'Fonts')
F32 = np.float32

# ------------------------------------------------------------------ noise


def _tile_up(base, n):
    g = base.shape[0]
    big = np.tile(base, (3, 3))
    im = Image.fromarray(big.astype(np.float32), 'F').resize((3 * n, 3 * n), Image.BICUBIC)
    return np.asarray(im, np.float32)[n:2 * n, n:2 * n]


def make_noise(n=512, seed=0, octaves=7, gain=0.5):
    rng = np.random.default_rng(seed)
    out = np.zeros((n, n), np.float32)
    amp, tot = 1.0, 0.0
    for o in range(octaves):
        g = 2 ** (o + 2)
        if g > n:
            break
        out += amp * _tile_up(rng.standard_normal((g, g)).astype(np.float32), n)
        tot += amp
        amp *= gain
    out /= tot
    return (out - out.mean()) / (out.std() + 1e-6)


class Tex:
    """Wrapping bilinear lookup of a square float texture, coords in texels."""

    def __init__(self, a):
        self.a = a.astype(np.float32)
        self.n = a.shape[0]

    def __call__(self, x, y):
        n = self.n
        x0f = np.floor(x)
        y0f = np.floor(y)
        fx = (x - x0f).astype(F32)
        fy = (y - y0f).astype(F32)
        x0 = x0f.astype(np.int64) % n
        y0 = y0f.astype(np.int64) % n
        x1 = (x0 + 1) % n
        y1 = (y0 + 1) % n
        a = self.a
        top = a[y0, x0] * (1 - fx) + a[y0, x1] * fx
        bot = a[y1, x0] * (1 - fx) + a[y1, x1] * fx
        return top * (1 - fy) + bot * fy


_NOISE = {}


def noise(seed=0):
    if seed not in _NOISE:
        _NOISE[seed] = Tex(make_noise(512, seed))
    return _NOISE[seed]


def fbm(x, z, scale, seed=0):
    """Smooth noise (std ~1) at world coords, features ~scale metres."""
    return noise(seed)(x / scale * 32.0, z / scale * 32.0)


def ridged(x, z, scale, seed=0):
    return 1.0 - np.abs(fbm(x, z, scale, seed))


def hash2(a, b, seed=0):
    a = a.astype(np.int64)
    b = b.astype(np.int64)
    h = (a * 73856093) ^ (b * 19349663) ^ (seed * 83492791)
    h = (h ^ (h >> 13)) * 1274126177
    h = h ^ (h >> 16)
    return ((h & 0xFFFFFF).astype(np.float32)) / float(0xFFFFFF)


def smooth(t):
    t = np.clip(t, 0, 1)
    return t * t * (3 - 2 * t)


def mix(a, b, t):
    t = np.asarray(t, F32)
    if t.ndim == 1:
        t = t[:, None]
    return a * (1 - t) + b * t


def col(*c):
    return np.array(c, F32)


def srgb(c):
    """sRGB 0..1 colour -> linear."""
    return np.array(c, F32) ** 2.2


# ------------------------------------------------------------ text signs


class Sign:
    """A text panel texture (linear rgb), sampled with s, v in 0..1."""

    def __init__(self, lines, bg, fg, w=1024, h=256, font='impact.ttf', stripe=None, italic=0.0):
        im = Image.new('RGB', (w, h), tuple(int(c * 255) for c in bg))
        d = ImageDraw.Draw(im)
        if stripe is not None:
            d.rectangle([0, int(h * 0.82), w, h], fill=tuple(int(c * 255) for c in stripe))
        n = len(lines)
        for i, ln in enumerate(lines):
            txt, scale = ln if isinstance(ln, tuple) else (ln, 1.0)
            size = int(h / n * 0.78 * scale)
            ft = ImageFont.truetype(os.path.join(FONTS, font), size)
            l, t, r, b = d.textbbox((0, 0), txt, font=ft)
            if r - l > w * 0.9:
                size = int(size * w * 0.9 / (r - l))
                ft = ImageFont.truetype(os.path.join(FONTS, font), size)
                l, t, r, b = d.textbbox((0, 0), txt, font=ft)
            cy = h / n * (i + 0.5) - (h * 0.06 if stripe is not None else 0)
            d.text(((w - (r - l)) / 2 - l, cy - (b - t) / 2 - t), txt, font=ft,
                   fill=tuple(int(c * 255) for c in fg))
        if italic:
            im = im.transform(im.size, Image.AFFINE, (1, italic, -italic * h / 2, 0, 1, 0), Image.BICUBIC,
                              fillcolor=tuple(int(c * 255) for c in bg))
        self.a = (np.asarray(im, np.float32) / 255.0) ** 2.2
        self.h, self.w = self.a.shape[:2]

    def __call__(self, s, v):
        x = np.clip((s * (self.w - 1)).astype(np.int64), 0, self.w - 1)
        y = np.clip(((1 - v) * (self.h - 1)).astype(np.int64), 0, self.h - 1)
        return self.a[y, x]


# ------------------------------------------------------------- the scene


class Box:
    """Axis-aligned box drawn analytically (overhangs: decks, gantries,
    roofs, signs). mat(X, Y, Z, nx, ny, nz) -> albedo (N,3), spec (N,),
    emissive (N,3) or None."""

    def __init__(self, lo, hi, mat, shadow=True):
        self.lo = np.array(lo, F32)
        self.hi = np.array(hi, F32)
        self.mat = mat
        self.shadow = shadow

    def hit(self, o, d):
        inv = 1.0 / np.where(np.abs(d) < 1e-6, 1e-6, d)
        t0 = (self.lo[None] - o) * inv
        t1 = (self.hi[None] - o) * inv
        tn = np.minimum(t0, t1)
        tf = np.maximum(t0, t1)
        tnear = tn.max(1)
        tfar = tf.min(1)
        ok = (tfar >= np.maximum(tnear, 0)) & (tnear > 0)
        axis = tn.argmax(1)
        return np.where(ok, tnear, np.inf), axis


class Scene:
    # camera
    cam = (0.0, 2.6, 0.0)
    yaw = 0.0            # radians, + turns right
    pitch = -0.02
    fov = 72.0           # horizontal degrees
    # light
    sun = (-0.3, 0.3, 1.0)
    sun_col = (3.2, 2.9, 2.5)
    sky_zen = (0.25, 0.45, 0.85)
    sky_hor = (0.75, 0.82, 0.90)
    ambient = 0.9
    fog = 0.0016
    fog_col = None       # defaults to horizon colour
    clouds = 0.5         # coverage 0..1
    cloud_h = 900.0
    cloud_scale = 420.0
    cloud_lit = (1.4, 1.35, 1.3)
    cloud_dark = (0.45, 0.48, 0.55)
    stars = 0.0
    exposure = 1.0
    hmax = 400.0
    tmax = 4000.0
    grade = dict(sat=1.05, contrast=1.05, lift=(0, 0, 0), gain=(1, 1, 1))
    lights = []          # night point lights: (x, y, z, (r, g, b))
    boxes = []

    def centre(self, Z):
        return np.zeros_like(Z)

    def elev(self, Z):
        return np.zeros_like(Z)

    def height(self, X, Z, ids=False):
        raise NotImplementedError

    def material(self, X, Y, Z, n, idv, t):
        raise NotImplementedError

    # --------------------------------------------------------------- sky

    def L(self):
        v = np.array(self.sun, F32)
        return v / np.linalg.norm(v)

    def sky(self, o, d):
        L = self.L()
        dy = d[:, 1]
        up = np.clip(dy, 0, 1) ** 0.45
        c = mix(col(*self.sky_hor), col(*self.sky_zen), up)
        below = dy < 0
        c[below] = col(*self.sky_hor) * 0.9
        mu = np.clip(d @ L, 0, 1)
        sc = col(*self.sun_col)
        c += sc[None] * (0.03 * mu[:, None] ** 4 + 0.12 * mu[:, None] ** 32 + 0.6 * mu[:, None] ** 400)
        disc = smooth((mu - 0.99965) / 0.0002)
        c += sc[None] * disc[:, None] * 12.0
        if self.stars:
            h = hash2(np.floor(d[:, 0] * 900), np.floor(d[:, 2] * 900 + d[:, 1] * 900), 7)
            c += (h > 0.9985)[:, None] * col(0.9, 0.9, 1.0) * self.stars * (dy > 0.05)[:, None]
        if self.clouds > 0:
            m = dy > 0.004
            tc = (self.cloud_h - o[m, 1]) / dy[m]
            X = o[m, 0] + d[m, 0] * tc
            Z = o[m, 2] + d[m, 2] * tc
            s = self.cloud_scale
            n1 = fbm(X, Z * 1.6, s, 11) + 0.45 * fbm(X, Z * 1.6, s * 0.22, 12)
            cov = (0.5 - self.clouds) * 2.5
            den = smooth((n1 - cov) / 0.7)
            off = 0.06 * s
            n2 = fbm(X + L[0] * off, (Z + L[2] * off) * 1.6, s, 11) + 0.45 * fbm(X + L[0] * off, (Z + L[2] * off) * 1.6, s * 0.22, 12)
            den2 = smooth((n2 - cov) / 0.7)
            lit = np.clip(1.0 - (den2 - den) * 2.5 - den * 0.35, 0, 1.2)
            cc = mix(col(*self.cloud_dark), col(*self.cloud_lit), lit)
            # silver lining toward the sun
            cc += sc[None] * (mu[m] ** 12)[:, None] * (1 - den)[:, None] * 0.6
            fade = np.exp(-tc / 9000.0)
            a = (den * fade)[:, None]
            c[m] = c[m] * (1 - a) + cc * a
        return c

    # ----------------------------------------------------------- marching

    def H(self, X, Z):
        return self.height(X, Z)

    def march(self, o, d, tmin=0.3):
        N = d.shape[0]
        t = np.full(N, tmin, F32)
        tp = t.copy()
        hit = np.zeros(N, bool)
        idx = np.arange(N)
        for _ in range(520):
            if idx.size == 0:
                break
            tt = t[idx]
            X = o[idx, 0] + d[idx, 0] * tt
            Y = o[idx, 1] + d[idx, 1] * tt
            Z = o[idx, 2] + d[idx, 2] * tt
            h = self.H(X, Z)
            dd = Y - h
            neg = dd < 0
            hit[idx[neg]] = True
            out = (tt > self.tmax) | ((Y > self.hmax) & (d[idx, 1] > 0))
            keep = ~neg & ~out
            k = idx[keep]
            tp[k] = tt[keep]
            step = np.clip(dd[keep] * 0.42, 0.03 + 0.0015 * tt[keep], 0.6 + 0.025 * tt[keep])
            t[k] = tt[keep] + step
            idx = k
        hi = np.where(hit)[0]
        a, b = tp[hi], t[hi]
        for _ in range(8):
            m = (a + b) * 0.5
            X = o[hi, 0] + d[hi, 0] * m
            Y = o[hi, 1] + d[hi, 1] * m
            Z = o[hi, 2] + d[hi, 2] * m
            neg = Y - self.H(X, Z) < 0
            b = np.where(neg, m, b)
            a = np.where(neg, a, m)
        t[hi] = b
        t[~hit] = np.inf
        return t

    def shadow(self, p, L, n):
        N = p.shape[0]
        o = p + n * 0.06 + L[None] * 0.05
        res = np.ones(N, F32)
        s = np.full(N, 0.1, F32)
        idx = np.arange(N)
        for _ in range(64):
            if idx.size == 0:
                break
            ss = s[idx]
            X = o[idx, 0] + L[0] * ss
            Y = o[idx, 1] + L[1] * ss
            Z = o[idx, 2] + L[2] * ss
            dd = Y - self.H(X, Z)
            res[idx] = np.minimum(res[idx], np.clip(10.0 * dd / ss, 0, 1))
            go = (dd > 0) & (ss < 600) & (Y < self.hmax)
            res[idx[dd <= 0]] = 0
            s[idx] = ss + np.clip(dd * 0.5, 0.08, 1.0 + 0.15 * ss)
            idx = idx[go]
        for b in self.boxes:
            if b.shadow:
                tb, _ = b.hit(o, np.broadcast_to(L, o.shape))
                res = np.where(np.isfinite(tb), res * 0.0, res)
        return smooth(res)

    # ------------------------------------------------------------ render

    def rays(self, W, H, y0, y1):
        f = 0.5 * W / math.tan(math.radians(self.fov) / 2)
        ys, xs = np.mgrid[y0:y1, 0:W].astype(F32)
        px = (xs + 0.5 - W / 2) / f
        py = -(ys + 0.5 - H / 2) / f
        cy, sy = math.cos(self.yaw), math.sin(self.yaw)
        cp, sp = math.cos(self.pitch), math.sin(self.pitch)
        fwd = np.array([sy * cp, sp, cy * cp], F32)
        right = np.array([cy, 0, -sy], F32)
        up = np.array([-sy * sp, cp, -cy * sp], F32)
        d = px.reshape(-1, 1) * right + py.reshape(-1, 1) * up + fwd
        d /= np.linalg.norm(d, axis=1, keepdims=True)
        o = np.broadcast_to(np.array(self.cam, F32), d.shape).copy()
        return o, d.astype(F32)

    def shade(self, o, d):
        N = d.shape[0]
        L = self.L()
        t = self.march(o, d)
        # boxes
        best_box = np.full(N, -1)
        axes = np.zeros(N, np.int64)
        for i, b in enumerate(self.boxes):
            tb, ax = b.hit(o, d)
            closer = tb < t
            t = np.where(closer, tb, t)
            best_box = np.where(closer, i, best_box)
            axes = np.where(closer, ax, axes)
        out = self.sky(o, d)
        fogc = col(*(self.fog_col or self.sky_hor))
        hitm = np.isfinite(t)
        if not hitm.any():
            return out
        hi = np.where(hitm)[0]
        th = t[hi]
        p = o[hi] + d[hi] * th[:, None]
        X, Y, Z = p[:, 0], p[:, 1], p[:, 2]
        # terrain normals
        e = 0.03 + 0.0012 * th
        hx = (self.H(X + e, Z) - self.H(X - e, Z)) / (2 * e)
        hz = (self.H(X, Z + e) - self.H(X, Z - e)) / (2 * e)
        n = np.stack([-hx, np.ones_like(hx), -hz], 1)
        n /= np.linalg.norm(n, axis=1, keepdims=True)
        alb = np.zeros((hi.size, 3), F32)
        spec = np.zeros(hi.size, F32)
        emis = np.zeros((hi.size, 3), F32)
        bb = best_box[hi]
        terr = bb < 0
        if terr.any():
            _, idv = self.height(X[terr], Z[terr], ids=True)
            a, s_, e_ = self.material(X[terr], Y[terr], Z[terr], n[terr], idv, th[terr])
            alb[terr], spec[terr] = a, s_
            if e_ is not None:
                emis[terr] = e_
        for i, b in enumerate(self.boxes):
            m = bb == i
            if not m.any():
                continue
            ax = axes[hi][m]
            nn = np.zeros((m.sum(), 3), F32)
            sgn = -np.sign(d[hi][m][np.arange(m.sum()), ax])
            nn[np.arange(m.sum()), ax] = sgn
            n[m] = nn
            a, s_, e_ = b.mat(X[m], Y[m], Z[m], nn[:, 0], nn[:, 1], nn[:, 2])
            alb[m], spec[m] = a, s_
            if e_ is not None:
                emis[m] = e_
        sh = self.shadow(p, L, n)
        ndl = np.clip(n @ L, 0, 1)
        sky_amb = mix(col(*self.sky_hor), col(*self.sky_zen), 0.5) * self.ambient
        sky_amb = sky_amb * 0.6 + sky_amb.mean() * 0.4          # less tinted sky light
        # cheap AO from the heightfield around the point
        r = 1.2 + 0.004 * th
        h0 = self.H(X, Z)
        occ = 0
        for ax_, az_ in ((1, 0), (-1, 0), (0, 1), (0, -1)):
            occ = occ + np.clip(self.H(X + ax_ * r, Z + az_ * r) - h0, 0, r) / r
        ao = np.clip(1 - occ * 0.22, 0.25, 1)
        amb = sky_amb[None] * (0.55 + 0.45 * n[:, 1:2]) * ao[:, None]
        bounce = col(*self.sky_hor)[None] * 0.12 * (1 - n[:, 1:2]) * ao[:, None]
        direct = col(*self.sun_col)[None] * (ndl * sh)[:, None]
        c = alb * (direct + amb + bounce)
        # specular (sun + sky reflection)
        v = -d[hi]
        hv = L[None] + v
        hv /= np.linalg.norm(hv, axis=1, keepdims=True)
        nh = np.clip((n * hv).sum(1), 0, 1)
        c += col(*self.sun_col)[None] * (spec * nh ** 60 * sh * 2.0)[:, None]
        fres = (1 - np.clip((n * v).sum(1), 0, 1)) ** 5
        c += sky_amb[None] * (spec * fres * 0.22)[:, None]
        # night lights
        for lx, ly, lz, lc in self.lights:
            lp = np.array([lx, ly, lz], F32)
            dv = lp[None] - p
            dist2 = (dv ** 2).sum(1) + 1.0
            ld = dv / np.sqrt(dist2)[:, None]
            c += alb * col(*lc)[None] * (np.clip((n * ld).sum(1), 0, 1) / dist2)[:, None] * 60.0
            hl = ld + v
            hl /= np.linalg.norm(hl, axis=1, keepdims=True)
            c += col(*lc)[None] * (spec * np.clip((n * hl).sum(1), 0, 1) ** 40 / dist2 * 120)[:, None]
        c += emis
        # aerial perspective: haze by distance, sun-lit in-scatter
        mu = np.clip(d[hi] @ L, 0, 1)
        fogk = 1 - np.exp(-th * self.fog * np.exp(-np.maximum(Y - self.cam[1], 0) * 0.004))
        fcol = fogc[None] + col(*self.sun_col)[None] * (0.25 * mu ** 8)[:, None]
        c = c * (1 - fogk[:, None]) + fcol * fogk[:, None]
        out[hi] = c
        return out

    def render_rows(self, W, H, y0, y1):
        o, d = self.rays(W, H, y0, y1)
        c = self.shade(o, d)
        # point-light glows (lamps): drawn as sprites in post via self.lights
        return c.reshape(y1 - y0, W, 3)


# ------------------------------------------------------------ materials


def ground_mix(X, Z, a, b, scale, seed, bias=0.0):
    t = smooth(fbm(X, Z, scale, seed) * 0.6 + 0.5 + bias)[:, None]
    return a[None] * (1 - t) + b[None] * t


def asphalt(X, Z, u, t, base=0.16, lines=(), dash=None, half=8.0):
    n = fbm(X, Z, 3, 21) * 0.5 + fbm(X, Z, 0.4, 22) * 0.5
    big = fbm(X, Z, 40, 23)
    v = base * (1 + 0.10 * n + 0.08 * big)
    c = np.stack([v, v, v * 1.04], 1)
    # rubbered racing line, oil stains
    rl = np.exp(-((u - 0.3 * half * np.sin(Z / 90.0)) / (half * 0.35)) ** 2)
    c *= (1 - 0.30 * rl)[:, None]
    stain = smooth((fbm(X, Z, 6, 24) - 1.2) * 2)
    c *= (1 - 0.35 * stain)[:, None]
    # tyre marks
    tm = smooth(1 - np.abs(np.sin((u + 0.2 * fbm(X, Z, 30, 25)) * 3.0)) * 6) * smooth((fbm(X, Z, 20, 26) - 0.4) * 2)
    c *= (1 - 0.25 * tm)[:, None]
    for lu, w in lines:
        m = smooth((w - np.abs(u - lu)) / 0.03)
        if dash:
            per, ln = dash
            m *= smooth((ln - np.mod(Z, per)) / 0.2)
        c = c * (1 - m[:, None]) + col(0.75, 0.75, 0.72)[None] * m[:, None]
    return c


def crowd(X, Y, Z, row, t):
    seat = np.floor(Z / 0.55)
    h1 = hash2(row, seat, 3)
    h2 = hash2(row, seat, 4)
    h3 = hash2(row, seat, 5)
    pal = np.array([[0.55, 0.1, 0.08], [0.1, 0.2, 0.5], [0.7, 0.7, 0.68], [0.15, 0.15, 0.15], [0.6, 0.45, 0.1],
                    [0.2, 0.4, 0.15], [0.45, 0.3, 0.22], [0.75, 0.55, 0.4]], F32)
    shirt = pal[(h1 * 8).astype(np.int64) % 8] * 0.6 + 0.12
    skin = mix(col(0.55, 0.38, 0.28), col(0.25, 0.15, 0.1), h3)
    occ = h2 > 0.12
    seatc = col(0.28, 0.3, 0.34)
    c = np.where(occ[:, None], mix(shirt, skin, 0.25), seatc[None])
    far = smooth(t / 110.0)[:, None] * 0.85
    riser = (np.mod(Y, 0.55) < 0.22)[:, None]
    c = np.where(riser, c * 0.45, c)
    return c * (1 - far) + col(0.30, 0.27, 0.26)[None] * far


def rock_col(X, Y, Z, a, b, strata=1.0, seed=31):
    n = fbm(X + Y * 0.3, Z, 8, seed) * 0.6 + fbm(X, Z + Y, 1.5, seed + 1) * 0.4
    band = np.sin(Y * 1.3 + fbm(X, Z, 25, seed + 2) * 2.0) * strata
    tt = smooth(0.5 + 0.25 * n + 0.18 * band)[:, None]
    return a[None] * (1 - tt) + b[None] * tt


def foliage(X, Y, Z, dark, light, seed=41):
    n = fbm(X * 2 + Y, Z * 2 - Y, 2, seed)
    return mix(dark[None], light[None], smooth(0.5 + 0.35 * n + 0.04 * Y)[:, None])


def trees(u, Z, cell, dens, hgt, kind, seed, Ymin=None):
    """Height of a forest of pines ('pine', cones) or broadleaf trees
    ('leaf', spherical crowns) on a jittered grid; 0 where no tree."""
    cu = np.floor(u / cell)
    cz = np.floor(Z / cell)
    exist = hash2(cu, cz, seed) < dens
    jx = (hash2(cu, cz, seed + 1) - 0.5) * cell * 0.5
    jz = (hash2(cu, cz, seed + 2) - 0.5) * cell * 0.5
    hs = hgt * (0.7 + 0.6 * hash2(cu, cz, seed + 3))
    du = u - (cu + 0.5) * cell - jx
    dz = Z - (cz + 0.5) * cell - jz
    r = np.sqrt(du * du + dz * dz)
    if kind == 'pine':
        R = hs * 0.28
        # layered branches: sawtooth along the height
        h = hs * (1 - r / R)
        h = h + np.sin(h * 2.2) * 0.25 * hs / 10 + 0.4 * fbm(u * 4, Z * 4, 3, seed + 4) * (r / R)
        h = np.where(r < R, h + hs * 0.08, 0)
    else:
        R = hs * 0.42
        crown = np.sqrt(np.clip(R * R - r * r, 0, None)) * 0.9
        crown = crown * (1 + 0.25 * fbm(u * 3, Z * 3, 4, seed + 4)) + 0.3 * fbm(u, Z, 0.8, seed + 5)
        h = np.where(r < R, hs * 0.45 + crown, 0)
    return np.where(exist, np.maximum(h, 0), 0)


def stand(s, rows, depth=0.9, rise=0.5):
    """Stepped grandstand: height above its base at distance s from the
    front; row index."""
    row = np.floor(s / depth)
    h = np.where((s >= 0) & (row < rows), 0.6 + row * rise + 0.25, 0)
    return h, row


# ------------------------------------------------------------- the tracks
# (all lengths in metres, camera behind the car at ~2.6 m)


class PineHills(Scene):
    name = 'pine_hills'
    cam = (0.0, 2.8, 0.0)
    pitch = 0.03
    sun = (-0.55, 0.22, 1.0)
    sun_col = (3.4, 2.6, 1.7)
    sky_zen = (0.22, 0.30, 0.45)
    sky_hor = (0.82, 0.62, 0.42)
    ambient = 0.75
    fog = 0.0009
    fog_col = (0.92, 0.74, 0.55)
    clouds = 0.66
    cloud_h = 650
    cloud_lit = (2.2, 1.7, 1.15)
    cloud_dark = (0.30, 0.26, 0.28)
    hmax = 140
    grade = dict(sat=1.15, contrast=1.15, lift=(0.0, -0.005, -0.01), gain=(1.03, 1.0, 0.95))
    half = 8.5

    def __init__(self):
        self.sign = Sign([('PINE HILLS', 1.0), ('RACEWAY', 0.6)], (0.93, 0.93, 0.92), (0.05, 0.35, 0.45),
                         font='bahnschrift.ttf', stripe=(0.1, 0.4, 0.2))
        z0 = 120.0
        white = lambda X, Y, Z, nx, ny, nz: (np.full((X.size, 3), 0.55, F32), np.full(X.size, 0.2, F32), None)

        def banner(X, Y, Z, nx, ny, nz):
            xc = float(self.centre(np.array([z0], F32))[0])
            s = (X - (xc - 13)) / 26.0
            v = (Y - 6.0) / 3.2
            c = self.sign(np.clip(s, 0, 1), np.clip(v, 0, 1))
            front = nz < -0.5
            c = np.where(front[:, None], c, 0.5)
            return c * 0.9, np.full(X.size, 0.15, F32), None
        xc = float(self.centre(np.array([z0], F32))[0])
        self.boxes = [Box((xc - 13, 6.0, z0), (xc + 13, 9.2, z0 + 1.0), banner),
                      Box((xc - 13.5, 0, z0), (xc - 12.7, 9.2, z0 + 0.8), white),
                      Box((xc + 12.7, 0, z0), (xc + 13.5, 9.2, z0 + 0.8), white)]

    def centre(self, Z):
        return 18 * np.sin(Z / 520.0) - 3 * np.sin(Z / 140.0) * smooth(Z / 200)

    def height(self, X, Z, ids=False):
        u = X - self.centre(Z)
        h = np.zeros_like(u)
        idv = np.zeros(u.shape, np.int8)              # 0 road
        a = np.abs(u)
        sh = a > self.half
        idv[sh] = 1                                    # verge
        wl = (u < -11) & (u > -11.5)
        wr = (u > 10.5) & (u < 11.0)
        h = np.where(wl | wr, 1.1, h)
        idv[wl | wr] = 2                               # walls
        # left: rising grassy hill with trees
        L = u < -11.5
        s = -u - 11.5
        hill = s * 0.28 + 6 * smooth(s / 40) * (fbm(u, Z, 120, 1) * 0.5 + 1) + 2 * fbm(u, Z, 25, 2)
        hill = np.maximum(hill, 0)
        tr = trees(u, Z, 9, 0.30, 9, 'leaf', 5) * smooth((s - 6) / 4)
        pn = trees(u, Z, 7, 0.25, 13, 'pine', 9) * smooth((s - 10) / 4)
        tv = np.maximum(tr, pn)
        h = np.where(L, hill + tv, h)
        idv[L] = np.where(tv[L] > 0.3, 4, 3)
        # right: grandstand, then back to the trees
        R = u > 11
        st, row = stand(u - 11.5, 34, 0.95, 0.55)
        back = u > 11.5 + 34 * 0.95
        hr = np.where(back, 2 + trees(u, Z, 8, 0.5, 14, 'pine', 13), st)
        h = np.where(R, np.maximum(hr, np.where(wr, 1.1, 0)), h)
        idv[R & ~wr & ~back & (st > 0)] = 5
        idv[R & back] = np.where(hr[R & back] > 2.3, 4, 3)
        # far treeline across the horizon
        far = smooth((Z - 500) / 200)
        ftr = trees(u, Z, 6, 0.8, 18, 'pine', 17) * far * (a > 14)
        add = ftr > h
        h = np.maximum(h, ftr)
        idv[add & (ftr > 0.5)] = 4
        if ids:
            return h + self.elev(Z), idv
        return h + self.elev(Z)

    def elev(self, Z):
        return 4 * np.sin(Z / 260.0) * smooth(Z / 300)

    def material(self, X, Y, Z, n, idv, t):
        u = X - self.centre(Z)
        N = X.size
        alb = np.zeros((N, 3), F32)
        spec = np.zeros(N, F32)
        m = idv == 0
        alb[m] = asphalt(X[m], Z[m], u[m], t[m], 0.17, lines=((-self.half + 0.4, 0.12), (self.half - 0.4, 0.12)),
                         half=self.half)
        spec[m] = 0.35
        m = idv == 1
        alb[m] = ground_mix(X[m], Z[m], col(0.30, 0.22, 0.10), col(0.20, 0.25, 0.07), 4, 3)
        m = idv == 2
        alb[m] = col(0.42, 0.40, 0.36)[None] * (0.85 + 0.15 * fbm(X[m], Z[m] + Y[m] * 3, 2, 4))[:, None]
        spec[m] = 0.05
        m = idv == 3
        alb[m] = ground_mix(X[m], Z[m], col(0.14, 0.24, 0.04), col(0.32, 0.30, 0.08), 18, 6)
        m = idv == 4
        alb[m] = foliage(X[m], Y[m], Z[m], col(0.03, 0.07, 0.02), col(0.12, 0.20, 0.04))
        m = idv == 5
        st, row = stand(u[m] - 11.5, 34, 0.95, 0.55)
        alb[m] = crowd(X[m], Y[m], Z[m], row, t[m]) * 0.8
        return alb, spec, None


# ----------------------------------------------------------------- post


def aces(x):
    a, b, c, d, e = 2.51, 0.03, 2.43, 0.59, 0.14
    return np.clip((x * (a * x + b)) / (x * (c * x + d) + e), 0, 1)


def blur(img, r):
    if r < 1:
        return img
    im = img
    for _ in range(3):
        p = np.pad(im, ((r, r), (r, r), (0, 0)), mode='edge').astype(np.float64)
        c = np.cumsum(np.cumsum(p, 0), 1)
        c = np.pad(c, ((1, 0), (1, 0), (0, 0)))
        n = 2 * r + 1
        h, w = im.shape[:2]
        im = ((c[n:n + h, n:n + w] - c[:h, n:n + w] - c[n:n + h, :w] + c[:h, :w]) / (n * n)).astype(F32)
    return im


def post(sc, hdr, lamps=None):
    img = hdr * sc.exposure
    H, W = img.shape[:2]
    if lamps is not None:
        img = img + lamps
    bright = np.clip(img - 1.0, 0, 8)
    bloom = blur(bright, max(1, W // 300)) * 0.5 + blur(bright, max(2, W // 90)) * 0.35 + blur(bright, max(4, W // 30)) * 0.25
    img = img + bloom
    img = aces(img)
    g = sc.grade
    img = img ** (1 / 2.2)
    lum = (img * col(0.299, 0.587, 0.114)).sum(2, keepdims=True)
    img = lum + (img - lum) * g.get('sat', 1.0)
    img = (img - 0.5) * g.get('contrast', 1.0) + 0.5
    img = img * col(*g.get('gain', (1, 1, 1))) + col(*g.get('lift', (0, 0, 0)))
    yy, xx = np.mgrid[0:H, 0:W].astype(F32)
    r = np.hypot((xx - W / 2) / (W / 2), (yy - H / 2) / (H / 2))
    img *= (1 - 0.22 * smooth((r - 0.55) / 0.9))[..., None]
    rng = np.random.default_rng(1)
    img += (rng.standard_normal((H, W, 1)).astype(F32) * 0.008)
    return np.clip(img, 0, 1)


# ------------------------------------------------------------ driver

def facade(X, Y, Z, n, base, glass, seed, lit_p=0.0, lit=(2.5, 1.8, 0.9), wx=3.4, wy=3.3):
    """Building wall with a window grid, along the axis the wall runs."""
    along = np.where(np.abs(n[:, 0]) > np.abs(n[:, 2]), Z, X)
    fu = np.mod(along / wx, 1.0)
    fy = np.mod(Y / wy, 1.0)
    win = (fu > 0.18) & (fu < 0.82) & (fy > 0.28) & (fy < 0.85) & (Y > 2.5)
    cell = hash2(np.floor(along / wx), np.floor(Y / wy), seed)
    c = base[None] * (0.85 + 0.15 * fbm(along, Y * 4, 1.5, seed))[:, None]
    c = np.where(win[:, None], glass[None] * (0.7 + 0.6 * cell)[:, None], c)
    spec = np.where(win, 0.8, 0.05).astype(F32)
    e = np.zeros((X.size, 3), F32)
    if lit_p:
        on = win & (cell > 1 - lit_p)
        k = 0.6 + 0.8 * hash2(np.floor(along / wx), np.floor(Y / wy), seed + 9)
        e = np.where(on[:, None], col(*lit)[None] * k[:, None], 0).astype(F32)
    return c, spec, e


def flat(c, spec=0.1, e=None):
    def m(X, Y, Z, nx, ny, nz):
        return (np.broadcast_to(col(*c), (X.size, 3)).copy(), np.full(X.size, spec, F32),
                None if e is None else np.broadcast_to(col(*e), (X.size, 3)).copy())
    return m


def sign_mat(sign, axis, a0, a1, y0, y1, back=(0.25, 0.25, 0.27)):
    """Sign texture on the faces whose normal is along `axis` ('x' or 'z');
    the text runs from a0 to a1 along the other horizontal axis."""
    def m(X, Y, Z, nx, ny, nz):
        along = Z if axis == 'x' else X
        s = (along - a0) / (a1 - a0)
        v = (Y - y0) / (y1 - y0)
        face = (np.abs(nx) > 0.5) if axis == 'x' else (np.abs(nz) > 0.5)
        c = np.where(face[:, None], sign(np.clip(s, 0, 1), np.clip(v, 0, 1)), col(*back)[None])
        return c.astype(F32), np.full(X.size, 0.25, F32), None
    return m


class ChalkCanyon(Scene):
    name = 'chalk_canyon'
    cam = (0.0, 3.2, 0.0)
    pitch = 0.02
    sun = (0.6, 0.75, 0.25)
    sun_col = (2.6, 2.45, 2.2)
    sky_zen = (0.16, 0.36, 0.78)
    sky_hor = (0.62, 0.76, 0.90)
    ambient = 0.85
    fog = 0.0011
    clouds = 0.28
    cloud_lit = (1.6, 1.6, 1.65)
    cloud_dark = (0.55, 0.62, 0.75)
    hmax = 260
    grade = dict(sat=1.15, contrast=1.12, lift=(0, 0, 0), gain=(1.02, 1.0, 0.98))
    half = 4.6

    def __init__(self):
        white = flat((0.75, 0.75, 0.74), 0.2)
        glass = flat((0.08, 0.12, 0.16), 0.9)
        self.boxes = [Box((52, 20, 430), (56, 58, 434), white), Box((50, 52, 428), (58, 56, 436), glass),
                      Box((49.5, 56, 427.5), (58.5, 57, 436.5), white)]

    def centre(self, Z):
        return 10 * np.sin(Z / 70.0 - 0.4) * smooth((Z - 40) / 80) + 4 * smooth(Z / 200) * np.sin(Z / 33.0)

    def elev(self, Z):
        return -0.035 * Z + 3 * np.sin(Z / 90.0)

    def height(self, X, Z, ids=False):
        u = X - self.centre(Z)
        a = np.abs(u)
        e = self.elev(Z)
        idv = np.zeros(u.shape, np.int8)
        h = np.zeros_like(u)
        idv[a > self.half] = 1
        wall = (a > 5.0) & (a < 5.5)
        h = np.where(wall, 1.0, h)
        idv[wall] = 2
        s = a - 5.5
        rk = s * 1.6 + s * s * 0.03
        cap = 22 + 12 * ridged(X, Z, 60, 1) + 6 * fbm(X, Z, 14, 2)
        gul = np.abs(fbm(X * 0.5, Z * 3, 10, 7))
        rk = np.minimum(rk, cap) + (2.6 * fbm(X, Z, 5, 3) + 1.0 * fbm(X, Z, 1.4, 4) + 3 * gul) * smooth(s / 2)
        r = a > 5.5
        h = np.where(r, np.maximum(rk, 0), h)
        idv[r] = 3
        # mountain range far away (absolute height)
        mt = (60 + 120 * ridged(X, Z, 260, 5) + 30 * fbm(X, Z, 60, 6)) * smooth((Z - 380) / 300) - 30
        far = mt > h + e
        h = np.where(far, mt - e, h)
        idv[far] = 4
        h = h + e
        if ids:
            return h, idv
        return h

    def material(self, X, Y, Z, n, idv, t):
        u = X - self.centre(Z)
        N = X.size
        alb = np.zeros((N, 3), F32)
        spec = np.zeros(N, F32)
        m = idv == 0
        alb[m] = asphalt(X[m], Z[m], u[m], t[m], 0.17, lines=((0, 0.08),), dash=(9, 4), half=self.half)
        spec[m] = 0.15
        m = idv == 1
        alb[m] = col(0.42, 0.38, 0.32)
        m = idv == 2
        brick = np.mod(np.floor(Y[m] / 0.25) * 0.5 + Z[m] / 0.5, 1.0) < 0.92
        alb[m] = np.where(brick[:, None], col(0.42, 0.13, 0.08), col(0.5, 0.45, 0.4))
        m = idv == 3
        rc = rock_col(X[m], Y[m], Z[m], col(0.46, 0.33, 0.16), col(0.82, 0.70, 0.50), 0.8)
        up = smooth((n[m, 1] - 0.55) / 0.3)[:, None]       # chalky tops
        alb[m] = rc * (1 - up * 0.5) + col(0.78, 0.74, 0.64)[None] * up * 0.5
        m = idv == 4
        alb[m] = mix(col(0.16, 0.18, 0.12)[None], col(0.30, 0.28, 0.22)[None],
                     smooth(0.5 + 0.4 * fbm(X[m], Z[m], 30, 8)))
        return alb, spec, None


class Motorplex(Scene):
    name = 'motorplex'
    cam = (0.0, 2.8, 0.0)
    pitch = 0.04
    sun = (-0.12, 0.10, 1.0)
    sun_col = (3.4, 2.3, 1.9)
    sky_zen = (0.40, 0.34, 0.50)
    sky_hor = (0.98, 0.66, 0.58)
    ambient = 0.8
    fog = 0.0016
    fog_col = (0.92, 0.62, 0.55)
    clouds = 0.62
    cloud_h = 800
    cloud_lit = (2.3, 1.55, 1.35)
    cloud_dark = (0.42, 0.30, 0.38)
    hmax = 60
    grade = dict(sat=1.1, contrast=1.1, lift=(0.01, 0, 0.01), gain=(1.02, 0.98, 0.98))
    half = 12.0

    def __init__(self):
        sg = Sign([('MOTORPLEX', 1.0)], (0.92, 0.92, 0.9), (0.75, 0.06, 0.05), font='impact.ttf',
                  stripe=(0.65, 0.05, 0.04))
        sg2 = Sign([('SCA', 1.0), ('STOCK CAR RACING', 0.45)], (0.95, 0.95, 0.95), (0.08, 0.08, 0.1),
                   font='arialbi.ttf', w=512, h=768)
        dark = flat((0.2, 0.2, 0.2))
        self.boxes = [Box((-24, 2.5, 330), (-4, 9, 331), sign_mat(sg, 'z', -24, -4, 2.5, 9)),
                      Box((-23, 0, 330.2), (-22.4, 2.5, 330.8), dark),
                      Box((-5.6, 0, 330.2), (-5.0, 2.5, 330.8), dark),
                      Box((16.5, 2, 70), (17, 14, 84), sign_mat(sg2, 'x', 84, 70, 2, 14)),
                      # stand roof on the left, shading the top rows
                      Box((-46, 19.5, -10), (-26, 20.3, 150), flat((0.22, 0.22, 0.24), 0.2))]

    def centre(self, Z):
        return -0.0006 * np.maximum(Z - 140, 0) ** 2

    def height(self, X, Z, ids=False):
        u = X - self.centre(Z)
        idv = np.zeros(u.shape, np.int8)
        h = np.zeros_like(u)
        kr = (u > self.half - 1.0) & (u < self.half + 0.3)
        idv[kr] = 5
        v = (u < -self.half) | (u > self.half + 0.3)
        idv[v] = 1
        wl = (u < -13) & (u > -13.5)
        wr = (u > 13.5) & (u < 14)
        h = np.where(wl | wr, 1.2, h)
        idv[wl | wr] = 2
        st, row = stand(-u - 14, 30, 0.95, 0.6)
        L = u < -14
        h = np.where(L, st, h)
        idv[L & (st > 0)] = 3
        b = (u > 20) & (u < 48) & (Z > 30) & (Z < 270)
        bh = 24 + 4 * (np.mod(np.floor(Z / 40), 2))
        h = np.where(b, bh, h)
        idv[b] = 4
        tr = trees(u, Z, 10, 0.45, 12, 'leaf', 21) * smooth((Z - 200) / 50) * (np.abs(u) > 16) * ~b
        add = tr > h
        h = np.maximum(h, tr)
        idv[add & (tr > 0.3)] = 6
        if ids:
            return h, idv
        return h

    def material(self, X, Y, Z, n, idv, t):
        u = X - self.centre(Z)
        N = X.size
        alb = np.zeros((N, 3), F32)
        spec = np.zeros(N, F32)
        m = idv == 0
        a = asphalt(X[m], Z[m], u[m], t[m], 0.22, lines=((-self.half + 0.4, 0.12),), half=self.half)
        chk = (Z[m] > 26) & (Z[m] < 29.5)
        ck = np.mod(np.floor(u[m] / 0.9) + np.floor(Z[m] / 0.9), 2) == 0
        alb[m] = np.where((chk & ck)[:, None], col(0.75, 0.75, 0.72), a)
        spec[m] = 0.12
        m = idv == 1
        alb[m] = ground_mix(X[m], Z[m], col(0.25, 0.20, 0.10), col(0.16, 0.20, 0.07), 6, 5)
        m = idv == 2
        alb[m] = np.where((Y[m] < 0.6)[:, None], col(0.45, 0.04, 0.04), col(0.45, 0.43, 0.40))
        m = idv == 3
        st, row = stand(-u[m] - 14, 30, 0.95, 0.6)
        alb[m] = crowd(X[m], Y[m], Z[m], row, t[m]) * 0.8
        m = idv == 4
        c, s_, _ = facade(X[m], Y[m], Z[m], n[m], col(0.40, 0.16, 0.10), col(0.10, 0.12, 0.16), 31)
        roof = n[m, 1] > 0.7
        alb[m] = np.where(roof[:, None], col(0.25, 0.24, 0.24), c)
        spec[m] = np.where(roof, 0.1, s_ * 0.4)
        m = idv == 5
        alb[m] = np.where((np.mod(Z[m], 4) < 2)[:, None], col(0.7, 0.05, 0.04), col(0.8, 0.8, 0.78))
        m = idv == 6
        alb[m] = foliage(X[m], Y[m], Z[m], col(0.04, 0.09, 0.03), col(0.16, 0.24, 0.06))
        return alb, spec, None


class CCR(Scene):
    name = 'ccr'
    cam = (0.0, 2.8, 0.0)
    pitch = 0.05
    sun = (-0.35, 0.75, -0.45)
    sun_col = (3.2, 3.0, 2.7)
    sky_zen = (0.18, 0.38, 0.75)
    sky_hor = (0.70, 0.80, 0.88)
    ambient = 0.9
    fog = 0.0009
    clouds = 0.55
    cloud_h = 1000
    cloud_lit = (1.9, 1.9, 1.95)
    cloud_dark = (0.50, 0.56, 0.66)
    hmax = 60
    grade = dict(sat=1.12, contrast=1.1, lift=(0, 0, 0), gain=(1, 1, 1))
    half = 13.0

    def __init__(self):
        pink = flat((0.62, 0.46, 0.46), 0.1)

        def top(X, Y, Z, nx, ny, nz):
            band = (Y > 25.5) & (Y < 28.5) & (np.abs(ny) < 0.5)
            fr = np.mod(X / 2.0, 1) < 0.08
            c = np.where(band[:, None], np.where(fr[:, None], col(0.3, 0.3, 0.3), col(0.06, 0.08, 0.12)),
                         col(0.62, 0.46, 0.46))
            return c.astype(F32), np.where(band, 0.9, 0.1).astype(F32), None
        self.boxes = [Box((30, 0, 230), (34, 24, 234), pink), Box((44, 0, 232), (47, 30, 248), pink),
                      Box((8, 24, 226), (46, 31, 248), top)]

    def centre(self, Z):
        return -0.00004 * np.maximum(Z - 300, 0) ** 2

    def height(self, X, Z, ids=False):
        u = X - self.centre(Z)
        a = np.abs(u)
        idv = np.zeros(u.shape, np.int8)
        h = np.zeros_like(u)
        idv[a > self.half] = 1
        w = (a > 17) & (a < 17.4)
        h = np.where(w, 1.3, h)
        idv[w] = 2
        st, row = stand(a - 17.6, 42, 0.9, 0.55)
        s = a > 17.4
        h = np.where(s, st, h)
        idv[s & (st > 0)] = 3
        bk = s & (st == 0) & (a > 30)
        h = np.where(bk, 6, h)
        idv[bk] = 4
        if ids:
            return h, idv
        return h

    def material(self, X, Y, Z, n, idv, t):
        u = X - self.centre(Z)
        N = X.size
        alb = np.zeros((N, 3), F32)
        spec = np.zeros(N, F32)
        m = idv == 0
        alb[m] = asphalt(X[m], Z[m], u[m], t[m], 0.085, lines=((-self.half + 0.5, 0.12), (self.half - 0.5, 0.12)),
                         half=self.half)
        spec[m] = 0.15
        m = idv == 1
        g = ground_mix(X[m], Z[m], col(0.10, 0.22, 0.05), col(0.18, 0.30, 0.08), 8, 7)
        alb[m] = g * np.where(np.mod(Z[m], 16) < 8, 1.0, 0.85)[:, None]      # mown stripes
        m = idv == 2
        pal = np.array([[0.6, 0.05, 0.05], [0.05, 0.12, 0.45], [0.8, 0.8, 0.78], [0.85, 0.55, 0.05],
                        [0.1, 0.1, 0.1], [0.1, 0.35, 0.15]], F32)
        alb[m] = pal[(hash2(np.floor(Z[m] / 9), np.sign(u[m]), 2) * 6).astype(np.int64) % 6]
        spec[m] = 0.2
        m = idv == 3
        st, row = stand(np.abs(u[m]) - 17.6, 42, 0.9, 0.55)
        alb[m] = crowd(X[m], Y[m], Z[m], row, t[m]) * 0.8
        m = idv == 4
        alb[m] = col(0.3, 0.3, 0.3)
        return alb, spec, None


class BlackSail(Scene):
    name = 'black_sail'
    cam = (0.0, 2.8, 0.0)
    pitch = 0.07
    sun = (0.2, 0.6, 0.4)
    sun_col = (1.1, 1.08, 1.05)
    sky_zen = (0.34, 0.36, 0.38)
    sky_hor = (0.62, 0.62, 0.60)
    ambient = 1.35
    fog = 0.0025
    fog_col = (0.55, 0.56, 0.55)
    clouds = 0.85
    cloud_h = 500
    cloud_lit = (0.85, 0.85, 0.84)
    cloud_dark = (0.25, 0.26, 0.27)
    hmax = 120
    grade = dict(sat=1.0, contrast=1.12, lift=(0, 0.005, 0.005), gain=(0.98, 1.0, 1.0))
    half = 8.0

    def __init__(self):
        s1 = Sign([('SPARKWELL', 1.0)], (0.92, 0.92, 0.9), (0.06, 0.06, 0.06), font='arialbd.ttf',
                  stripe=(0.7, 0.05, 0.05))
        s2 = Sign([('VENTURA', 1.0), ('incorporated', 0.4)], (0.25, 0.10, 0.08), (0.85, 0.75, 0.2),
                  font='georgiab.ttf', w=512, h=384)
        s3 = Sign([('ROADGRIP', 1.0)], (0.08, 0.12, 0.55), (0.95, 0.85, 0.2), font='impact.ttf', w=768)
        xr = float(self.centre(np.array([70.0], F32))[0])
        self.boxes = [Box((-14.6, 2.5, 12), (-14.0, 11, 36), sign_mat(s1, 'x', 12, 36, 2.5, 11)),
                      Box((-15.5, 2, 60), (-14.9, 9, 76), sign_mat(s2, 'x', 60, 76, 2, 9)),
                      Box((xr + 12.5, 2, 62), (xr + 13.1, 9, 80), sign_mat(s3, 'x', 80, 62, 2, 9))]

    def centre(self, Z):
        return 0.0011 * Z ** 2 * (1 - smooth((Z - 150) / 150) * 0.4)

    def elev(self, Z):
        return 10 * smooth(Z / 200)

    def height(self, X, Z, ids=False):
        u = X - self.centre(Z)
        a = np.abs(u)
        idv = np.zeros(u.shape, np.int8)
        h = np.zeros_like(u)
        idv[a > self.half] = 1
        w = (a > 9.5) & (a < 9.9)
        h = np.where(w, 1.0, h)
        idv[w] = 2
        s = a - 10
        g = a > 9.9
        hill = s * 0.35 + 5 * fbm(X, Z, 60, 1) * smooth(s / 20) + 1.2 * fbm(X, Z, 10, 2)
        hill = np.maximum(hill, 0)
        tr = trees(X, Z, 6.5, 0.55, 17, 'pine', 3) * smooth((s - 4) / 3)
        h = np.where(g, hill + tr, h)
        idv[g] = np.where(tr[g] > 0.4, 4, 3)
        # grandstand ahead on the outside of the bend
        st, row = stand(u - 40, 26, 0.95, 0.6)
        fs = (u > 40) & (Z > 150) & (Z < 260)
        h = np.where(fs, np.maximum(h, st), h)
        idv[fs & (st > 0)] = 5
        h = h + self.elev(Z)
        if ids:
            return h, idv
        return h

    def material(self, X, Y, Z, n, idv, t):
        u = X - self.centre(Z)
        N = X.size
        alb = np.zeros((N, 3), F32)
        spec = np.zeros(N, F32)
        m = idv == 0
        alb[m] = asphalt(X[m], Z[m], u[m], t[m], 0.14, lines=((-self.half + 0.4, 0.1), (self.half - 0.4, 0.1)),
                         half=self.half)
        spec[m] = 0.35       # damp
        m = idv == 1
        alb[m] = col(0.18, 0.20, 0.10)
        m = idv == 2
        plank = np.mod(Y[m], 0.33) < 0.03
        alb[m] = np.where(plank[:, None], col(0.15, 0.12, 0.08), col(0.36, 0.30, 0.20)) * \
            (0.85 + 0.15 * fbm(Z[m], Y[m] * 8, 1, 5))[:, None]
        m = idv == 3
        alb[m] = ground_mix(X[m], Z[m], col(0.10, 0.18, 0.05), col(0.20, 0.24, 0.09), 12, 6)
        m = idv == 4
        alb[m] = foliage(X[m], Y[m], Z[m], col(0.02, 0.06, 0.02), col(0.10, 0.18, 0.06))
        m = idv == 5
        st, row = stand(u[m] - 40, 26, 0.95, 0.6)
        alb[m] = crowd(X[m], Y[m], Z[m], row, t[m]) * 0.7
        return alb, spec, None


class LibertyCity(Scene):
    name = 'liberty_city'
    cam = (0.0, 3.0, 0.0)
    pitch = 0.06
    sun = (0.35, 0.55, 0.6)
    sun_col = (0.20, 0.22, 0.36)
    sky_zen = (0.03, 0.015, 0.08)
    sky_hor = (0.24, 0.08, 0.30)
    ambient = 0.35
    fog = 0.0030
    fog_col = (0.10, 0.04, 0.13)
    clouds = 0.4
    cloud_h = 600
    cloud_lit = (0.30, 0.14, 0.36)
    cloud_dark = (0.06, 0.03, 0.09)
    stars = 1.5
    exposure = 1.25
    hmax = 140
    grade = dict(sat=1.15, contrast=1.1, lift=(0.005, 0, 0.015), gain=(1, 0.98, 1.04))
    half = 15.0

    def __init__(self):
        conc = flat((0.40, 0.38, 0.36), 0.1)

        def rail(X, Y, Z, nx, ny, nz):
            c = crowd(X, Y, X, np.floor(Y / 0.5) + 100, np.full(X.size, 30.0, F32))
            post = np.mod(X, 3.0) < 0.2
            c = np.where(post[:, None], col(0.55, 0.55, 0.55), c)
            return c.astype(F32), np.full(X.size, 0.1, F32), None
        self.boxes = []
        for z0 in (70.0, 330.0):
            self.boxes += [Box((-90, 9, z0), (90, 11.6, z0 + 14), conc),
                           Box((-90, 11.6, z0 + 0.2), (90, 12.9, z0 + 1.2), rail),
                           Box((-21, 0, z0 + 3), (-18, 9, z0 + 11), conc),
                           Box((18, 0, z0 + 3), (21, 9, z0 + 11), conc)]
        self.lights = []
        lamp = flat((0.1, 0.1, 0.1), 0.1, (40.0, 30.0, 18.0))
        pole = flat((0.15, 0.15, 0.16), 0.3)
        for z in (24.0, 110.0, 160.0, 210.0, 260.0):
            for x in (-16.3, 16.3):
                self.lights.append((x * 0.9, 8.3, z, (1.0, 0.72, 0.42)))
                self.boxes += [Box((x - 0.15, 0, z - 0.15), (x + 0.15, 8.5, z + 0.15), pole, False),
                               Box((x * 0.92 - 0.5, 8.3, z - 0.3), (x * 0.92 + 0.5, 8.6, z + 0.3), lamp, False)]

    def height(self, X, Z, ids=False):
        u = X
        a = np.abs(u)
        idv = np.zeros(u.shape, np.int8)
        h = np.zeros_like(u)
        w = (a > 15.4) & (a < 16.2)
        h = np.where(w, 1.0, h)
        idv[w] = 2
        pav = (a >= 16.2) & (a < 24)
        h = np.where(pav, 0.2, h)
        idv[pav] = 1
        blk = np.floor(Z / 36)
        side = np.sign(u)
        bh = 18 + 70 * hash2(blk, side, 1) ** 1.6
        inb = (a > 24) & (np.mod(Z, 36) > 3)
        h = np.where(inb, bh, h)
        idv[inb] = np.where(hash2(blk, side, 2)[inb] < 0.35, 4, 3)
        back = a > 40
        h = np.where(back, 30 + 90 * hash2(np.floor(Z / 50), np.floor(u / 30), 3) ** 2, h)
        idv[back] = 3
        if ids:
            return h, idv
        return h

    def material(self, X, Y, Z, n, idv, t):
        u = X
        N = X.size
        alb = np.zeros((N, 3), F32)
        spec = np.zeros(N, F32)
        emis = np.zeros((N, 3), F32)
        m = idv == 0
        a = asphalt(X[m], Z[m], u[m], t[m], 0.12, half=self.half)
        yel = col(0.75, 0.55, 0.05)[None]
        for lu in (-5, 5, -10, 10):
            mk = smooth((0.13 - np.abs(u[m] - lu)) / 0.03) * smooth((5 - np.mod(Z[m], 12)) / 0.2)
            a = a * (1 - mk[:, None]) + yel * mk[:, None]
        for lu in (-14.5, 14.5):
            mk = smooth((0.14 - np.abs(u[m] - lu)) / 0.03)
            a = a * (1 - mk[:, None]) + yel * mk[:, None]
        alb[m] = a
        spec[m] = 0.85        # wet streets
        m = idv == 1
        alb[m] = col(0.30, 0.28, 0.27)
        m = idv == 2
        alb[m] = col(0.42, 0.42, 0.40) * (0.85 + 0.15 * fbm(Z[m], Y[m] * 5, 1, 4))[:, None]
        for k, (base, glass, p) in ((3, ((0.30, 0.26, 0.22), (0.06, 0.06, 0.08), 0.45)),
                                    (4, ((0.10, 0.14, 0.20), (0.05, 0.12, 0.22), 0.25))):
            m = idv == k
            c, s_, e_ = facade(X[m], Y[m], Z[m], n[m], col(*base), col(*glass), 40 + k, p,
                               lit=(2.6, 1.9, 0.9), wx=2.6, wy=3.0)
            roof = n[m, 1] > 0.7
            alb[m] = np.where(roof[:, None], col(0.12, 0.12, 0.13), c)
            spec[m] = np.where(roof, 0.1, s_)
            emis[m] = np.where(roof[:, None], 0, e_)
        return alb, spec, emis


class Ultimate(Scene):
    name = 'ultimate'
    cam = (0.0, 3.0, 0.0)
    pitch = 0.05
    sun = (0.05, 0.07, 1.0)
    sun_col = (3.2, 2.0, 1.05)
    sky_zen = (0.30, 0.30, 0.40)
    sky_hor = (1.0, 0.64, 0.36)
    ambient = 0.7
    fog = 0.0016
    fog_col = (0.80, 0.52, 0.32)
    clouds = 0.5
    cloud_h = 700
    cloud_lit = (2.4, 1.5, 0.8)
    cloud_dark = (0.30, 0.22, 0.22)
    hmax = 160
    grade = dict(sat=1.12, contrast=1.12, lift=(0.01, 0.0, -0.01), gain=(1.03, 0.99, 0.94))
    half = 14.0

    def centre(self, Z):
        return -0.00025 * np.maximum(Z - 60, 0) ** 2

    def height(self, X, Z, ids=False):
        u = X - self.centre(Z)
        a = np.abs(u)
        idv = np.zeros(u.shape, np.int8)
        s = a - 16
        h = np.zeros_like(u)
        cl = a > 16
        wall = s * 2.4 + 0.02 * s * s
        cap = 42 + 22 * ridged(X, Z, 70, 1)
        wall = np.minimum(wall, cap) + (2.2 * fbm(X, Z, 6, 2) + 0.7 * fbm(X, Z, 1.5, 3)) * smooth(s / 3)
        h = np.where(cl, np.maximum(wall, 0), h)
        idv[cl] = 1
        # a fallen rock block on the road, mesas beyond
        blk = (np.abs(u + 9) < 4) & (np.abs(Z - 240) < 5)
        h = np.where(blk, 7 + 1.5 * fbm(X, Z, 2, 5), h)
        idv[blk] = 1
        ms = (35 + 25 * smooth(fbm(X, Z, 200, 6) * 2)) * smooth((Z - 520) / 80)
        far = ms > h
        h = np.where(far, ms, h)
        idv[far] = 2
        if ids:
            return h, idv
        return h

    def material(self, X, Y, Z, n, idv, t):
        u = X - self.centre(Z)
        N = X.size
        alb = np.zeros((N, 3), F32)
        spec = np.zeros(N, F32)
        m = idv == 0
        tt = (0.5 + 0.18 * fbm(X[m], Z[m], 14, 3) + 0.08 * fbm(X[m], Z[m], 2, 6))[:, None]
        g = col(0.40, 0.28, 0.22)[None] * (1 - tt) + col(0.58, 0.44, 0.34)[None] * tt
        ruts = smooth(1 - np.abs(np.sin((u[m] + fbm(X[m], Z[m], 30, 4)) * 1.4)) * 4)
        g = g * (1 - 0.15 * ruts)[:, None] * (0.9 + 0.1 * fbm(X[m], Z[m], 0.3, 5))[:, None]
        alb[m] = g
        spec[m] = 0.08
        m = idv == 1
        alb[m] = rock_col(X[m], Y[m], Z[m], col(0.20, 0.10, 0.06), col(0.48, 0.30, 0.20), 1.0, 33)
        m = idv == 2
        alb[m] = col(0.32, 0.20, 0.14)
        return alb, spec, None


# ------------------------------------------------------------- the arenas
# Destruction Derby bowls: a round floor (radius R around (0, Zc)), a
# barrier, stepped stands and each arena's landmarks beyond. The camera sits
# on the floor looking across it.


class Arena(Scene):
    cam = (0.0, 2.6, 0.0)
    pitch = 0.07
    Zc = 34.0
    R = 46.0
    rows = 18
    row_d, row_rise = 1.0, 0.65
    hmax = 120

    def r(self, X, Z):
        return np.sqrt(X * X + (Z - self.Zc) ** 2)

    def bowl(self, X, Z):
        """Floor / barrier / stands: height and ids 0 floor, 1 kerb, 2 barrier, 3 stands."""
        r = self.r(X, Z)
        idv = np.zeros(X.shape, np.int8)
        h = np.zeros_like(X)
        kb = (r > self.R - 1.2) & (r <= self.R)
        idv[kb] = 1
        br = (r > self.R) & (r < self.R + 0.6)
        h = np.where(br, 1.3, h)
        idv[br] = 2
        if self.rows:
            st, row = stand(r - self.R - 2.0, self.rows, self.row_d, self.row_rise)
            sm = r >= self.R + 2.0
            h = np.where(sm, st, h)
            idv[sm & (st > 0)] = 3
        return h, idv, r

    def kerb(self, X, Z, a, b):
        ang = np.arctan2(X, Z - self.Zc)
        return np.where((np.mod(np.floor(ang * self.R / 1.6), 2) == 0)[:, None], a[None], b[None])

    def floor(self, X, Z, t, base):
        n = fbm(X, Z, 6, 51) * 0.6 + fbm(X, Z, 0.5, 52) * 0.4
        c = base[None] * (1 + 0.12 * n)[:, None]
        rr = self.r(X, Z)
        skid = smooth(1 - np.abs(np.sin((rr + 3 * fbm(X, Z, 12, 53)) * 1.1)) * 5) * smooth(fbm(X, Z, 10, 54))
        return c * (1 - 0.25 * skid)[:, None]


class RedPike(Arena):
    name = 'red_pike'
    sun = (-0.45, 0.65, 0.6)
    sun_col = (3.4, 3.2, 2.9)
    sky_zen = (0.10, 0.28, 0.75)
    sky_hor = (0.62, 0.74, 0.92)
    ambient = 0.55
    exposure = 0.62
    fog = 0.0010
    clouds = 0.58
    cloud_h = 700
    cloud_scale = 300
    cloud_lit = (1.8, 1.8, 1.85)
    cloud_dark = (0.50, 0.55, 0.65)
    grade = dict(sat=1.12, contrast=1.08, lift=(0, 0, 0.01), gain=(1.0, 1.0, 1.02))

    def __init__(self):
        conc = flat((0.52, 0.50, 0.46), 0.05)
        rust = flat((0.42, 0.20, 0.10), 0.15)
        crane = flat((0.78, 0.62, 0.12), 0.3)
        self.boxes = [Box((-34, 0, 100), (-26, 62, 108), conc),      # chimney towers
                      Box((-12, 0, 112), (-6, 48, 118), conc),
                      Box((22, 0, 104), (40, 16, 124), rust),           # works building
                      Box((30, 16, 112), (31.2, 70, 113.2), crane),     # crane mast and jib
                      Box((4, 68, 112), (46, 69.4, 113.4), crane),
                      Box((44, 40, 112.4), (44.2, 68, 112.6), flat((0.1, 0.1, 0.1)))]

    def height(self, X, Z, ids=False):
        h, idv, r = self.bowl(X, Z)
        mound = (r > self.R + 22) * (8 + 6 * fbm(X, Z, 20, 61))
        far = mound > h
        h = np.where(far, mound, h)
        idv[far] = 4
        tr = trees(X, Z, 9, 0.5, 9, 'leaf', 62) * (r > self.R + 26)
        add = (tr > 0.3) & (tr + mound > h)
        h = np.where(add, tr + mound, h)
        idv[add] = 5
        if ids:
            return h, idv
        return h

    def material(self, X, Y, Z, n, idv, t):
        N = X.size
        alb = np.zeros((N, 3), F32)
        spec = np.zeros(N, F32)
        m = idv == 0
        alb[m] = self.floor(X[m], Z[m], t[m], col(0.13, 0.10, 0.075))
        spec[m] = 0.1
        m = idv == 1
        alb[m] = self.kerb(X[m], Z[m], col(0.75, 0.06, 0.05), col(0.85, 0.85, 0.82))
        m = idv == 2
        alb[m] = self.kerb(X[m], Z[m] + 0.8, col(0.80, 0.08, 0.06), col(0.88, 0.88, 0.85))
        m = idv == 3
        alb[m] = col(0.30, 0.28, 0.26) * (0.8 + 0.2 * fbm(X[m], Y[m] * 4, 2, 63))[:, None]
        m = idv == 4
        alb[m] = ground_mix(X[m], Z[m], col(0.30, 0.22, 0.12), col(0.18, 0.24, 0.10), 8, 64)
        m = idv == 5
        alb[m] = foliage(X[m], Y[m], Z[m], col(0.12, 0.08, 0.02), col(0.40, 0.26, 0.06))
        return alb, spec, None


class Colosseum(Arena):
    """Rock cliffs all round, a grandstand across the far side, overcast."""
    name = 'colosseum'
    sun = (0.4, 0.45, 0.8)
    sun_col = (1.6, 1.55, 1.5)
    sky_zen = (0.42, 0.46, 0.55)
    sky_hor = (0.80, 0.80, 0.82)
    ambient = 0.8
    exposure = 0.75
    fog = 0.0006
    clouds = 0.85
    cloud_h = 600
    cloud_scale = 240
    cloud_lit = (1.25, 1.25, 1.28)
    cloud_dark = (0.38, 0.40, 0.46)
    rows = 0
    R = 44.0
    grade = dict(sat=1.0, contrast=1.12, lift=(0.0, 0.0, 0.01), gain=(1.0, 1.0, 1.02))

    def __init__(self):
        conc = flat((0.40, 0.38, 0.36), 0.05)
        red = flat((0.50, 0.08, 0.06), 0.1)
        self.boxes = [Box((-22, 0, self.Zc + 49), (22, 1.4, self.Zc + 51), red),          # front wall
                      Box((-24, 13, self.Zc + 52), (24, 14, self.Zc + 66), conc)]       # stand roof

    def height(self, X, Z, ids=False):
        h, idv, r = self.bowl(X, Z)
        s = r - self.R - 1.0
        cliff = np.clip(s, 0, None) * 1.8 + (3.5 * fbm(X, Z, 8, 73) + 1.2 * fbm(X, Z, 2, 74)) * smooth(s / 3)
        cliff = np.minimum(cliff, 30 + 10 * ridged(X, Z, 40, 75))
        rock = s > 0
        h = np.where(rock, np.maximum(h, cliff), h)
        idv[rock] = 4
        # grandstand across the far side
        gx = np.abs(X) < 22
        gs, row = stand(Z - (self.Zc + 51), 14, 1.0, 0.85)
        g = gx & (Z > self.Zc + 51) & (Z < self.Zc + 66)
        h = np.where(g, gs, h)
        idv[g] = 3
        if ids:
            return h, idv
        return h

    def material(self, X, Y, Z, n, idv, t):
        N = X.size
        alb = np.zeros((N, 3), F32)
        spec = np.zeros(N, F32)
        m = idv == 0
        alb[m] = self.floor(X[m], Z[m], t[m], col(0.11, 0.11, 0.115))
        spec[m] = 0.15
        m = idv == 1
        alb[m] = self.kerb(X[m], Z[m], col(0.10, 0.22, 0.65), col(0.80, 0.80, 0.78))
        m = idv == 2
        alb[m] = self.kerb(X[m], Z[m] + 0.8, col(0.70, 0.08, 0.06), col(0.80, 0.80, 0.78))
        m = idv == 3
        gs, row = stand(Z[m] - (self.Zc + 51), 14, 1.0, 0.85)
        alb[m] = crowd(X[m], Y[m], X[m], row, t[m]) * 0.9
        m = idv == 4
        alb[m] = rock_col(X[m], Y[m], Z[m], col(0.24, 0.16, 0.10), col(0.58, 0.45, 0.32), 0.8, 76)
        return alb, spec, None


def _pit_tower(X, Y, Z, nx, ny, nz):
    u = np.where(np.abs(nx) > 0.5, Z, X)
    blk = (np.mod(Y, 0.9) < 0.08) | (np.mod(u + np.floor(Y / 0.9) * 0.7, 1.4) < 0.07)
    st = col(0.52, 0.46, 0.36) * (0.75 + 0.25 * fbm(u, Y, 0.8, 87))[:, None]
    win = (np.abs(np.mod(u, 6.0) - 3.0) < 0.6) & (np.mod(Y, 5.5) > 3.0) & (np.mod(Y, 5.5) < 4.6)
    c = np.where(blk[:, None], st * 0.6, st)
    c = np.where(win[:, None], col(0.03, 0.03, 0.03), c)
    return c.astype(F32), np.full(X.size, 0.05, F32), None


class ThePit(Arena):
    """A sunken mud floor, a low earth rim with hedges and two stone towers
    under a stormy green sky."""
    name = 'the_pit'
    cam = (0.0, 2.4, 0.0)
    pitch = 0.05
    sun = (-0.6, 0.3, 0.7)
    sun_col = (0.9, 1.0, 0.75)
    sky_zen = (0.02, 0.03, 0.02)
    sky_hor = (0.11, 0.14, 0.09)
    ambient = 0.7
    fog = 0.0012
    fog_col = (0.16, 0.20, 0.13)
    clouds = 0.9
    cloud_h = 450
    cloud_scale = 220
    cloud_lit = (0.38, 0.45, 0.30)
    cloud_dark = (0.06, 0.09, 0.06)
    exposure = 0.7
    R = 44.0
    rows = 0
    grade = dict(sat=1.05, contrast=1.15, lift=(0.0, 0.01, 0.0), gain=(0.98, 1.03, 0.94))

    def __init__(self):
        self.boxes = []
        for tx in (-22.0, 14.0):
            tz = self.Zc + math.sqrt(max(0.0, (self.R + 6) ** 2 - tx * tx))
            self.boxes.append(Box((tx - 3, 0, tz - 3), (tx + 3, 11, tz + 3), _pit_tower))
            self.boxes.append(Box((tx - 3.5, 11, tz - 3.5), (tx + 3.5, 12.2, tz + 3.5), _pit_tower))

    def height(self, X, Z, ids=False):
        r = self.r(X, Z)
        idv = np.zeros(X.shape, np.int8)
        s = r - self.R
        bank = np.clip(s, 0, 3) * 1.0 + 0.4 * fbm(X, Z, 3, 81) * smooth(s)
        h = np.where(s > 0, bank, 0.12 * fbm(X, Z, 3, 83))
        idv[s > 0] = 1
        hedge = (s > 4) & (s < 9)
        hh = 3.0 + 1.6 * fbm(X, Z, 2.5, 84) + 0.6 * fbm(X, Z, 0.6, 85)
        h = np.where(hedge, np.maximum(h, hh), h)
        idv[hedge] = 3
        if ids:
            return h, idv
        return h

    def material(self, X, Y, Z, n, idv, t):
        N = X.size
        alb = np.zeros((N, 3), F32)
        spec = np.zeros(N, F32)
        m = idv == 0
        alb[m] = self.floor(X[m], Z[m], t[m], col(0.14, 0.10, 0.06))
        spec[m] = 0.15        # wet mud
        m = idv == 1
        alb[m] = ground_mix(X[m], Z[m], col(0.16, 0.12, 0.07), col(0.10, 0.12, 0.05), 5, 86)
        m = idv == 3
        alb[m] = foliage(X[m], Y[m], Z[m], col(0.03, 0.07, 0.02), col(0.14, 0.24, 0.06))
        return alb, spec, None


def _db_brick(X, Y, Z, nx, ny, nz):
    u = np.where(np.abs(nx) > 0.5, Z, X)
    mortar = (np.mod(Y, 0.3) < 0.04) | (np.mod(u + np.floor(Y / 0.3) * 0.12, 0.25) < 0.03)
    b = col(0.40, 0.16, 0.09) * (0.8 + 0.2 * fbm(u, Y * 4, 0.6, 92))[:, None]
    win = (np.mod(u, 4.0) > 1.2) & (np.mod(u, 4.0) < 2.8) & (np.mod(Y, 4.0) > 1.5) & (np.mod(Y, 4.0) < 3.2)
    c = np.where(mortar[:, None], col(0.40, 0.36, 0.32), b)
    c = np.where(win[:, None], col(0.05, 0.04, 0.04), c)
    c = np.where((ny > 0.5)[:, None], col(0.12, 0.10, 0.10), c)
    return c.astype(F32), np.full(X.size, 0.05, F32), None


class DeathBowl(Arena):
    """A banked concrete bowl with sponsor boards, brick buildings beyond,
    under a blood-red sky."""
    name = 'death_bowl'
    cam = (0.0, 2.8, 0.0)
    pitch = 0.08
    sun = (0.2, 0.12, 0.95)
    sun_col = (3.2, 1.2, 0.5)
    sky_zen = (0.30, 0.04, 0.02)
    sky_hor = (0.95, 0.30, 0.10)
    ambient = 0.6
    fog = 0.0010
    fog_col = (0.55, 0.20, 0.10)
    exposure = 0.9
    clouds = 0.7
    cloud_h = 500
    cloud_scale = 220
    cloud_lit = (2.2, 0.8, 0.35)
    cloud_dark = (0.30, 0.04, 0.02)
    R = 40.0
    rows = 0
    grade = dict(sat=1.1, contrast=1.12, lift=(0.01, 0.0, 0.0), gain=(1.02, 0.97, 0.95))

    def __init__(self):
        sg = Sign([('DB', 1.0)], (0.10, 0.10, 0.12), (0.95, 0.95, 0.95), font='impact.ttf', w=512, h=256,
                  stripe=(0.85, 0.35, 0.05))
        z0 = self.Zc + 46
        self.boxes = [Box((10, 4.5, z0), (24, 9.5, z0 + 1), sign_mat(sg, 'z', 10, 24, 4.5, 9.5))]
        for x0, x1, z, hgt in ((22, 46, 92, 22), (-50, -26, 96, 18), (-10, 8, 104, 28)):
            self.boxes.append(Box((x0, 0, z), (x1, hgt, z + 16), _db_brick))

    def height(self, X, Z, ids=False):
        r = self.r(X, Z)
        idv = np.zeros(X.shape, np.int8)
        s = r - self.R
        bank = np.minimum(0.05 * s * s + 0.35 * s, 8.0)
        h = np.where(s > 0, bank, 0)
        idv[s > 0] = 1
        idv[s > 9.5] = 2
        if ids:
            return h, idv
        return h

    def material(self, X, Y, Z, n, idv, t):
        N = X.size
        alb = np.zeros((N, 3), F32)
        spec = np.zeros(N, F32)
        m = idv == 0
        alb[m] = self.floor(X[m], Z[m], t[m], col(0.16, 0.15, 0.15))
        spec[m] = 0.1
        m = idv == 1
        ang = np.arctan2(X[m], Z[m] - self.Zc)
        board = (Y[m] > 3.2) & (Y[m] < 5.6) & (np.mod(ang * self.R / 9.0, 1.0) < 0.7)
        bcol = np.array([[0.75, 0.75, 0.72], [0.70, 0.10, 0.06], [0.12, 0.20, 0.55], [0.85, 0.65, 0.10]], F32)
        bi = np.floor(ang * self.R / 9.0).astype(np.int64) % 4
        conc = col(0.42, 0.42, 0.42) * (0.75 + 0.25 * fbm(X[m], Y[m] * 3, 2, 91))[:, None]
        alb[m] = np.where(board[:, None], bcol[bi], conc)
        m = idv == 2
        alb[m] = col(0.25, 0.24, 0.24)
        return alb, spec, None


SCENES = {c.name: c for c in [PineHills, ChalkCanyon, Motorplex, CCR, BlackSail, LibertyCity, Ultimate,
                              RedPike, Colosseum, ThePit, DeathBowl]}


def _work(args):
    name, W, H, y0, y1 = args
    sc = SCENES[name]()
    return y0, sc.render_rows(W, H, y0, y1)


def render(name, W=1024, H=640, ss=1.25, workers=None):
    RW, RH = int(W * ss), int(H * ss)
    chunk = 8
    jobs = [(name, RW, RH, y, min(RH, y + chunk)) for y in range(0, RH, chunk)]
    hdr = np.zeros((RH, RW, 3), F32)
    with ProcessPoolExecutor(max_workers=workers or os.cpu_count()) as ex:
        for y0, rows in ex.map(_work, jobs):
            hdr[y0:y0 + rows.shape[0]] = rows
    sc = SCENES[name]()
    img = post(sc, hdr)
    im = Image.fromarray((img * 255 + 0.5).astype(np.uint8)).resize((W, H), Image.LANCZOS)
    return np.asarray(im, F32) / 255.0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('--only')
    ap.add_argument('--size', default='1024x640')
    ap.add_argument('--ss', type=float, default=1.25)
    a = ap.parse_args()
    W, H = map(int, a.size.split('x'))
    os.makedirs(a.out, exist_ok=True)
    names = a.only.split(',') if a.only else list(SCENES)
    for n in names:
        t0 = time.time()
        img = render(n, W, H, a.ss)
        Image.fromarray((img * 255 + 0.5).astype(np.uint8)).save(os.path.join(a.out, n + '.png'))
        print(f'{n}: {time.time() - t0:.1f}s')


if __name__ == '__main__':
    main()
