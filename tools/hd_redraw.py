"""Redraw the front-end artwork (menu backgrounds, buttons, logo, loading
screens) at high resolution for the runtime's HD asset loader.

Usage:
    py tools/hd_redraw.py <hd_dump folder> <output folder> [--scale 8] [--log run.txt]

Input is what the runtime writes with DD2_HDDUMP=1 (one PNG per uploaded
image, named <hash16>[_<clut8>].png). The output folder gets the same names
at `scale` times the size; copy it to build/bin/hd. No game data is shipped
with the project: the assets are always made from your own disc.

How images are redrawn (numpy + Pillow only, no learned upscaler):
  * palette quantisation and dithering are smoothed out at native size with
    an edge-preserving (bilateral) filter, so flat areas become gradients
    instead of enlarged palette steps;
  * the result is enlarged with Lanczos and its edges are rebuilt with a
    shock filter, which turns soft ramps back into crisp contours;
  * the fine detail lost by the smoothing is re-created at output resolution
    as procedural grain whose strength follows the original's local detail
    (concrete stays rough, chrome stays smooth);
  * images that tile one picture (the 80 concrete tiles of the menu
    background, the split logo, the strip banner) are reassembled, redrawn
    as one picture and cut up again, so there are no seams;
  * the controller-button glyphs and the selection rings are simple shapes
    and are drawn as vector art.

With --log (the DD2_HDLOG=1 output of the same run) the tiled groups are
laid out from where the game drew each tile; without it only single images
are redrawn.
"""
import argparse
import collections
import glob
import json
import os
import re
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFilter

# ---------------------------------------------------------------- basics


def load(path):
    return np.asarray(Image.open(path).convert('RGBA'), dtype=np.float32) / 255.0


def save(path, a):
    Image.fromarray(np.clip(a * 255.0 + 0.5, 0, 255).astype(np.uint8), 'RGBA').save(path, optimize=False)


def resize(a, w, h, method=Image.LANCZOS):
    """Resize a float HxWxC array channel by channel (no 8-bit rounding)."""
    out = np.empty((h, w, a.shape[2]), np.float32)
    for c in range(a.shape[2]):
        out[..., c] = np.asarray(Image.fromarray(a[..., c], 'F').resize((w, h), method))
    return out


def luma(rgb):
    return rgb[..., 0] * 0.299 + rgb[..., 1] * 0.587 + rgb[..., 2] * 0.114


def shift(a, dy, dx):
    """a moved by (dy, dx) with its border texels repeated (no wrap-around:
    that pulled the opposite edge into image borders)."""
    r = max(abs(dy), abs(dx))
    if r == 0:
        return a
    p = pad_edge(a, r)
    h, w = a.shape[:2]
    return p[r - dy:r - dy + h, r - dx:r - dx + w]


def pad_edge(a, r):
    return np.pad(a, ((r, r), (r, r)) + ((0, 0),) * (a.ndim - 2), mode='edge')


def box_blur(a, r):
    if r <= 0:
        return a
    p = pad_edge(a, r)
    c = np.cumsum(np.cumsum(p, 0), 1)
    c = np.pad(c, ((1, 0), (1, 0)) + ((0, 0),) * (a.ndim - 2))
    n = 2 * r + 1
    h, w = a.shape[:2]
    return (c[n:n + h, n:n + w] - c[:h, n:n + w] - c[n:n + h, :w] + c[:h, :w]) / (n * n)


def gauss(a, sigma):
    """Gaussian blur (three box passes)."""
    r = max(1, int(round(sigma * 1.2)))
    for _ in range(3):
        a = box_blur(a, r)
    return a


# ------------------------------------------------------------ the redraw


def bilateral(rgb, radius=2, sigma_s=1.4, sigma_r=0.07):
    """Edge-preserving smoothing at native size: removes palette steps and
    dither without softening real edges."""
    p = pad_edge(rgb, radius)
    h, w = rgb.shape[:2]
    acc = np.zeros_like(rgb)
    wsum = np.zeros((h, w, 1), np.float32)
    for dy in range(-radius, radius + 1):
        for dx in range(-radius, radius + 1):
            q = p[radius + dy:radius + dy + h, radius + dx:radius + dx + w]
            d2 = ((q - rgb) ** 2).sum(-1, keepdims=True)
            wt = np.exp(-(dx * dx + dy * dy) / (2 * sigma_s ** 2) - d2 / (2 * sigma_r ** 2))
            acc += q * wt
            wsum += wt
    return acc / wsum


def shock(rgb, iters, dt=0.35, edge=0.02, smooth=1.0):  # edge: gradient (per output px) that counts as an edge
    """Osher-Rudin shock filter on luminance: pushes every ramp towards the
    nearer side, which rebuilds sharp contours after enlarging. Applied to
    colour as a luminance offset so hues stay put."""
    L = luma(rgb)
    L0 = L.copy()
    for _ in range(iters):
        # step size from the local gradient; direction from the second
        # derivative along the gradient of a smoother copy (Alvarez-Mazorra),
        # so noise and texel steps do not turn into ragged contours
        L1 = gauss(L, 1.0)
        gy = (shift(L1, -1, 0) - shift(L1, 1, 0)) * 0.5
        gx = (shift(L1, 0, -1) - shift(L1, 0, 1)) * 0.5
        g = np.sqrt(gx * gx + gy * gy)
        Ls = gauss(L, smooth)
        sy = (shift(Ls, -1, 0) - shift(Ls, 1, 0)) * 0.5
        sx = (shift(Ls, 0, -1) - shift(Ls, 0, 1)) * 0.5
        lxx = shift(Ls, 0, -1) + shift(Ls, 0, 1) - 2 * Ls
        lyy = shift(Ls, -1, 0) + shift(Ls, 1, 0) - 2 * Ls
        lxy = (shift(Ls, -1, -1) + shift(Ls, 1, 1) - shift(Ls, -1, 1) - shift(Ls, 1, -1)) * 0.25
        lap = (lxx * sx * sx + 2 * lxy * sx * sy + lyy * sy * sy) / (sx * sx + sy * sy + 1e-8)
        # only where there is an edge worth sharpening
        k = np.clip((g - edge * 0.35) / edge, 0, 1)   # leave gentle shading (chrome, gradients) alone
        L = L - dt * np.sign(lap) * g * k
    return np.clip(rgb + (L - L0)[..., None], 0, 1)


_noise_cache = {}


def value_noise(h, w, cell, seed):
    """Smooth value noise with features about `cell` output pixels wide."""
    rng = np.random.default_rng(seed)
    gh, gw = max(2, h // cell + 2), max(2, w // cell + 2)
    g = rng.standard_normal((gh, gw)).astype(np.float32)
    big = np.asarray(Image.fromarray(g, 'F').resize((gw * cell, gh * cell), Image.BICUBIC))
    return big[:h, :w]


def grain(h, w, scale, seed):
    """Fractal surface detail: fine pores, mid mottling, a few streaks."""
    n = np.zeros((h, w), np.float32)
    amp = 1.0
    total = 0.0
    for i, cell in enumerate((max(1, scale // 4), max(2, scale // 2), scale, scale * 2, scale * 4)):
        n += amp * value_noise(h, w, cell, seed + i)
        total += amp
        amp *= 0.75
    n /= total
    # sparse dark pits (concrete pores)
    rng = np.random.default_rng(seed + 99)
    pits = (rng.random((h, w)) > 0.9985).astype(np.float32)
    pits = gauss(pits, max(1.0, scale / 6.0)) * (scale * scale * 0.5)
    return n / (n.std() + 1e-6) - np.clip(pits, 0, 2.5)


def redraw(img, scale, seed=1, detail=1.0, sharp=None, smooth=True):
    """img: HxWx4 float (straight alpha). Returns the (H*scale)x(W*scale) redraw."""
    h, w = img.shape[:2]
    H, W = h * scale, w * scale
    a = img[..., 3:4]
    rgb = img[..., :3]
    # colours of transparent texels are meaningless: fill them from neighbours
    if a.min() < 1:
        filled = rgb * a
        wsum = a.copy()
        for r in (1, 2, 4, 8):
            fb, wb = box_blur(filled, r), box_blur(wsum, r)
            hole = wsum[..., 0] < 1e-3
            filled[hole] = (fb[hole] / np.maximum(wb[hole], 1e-6))
            wsum[hole] = (wb[hole] > 1e-6).astype(np.float32)
        rgb = np.where(a > 0, rgb, filled)
    base = bilateral(rgb) if smooth else rgb
    # original high-frequency detail, as a strength map for the grain
    resid = luma(rgb) - luma(gauss(rgb, 1.0))
    strength = np.sqrt(np.maximum(gauss(resid[..., None] ** 2, 1.5), 0))[..., 0]
    # ...minus what is just an edge (outlines, lettering): grain there reads as
    # spray-paint halos
    Lb = luma(gauss(base, 0.7))
    edge = np.hypot(shift(Lb, -1, 0) - shift(Lb, 1, 0), shift(Lb, 0, -1) - shift(Lb, 0, 1)) * 0.5
    strength *= np.exp(-np.maximum(gauss(edge[..., None], 1.0)[..., 0], 0) / 0.035)
    up = resize(base, W, H)
    up = np.clip(up, 0, 1)
    # Texel staircases: blur them away at output size, then let the shock
    # filter pull the soft ramps back into smooth, sharp contours.
    up = gauss(up, scale * 0.45)
    if sharp is None:
        sharp = scale + 2
    transparent = a.min() < 1
    if not transparent:   # cut-outs get their contour from the alpha channel instead
        up = shock(up, sharp, dt=0.5, smooth=scale * 0.35, edge=0.12 / scale)
    if detail > 0:
        st = resize(strength[..., None], W, H, Image.BICUBIC)[..., 0]
        g = grain(H, W, scale, seed)
        # grain is for the grey concrete: brighter areas take a bit more,
        # darks and saturated paint (logo, lettering) stay clean
        Lu = luma(up)
        sat = up.max(-1) - up.min(-1)
        k = (0.45 + 0.45 * Lu) * np.clip(1.0 - sat * 4.0, 0, 1)
        up = np.clip(up + (g * st * k * detail)[..., None], 0, 1)
    if a.min() < 1:
        A = gauss(resize(a, W, H, Image.BICUBIC), scale * 0.28)[..., 0]
        A = np.clip((A - 0.5) * (scale * 0.6) + 0.5, 0, 1)   # smooth contour, ~1px anti-aliased edge
    else:
        A = np.ones((H, W), np.float32)
    return np.dstack([up, A])


def deblock(img, tw, th):
    """Remove the colour steps at tile borders of a mosaic whose tiles were
    quantised to separate palettes. The step across each seam (smoothed along
    it) is split between the two tiles and faded out towards their centres."""
    out = img.copy()
    h, w = img.shape[:2]
    rgb = img[..., :3]
    for axis, size, n in ((1, tw, w), (0, th, h)):
        corr = np.zeros_like(rgb)
        half = size // 2
        ramp = 1.0 - (np.arange(half) + 0.5) / half          # 1 at the seam -> 0 mid-tile
        for s in range(size, n, size):
            if axis == 1:
                a = rgb[:, s - 2:s].mean(1)                      # last columns left of the seam
                b = rgb[:, s:s + 2].mean(1)
            else:
                a = rgb[s - 2:s].mean(0)
                b = rgb[s:s + 2].mean(0)
            step = gauss(((b - a))[:, None, :], 3.0)[:, 0, :]  # smooth along the seam
            for i in range(half):
                if axis == 1:
                    corr[:, s - 1 - i] += step * 0.5 * ramp[i]
                    corr[:, s + i] -= step * 0.5 * ramp[i]
                else:
                    corr[s - 1 - i] += step * 0.5 * ramp[i]
                    corr[s + i] -= step * 0.5 * ramp[i]
        rgb = np.clip(rgb + corr, 0, 1)
    out[..., :3] = rgb
    return out


# ------------------------------------------------------- special artwork


def fit_socket(imgs):
    """Centre and radius of the dark socket (the hole the chrome dome sits in)
    common to a set of same-size button images. On their mean luminance, each
    ray from the centre is followed to the last texel darker than halfway
    between the concrete around it and the shadow; a circle is fitted to those
    points by least squares."""
    M = gauss(np.mean([luma(i[..., :3]) for i in imgs], axis=0)[..., None], 0.7)[..., 0]
    h, w = M.shape
    border = np.concatenate([M[0], M[-1], M[:, 0], M[:, -1]])
    concrete = np.median(border)
    thr = (concrete + np.percentile(M, 5)) * 0.5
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
    # algebraic circle fit: x^2 + y^2 + D x + E y + F = 0
    A = np.c_[p[:, 0], p[:, 1], np.ones(len(p))]
    b = -(p[:, 0] ** 2 + p[:, 1] ** 2)
    for _ in range(2):   # refit without the worst outliers (icon edges, lip highlight)
        D, E, F = np.linalg.lstsq(A, b, rcond=None)[0]
        fx, fy = -D / 2, -E / 2
        fr = np.sqrt(max(fx * fx + fy * fy - F, 1.0))
        err = np.abs(np.hypot(p[:, 0] - fx, p[:, 1] - fy) - fr)
        keep = err <= np.percentile(err, 80)
        A, b, p = A[keep], b[keep], p[keep]
    return fx, fy, fr


def feather(arr, scale, px, sides='lrtb'):
    """Fade an opaque rectangle's borders to transparent over `px` texels
    (artwork with background baked in, drawn over the real background)."""
    H, W = arr.shape[:2]
    n = px * scale
    ramp_x = np.ones(W, np.float32)
    ramp_y = np.ones(H, np.float32)
    t = np.clip((np.arange(W) + 0.5) / n, 0, 1)
    if 'l' in sides:
        ramp_x = np.minimum(ramp_x, t)
    if 'r' in sides:
        ramp_x = np.minimum(ramp_x, t[::-1])
    t = np.clip((np.arange(H) + 0.5) / n, 0, 1)
    if 't' in sides:
        ramp_y = np.minimum(ramp_y, t)
    if 'b' in sides:
        ramp_y = np.minimum(ramp_y, t[::-1])
    s = lambda v: v * v * (3 - 2 * v)
    arr = arr.copy()
    arr[..., 3] *= s(ramp_y)[:, None] * s(ramp_x)[None, :]
    return arr


def redraw_button(img, scale, socket, seed, fade=True):
    """A round menu button: chrome dome, icon and socket redrawn smooth (metal
    and shadow take no surface grain). The sprite is a square with concrete
    baked in around the socket; that concrete is faded out a few texels past
    the socket (keeping its lit lip), so the button sits on the redrawn
    background without the square's edges showing."""
    cx, cy, r = socket
    out = redraw(img, scale, seed, detail=0.0, sharp=max(2, scale * 3 // 4))   # metal: lighter sharpening
    if fade:
        h, w = img.shape[:2]
        H, W = h * scale, w * scale
        yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
        d = np.hypot((xx + 0.5) / scale - cx, (yy + 0.5) / scale - cy)
        r0, r1 = r + 3.5, r + 6.5            # opaque: socket + its lit lip; transparent beyond
        t = np.clip((d - r0) / (r1 - r0), 0, 1)
        out[..., 3] *= 1 - t * t * (3 - 2 * t)
        # where the socket runs into the sprite's edge, soften the cut
        out = feather(out, scale, 1.5)
    return out


def redraw_radial(img, scale):
    """A rotationally symmetric image (the selection rings): its mean colour
    per radius, drawn back as a perfectly smooth ring."""
    h, w = img.shape[:2]
    a = img[..., :4]
    L = a[..., :3].sum(-1)
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32) + 0.5
    wt = L + 1e-4
    cx, cy = (xx * wt).sum() / wt.sum(), (yy * wt).sum() / wt.sum()
    d = np.hypot(xx - cx, yy - cy).ravel()
    bins = np.arange(0, max(w, h), 0.25)
    idx = np.clip(np.digitize(d, bins) - 1, 0, len(bins) - 1)
    prof = np.zeros((len(bins), 4))
    cnt = np.bincount(idx, minlength=len(bins)).astype(np.float64)
    for c in range(4):
        prof[:, c] = np.bincount(idx, weights=a[..., c].ravel(), minlength=len(bins))
    have = cnt > 0
    rad = bins[have] + 0.125
    prof = prof[have] / cnt[have][:, None]
    k = np.ones(5) / 5          # smooth out the texel steps
    prof = np.stack([np.convolve(np.pad(prof[:, c], 2, mode='edge'), k, 'valid') for c in range(4)], 1)
    H, W = h * scale, w * scale
    YY, XX = np.mgrid[0:H, 0:W].astype(np.float32)
    D = np.hypot((XX + 0.5) / scale - cx, (YY + 0.5) / scale - cy)
    return np.stack([np.interp(D, rad, prof[:, c]) for c in range(4)], -1).astype(np.float32)


def face_button(img, scale, kind):
    """A controller face button (cross / circle / square / triangle), drawn as
    vector art in the original's colours: a bevelled grey cap and the symbol."""
    h, w = img.shape[:2]
    S = 4                                    # supersampling
    H, W = h * scale, w * scale
    op = img[img[..., 3] > 0.5][:, :3]
    if len(op) == 0:
        return redraw(img, scale, detail=0)
    big = Image.new('RGBA', (W * S, H * S), (0, 0, 0, 0))
    dr = ImageDraw.Draw(big)
    sat = op.max(1) - op.min(1)
    sym = op[np.argsort(sat)[-max(3, len(op) // 12):]].mean(0)           # most saturated texels
    grey = op[sat < 0.08]
    lo = np.percentile(luma(grey), 15) if len(grey) else 0.3
    hi = np.percentile(luma(grey), 90) if len(grey) else 0.7
    cx, cy = W * S / 2, H * S / 2
    R = min(W, H) * S / 2 * 0.96

    def c8(v, a=255):
        v = np.clip(np.asarray(v, np.float64), 0, 1)
        return tuple(int(x * 255 + 0.5) for x in v) + (a,)

    # cap: dark rim, lighter face with a soft top highlight
    dr.ellipse([cx - R, cy - R, cx + R, cy + R], fill=c8([lo * 0.8] * 3))
    steps = 24
    for i in range(steps):
        t = i / (steps - 1)
        rr = R * (0.9 - 0.12 * t)
        v = lo + (hi - lo) * (0.35 + 0.65 * t)
        oy = -R * 0.06 * t
        dr.ellipse([cx - rr, cy - rr + oy, cx + rr, cy + rr + oy], fill=c8([v] * 3))
    col = c8(sym)
    s = R * 0.5
    lw = max(1, int(R * 0.16))
    if kind == 'cross':
        dr.line([cx - s, cy - s, cx + s, cy + s], fill=col, width=lw)
        dr.line([cx - s, cy + s, cx + s, cy - s], fill=col, width=lw)
    elif kind == 'circle':
        dr.ellipse([cx - s, cy - s, cx + s, cy + s], outline=col, width=lw)
    elif kind == 'square':
        q = s * 0.85
        dr.rectangle([cx - q, cy - q, cx + q, cy + q], outline=col, width=lw)
    elif kind == 'triangle':
        q = s * 1.05
        pts = [(cx, cy - q), (cx + q * 0.95, cy + q * 0.65), (cx - q * 0.95, cy + q * 0.65)]
        dr.line(pts + [pts[0]], fill=col, width=lw, joint='curve')
    out = big.resize((W, H), Image.LANCZOS)
    return np.asarray(out, np.float32) / 255.0


# ------------------------------------------------------------ the catalogue
# NTSC-U (SCUS-94350) front-end artwork, by upload hash.

# The menu background: 80 concrete tiles (32x32, 4-bit, one palette each),
# laid out 10 x 8 by the game as a 3D plane.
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

# Pictures split over several uploads, left to right.
STRIPS = {   # name: (pieces, borders to fade into the background)
    'logo (split)': (["cd29b3f749266919", "20c38b04a9d439af"], 'lrtb'),
    'DD2 banner': (["9f5b643ed1f5fa8b", "f03909ad09cf23d0", "5bc5ffd361b44362", "3ca504a7137bcddf", "dbb106a363860b61",
                    "fecd9802a9e50f40", "08273131e1961d52", "427a8ffa6ed4b374", "78f81de60142c354", "d8c265540748fd0d"], 'tb'),
}
# Single pictures with background baked in, drawn over the background.
FEATHER = {"58aa106b781a206b": 'lrtb'}   # main menu logo

RINGS = {"210c9f54a5a3eac1", "ae7461767859db1f"}             # selection rings (drawn additive)
FACE = {"dcd6ff8ddac2ae8b": 'cross', "cb09214bca8ac109": 'circle', "7370b574a797a6c1": 'square',
        "a0322678c94111a8": 'triangle'}
# Font sheets: text is redrawn by the runtime's vector font, leave them alone.
SKIP = {"ed278220719a54c2", "19da1267ee1843ab"}
# Smooth artwork (no surface grain): gradients, glyph grids, small icons.
NO_GRAIN = {"462e4ff68ada7696", "ed42bbb447d9b221", "74ac7642945e63ae", "c8d73af8c6977c3e", "e59b5003325f883f",
            "e1a5e1cd146ac6b6"}
BUTTON_SIZES = {(64, 62), (48, 46), (40, 40)}


# --------------------------------------------------------------- driver


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('dump')
    ap.add_argument('out')
    ap.add_argument('--scale', type=int, default=8)
    ap.add_argument('--only', help='comma-separated hash prefixes to process')
    args = ap.parse_args()
    sc = args.scale
    os.makedirs(args.out, exist_ok=True)

    by_key = collections.defaultdict(list)
    for f in sorted(glob.glob(os.path.join(args.dump, '*.png'))):
        stem = os.path.splitext(os.path.basename(f))[0].lower()
        m = re.fullmatch(r'([0-9a-f]{16})(?:_([0-9a-f]{8}))?', stem)
        if m:
            by_key[m.group(1)].append((m.group(2), f))
    # Palette variants of one image: the game fades palette art by rewriting
    # the palette, and the runtime follows that by tinting the HD image with
    # the current palette's mean colour. So one image per upload is made from
    # its brightest palette (the unfaded one); a palette that changes the hue
    # (not just the brightness) gets its own <hash>_<clut>.png as well.
    jobs = {}
    for k, vs in by_key.items():
        means = []
        for clut, f in vs:
            a = load(f)
            m = a[..., :3][a[..., 3] > 0.5]
            means.append(m.mean(0) if len(m) else np.zeros(3))
        i0 = int(np.argmax([luma(m) for m in means]))
        ref = means[i0] / max(means[i0].sum(), 1e-6)
        job = [(None, vs[i0][1])]
        for (clut, f), m in zip(vs, means):
            if clut is not None and m.sum() > 0.05 and np.abs(m / m.sum() - ref).max() > 0.04:
                job.append((clut, f))
        jobs[k] = job
    only = args.only.split(',') if args.only else None

    def want(k):
        return only is None or any(k.startswith(o) for o in only)

    done = set()
    count = 0

    def emit(key, clut, arr):
        nonlocal count
        save(os.path.join(args.out, f"{key}.png" if clut is None else f"{key}_{clut}.png"), arr)
        count += 1

    # 1. tiled background: reassemble, redraw once, cut
    grid = [row.split() for row in BG_TILES]
    if all(k in by_key for row in grid for k in row) and any(want(k) for row in grid for k in row):
        th, tw = 32, 32
        mosaic = np.zeros((len(grid) * th, len(grid[0]) * tw, 4), np.float32)
        for r, row in enumerate(grid):
            for c, k in enumerate(row):
                mosaic[r * th:(r + 1) * th, c * tw:(c + 1) * tw] = load(jobs[k][0][1])
        hd = redraw(deblock(mosaic, tw, th), sc, seed=7, detail=1.0)
        for r, row in enumerate(grid):
            for c, k in enumerate(row):
                emit(k, None, hd[r * th * sc:(r + 1) * th * sc, c * tw * sc:(c + 1) * tw * sc])
                done.add(k)
        print(f"background: {len(grid[0])}x{len(grid)} tiles")

    # 2. split pictures
    for name, (keys, sides) in STRIPS.items():
        if not all(k in by_key for k in keys) or not any(want(k) for k in keys):
            continue
        parts = [load(jobs[k][0][1]) for k in keys]
        h = parts[0].shape[0]
        if any(p.shape[0] != h for p in parts):
            continue
        hd = feather(redraw(np.concatenate(parts, 1), sc, seed=11, detail=0.4), sc, 6, sides)
        x = 0
        for k, p in zip(keys, parts):
            w = p.shape[1]
            emit(k, None, hd[:, x * sc:(x + w) * sc])
            x += w
            done.add(k)
        print(f"{name}: {len(keys)} pieces")

    # 3. buttons, grouped by size so the dome fit is shared
    groups = collections.defaultdict(list)
    for k, vs in jobs.items():
        if k in done or k in SKIP or not want(k):
            continue
        for clut, f in vs:
            a = load(f)
            if (a.shape[1], a.shape[0]) in BUTTON_SIZES and a[..., 3].min() > 0.5:
                groups[a.shape[:2]].append((k, clut, a))
    for shape, items in groups.items():
        dome = fit_socket([a for _, _, a in items])
        print(f"buttons {shape[1]}x{shape[0]}: {len(items)}, socket centre {dome[0]:.1f},{dome[1]:.1f} r {dome[2]:.1f}")
        for i, (k, clut, a) in enumerate(items):
            emit(k, clut, redraw_button(a, sc, dome, seed=100 + i))
            done.add(k)

    # 4. everything else
    for k, vs in sorted(jobs.items()):
        if k in done or k in SKIP or not want(k):
            continue
        for i, (clut, f) in enumerate(vs):
            a = load(f)
            if k in RINGS:
                hd = redraw_radial(a, sc)
            elif k in FACE:
                hd = face_button(a, sc, FACE[k])
            else:
                big = a.shape[0] * a.shape[1] >= 128 * 64
                hd = redraw(a, sc, seed=200 + i, detail=0.0 if k in NO_GRAIN else (0.6 if big else 0.4))
                if k in FEATHER:
                    hd = feather(hd, sc, 6, FEATHER[k])
            emit(k, clut, hd)
        done.add(k)
    print(f"{count} images written to {args.out}")


if __name__ == '__main__':
    main()
