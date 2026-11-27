"""HD skies for the races: one equirectangular panorama per track
(hd/sky_<track>.png, 360 x 180 degrees, zenith at the top), drawn with the
sky model of tools/hd_scenes.py (gradient, sun, clouds on a plane, stars)
and the same lighting each track's rendered photo uses.

The runtime (render_d3d11.cpp) draws it in place of the game's sky dome: it
looks the panorama up per pixel from the race camera's direction, so it
stays put as the camera turns and is sharp at any resolution.

    py tools/hd_sky.py <out folder> [--only pine_hills,...] [--size 4096x2048]
"""
import argparse
import math
import os
import sys
import time
from concurrent.futures import ProcessPoolExecutor

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import hd_scenes as hs  # noqa: E402

F32 = np.float32
SKY_EXPOSURE = 0.85   # a touch darker than the photos: the sky fills a third of the screen


def _rows(args):
    name, W, H, y0, y1 = args
    sc = hs.SCENES[name]()
    ys, xs = np.mgrid[y0:y1, 0:W].astype(F32)
    az = ((xs + 0.5) / W - 0.5) * 2 * math.pi
    el = (0.5 - (ys + 0.5) / H) * math.pi
    d = np.stack([np.cos(el) * np.sin(az), np.sin(el), np.cos(el) * np.cos(az)], -1).reshape(-1, 3).astype(F32)
    o = np.broadcast_to(np.array(sc.cam, F32), d.shape).copy()
    c = sc.sky(o, d)
    # clouds fade into the clear sky gradient near the horizon (sampled at
    # grazing angles they break up into streaks)
    clouds, sc.clouds = sc.clouds, 0.0
    clear = sc.sky(o, d)
    sc.clouds = clouds
    w = hs.smooth(d[:, 1] / 0.12)[:, None]
    c = clear * (1 - w) + c * w
    # below the horizon: the haze colour darkening towards the ground (only
    # seen through gaps in the scenery)
    below = d[:, 1] < 0
    k = np.clip(-d[below, 1] * 4, 0, 1)[:, None]
    fogc = hs.col(*(sc.fog_col or sc.sky_hor))
    c[below] = fogc[None] * (1 - 0.5 * k)
    return y0, c.reshape(y1 - y0, W, 3)


def tone(sc, hdr):
    img = hdr * sc.exposure * SKY_EXPOSURE
    bright = np.clip(img - 1.0, 0, 8)
    W = img.shape[1]
    img = img + hs.blur(bright, max(2, W // 400)) * 0.4
    img = hs.aces(img) ** (1 / 2.2)
    g = sc.grade
    lum = (img * hs.col(0.299, 0.587, 0.114)).sum(2, keepdims=True)
    img = lum + (img - lum) * g.get('sat', 1.0)
    img = (img - 0.5) * g.get('contrast', 1.0) + 0.5
    img = img * hs.col(*g.get('gain', (1, 1, 1))) + hs.col(*g.get('lift', (0, 0, 0)))
    return np.clip(img, 0, 1)


def render(name, W, H):
    chunk = 32
    jobs = [(name, W, H, y, min(H, y + chunk)) for y in range(0, H, chunk)]
    hdr = np.zeros((H, W, 3), F32)
    with ProcessPoolExecutor(max_workers=os.cpu_count()) as ex:
        for y0, rows in ex.map(_rows, jobs):
            hdr[y0:y0 + rows.shape[0]] = rows
    return tone(hs.SCENES[name](), hdr)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('--only')
    ap.add_argument('--size', default='4096x2048')
    a = ap.parse_args()
    W, H = map(int, a.size.split('x'))
    os.makedirs(a.out, exist_ok=True)
    for n in (a.only.split(',') if a.only else list(hs.SCENES)):
        t0 = time.time()
        img = render(n, W, H)
        Image.fromarray((img * 255 + 0.5).astype(np.uint8)).save(os.path.join(a.out, f'sky_{n}.png'))
        print(f'sky_{n}: {time.time() - t0:.1f}s')


if __name__ == '__main__':
    main()
