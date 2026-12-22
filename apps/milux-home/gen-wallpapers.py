#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
"""Generates the stock MiLux wallpapers (original abstract artwork, CC0).

Each design is rendered natively for both orientations of the Mi Pad 1 panel
(1536x2048 portrait, 2048x1536 landscape) so nothing gets cropped away on rotation;
milux-home switches between <name>-portrait.jpg and <name>-landscape.jpg by itself.

    python3 gen-wallpapers.py [outdir [name...]]      (needs numpy + Pillow)
aurora-light is the day variant of aurora, used by milux-home in the light scheme.
"""
import os
import sys

import numpy as np
from PIL import Image

OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "wallpapers")


def rgb(h):
    return np.array([(h >> 16) & 255, (h >> 8) & 255, h & 255], np.float32) / 255.0


def grid(w, h):
    y, x = np.mgrid[0:h, 0:w].astype(np.float32)
    s = float(max(w, h))
    return x / s, y / s, w / s, h / s      # normalised so shapes keep their size on rotation


def finish(img, seed, grain=0.008):
    rng = np.random.default_rng(seed)
    img = img + rng.normal(0, grain, img.shape[:2])[..., None].astype(np.float32)   # film grain, kills banding
    img = np.clip(img, 0, 1) ** (1 / 1.0)
    return Image.fromarray((img * 255 + 0.5).astype(np.uint8), "RGB")


def vignette(x, y, W, H, k=0.55):
    d = ((x - W / 2) / W) ** 2 + ((y - H / 2) / H) ** 2
    return (1 - k * d * 1.6)[..., None]


def aurora(w, h, seed=1):
    x, y, W, H = grid(w, h)
    t = y / H
    img = (rgb(0x0b0d1a) * (1 - t)[..., None] + rgb(0x120f24) * t[..., None])
    ribbons = [  # (centre as fraction of height, amplitude, frequency, phase, width, colour, strength)
        (0.30, 0.060, 2.1, 0.4, 0.030, 0x4f7cff, 0.85),
        (0.38, 0.050, 1.6, 2.2, 0.050, 0x2ec5c5, 0.45),
        (0.47, 0.070, 1.3, 4.1, 0.040, 0x8a5cff, 0.55),
        (0.56, 0.040, 2.6, 1.1, 0.022, 0x4f7cff, 0.35),
    ]
    for cy, amp, fr, ph, wd, col, k in ribbons:
        c = cy * H + amp * np.sin(x / W * fr * np.pi * 2 + ph) + 0.02 * np.sin(x / W * 7.3 + ph * 2)
        d = y - c
        # bright core plus a long soft curtain above it, like an aurora
        core = np.exp(-(d / wd) ** 2)
        curtain = np.where(d < 0, np.exp(d / (wd * 6)), np.exp(-d / (wd * 1.2))) * 0.35
        img += (core * 0.55 + curtain)[..., None] * rgb(col) * k
    img *= vignette(x, y, W, H)
    return finish(img, seed)


def aurora_light(w, h, seed=1):
    """the day variant of aurora (milux-home picks <name>-light-<orientation>.jpg in the light scheme)"""
    x, y, W, H = grid(w, h)
    t = y / H
    img = (rgb(0xcfe3ff) * (1 - t)[..., None] + rgb(0xf3e8ff) * t[..., None])
    ribbons = [
        (0.30, 0.060, 2.1, 0.4, 0.030, 0x3d6dff, 0.55),
        (0.38, 0.050, 1.6, 2.2, 0.050, 0x14b8b8, 0.35),
        (0.47, 0.070, 1.3, 4.1, 0.040, 0x8a5cff, 0.40),
        (0.56, 0.040, 2.6, 1.1, 0.022, 0x3d6dff, 0.25),
    ]
    for cy, amp, fr, ph, wd, col, k in ribbons:
        c = cy * H + amp * np.sin(x / W * fr * np.pi * 2 + ph) + 0.02 * np.sin(x / W * 7.3 + ph * 2)
        d = y - c
        core = np.exp(-(d / wd) ** 2)
        curtain = np.where(d < 0, np.exp(d / (wd * 6)), np.exp(-d / (wd * 1.2))) * 0.35
        a = (core * 0.55 + curtain)[..., None] * k
        img = img * (1 - a) + rgb(col) * a          # tinted, not added: the sky is already bright
    img = 1 - (1 - img) * (2 - vignette(x, y, W, H, 0.35))   # a soft darker edge
    return finish(img, seed, 0.006)


def dunes(w, h, seed=2):
    x, y, W, H = grid(w, h)
    t = y / H
    sky = rgb(0x0a0c18) * (1 - t)[..., None] + rgb(0x2a1f4d) * t[..., None]
    img = sky.copy()
    # soft moon glow
    mx, my = W * 0.72, H * 0.22
    d2 = ((x - mx) ** 2 + (y - my) ** 2)
    img += np.exp(-d2 / 0.004)[..., None] * rgb(0xdfe6ff) * 0.9
    img += np.exp(-d2 / 0.05)[..., None] * rgb(0x4f7cff) * 0.30
    layers = [  # (base height fraction, amplitude, freq, phase, top colour, bottom colour)
        (0.52, 0.040, 1.2, 0.3, 0x2b3a7a, 0x1a2150),
        (0.61, 0.050, 1.7, 2.0, 0x24306a, 0x151a3e),
        (0.70, 0.045, 1.1, 4.0, 0x1c2457, 0x10132e),
        (0.80, 0.055, 1.9, 1.4, 0x151a42, 0x0b0d22),
        (0.90, 0.035, 1.4, 5.1, 0x0e1130, 0x07081a),
    ]
    for base, amp, fr, ph, top, bot in layers:
        edge = base * H + amp * np.sin(x / W * fr * np.pi * 2 + ph) + amp * 0.35 * np.sin(x / W * fr * 5.1 + ph * 3)
        inside = y > edge
        aa = np.clip((y - edge) * max(w, h) + 0.5, 0, 1)   # 1 px anti-aliased edge
        g = np.clip((y - edge) / (H - edge + 1e-6), 0, 1)
        col = rgb(top) * (1 - g)[..., None] + rgb(bot) * g[..., None]
        rim = np.exp(-np.maximum(y - edge, 0) / 0.004) * 0.25    # thin moon-lit rim
        col = col + rim[..., None] * rgb(0x6f8cff)
        img = np.where(inside[..., None], img * (1 - aa[..., None]) + col * aa[..., None], img)
    img *= vignette(x, y, W, H, 0.4)
    return finish(img, seed)


def orbs(w, h, seed=3):
    x, y, W, H = grid(w, h)
    t = (x / W * 0.3 + y / H * 0.7)
    img = rgb(0x0c0d14) * (1 - t)[..., None] + rgb(0x161226) * t[..., None]
    rng = np.random.default_rng(42)          # same layout in both orientations (relative positions)
    pal = [0x4f7cff, 0x8a5cff, 0x2ec5c5, 0x3f5bd9, 0xb05cff]
    for i in range(14):
        cx, cy = rng.uniform(0.05, 0.95) * W, rng.uniform(0.05, 0.95) * H
        r = rng.uniform(0.06, 0.22)
        k = rng.uniform(0.06, 0.20)
        col = rgb(pal[i % len(pal)])
        d = np.sqrt((x - cx) ** 2 + (y - cy) ** 2)
        disc = np.clip((r - d) / (r * 0.35), 0, 1) ** 1.5          # soft-edged bokeh disc
        halo = np.exp(-(d / (r * 1.6)) ** 2) * 0.25
        img = img + (disc * k + halo * k)[..., None] * col
    img *= vignette(x, y, W, H, 0.5)
    return finish(img, seed)


def main():
    os.makedirs(OUT, exist_ok=True)
    only = sys.argv[2:]                       # gen-wallpapers.py outdir [name...]: only these designs
    for name, fn in (("aurora", aurora), ("aurora-light", aurora_light), ("dunes", dunes), ("orbs", orbs)):
        if only and name not in only:
            continue
        for orient, (w, h) in (("portrait", (1536, 2048)), ("landscape", (2048, 1536))):
            p = os.path.join(OUT, f"{name}-{orient}.jpg")
            fn(w, h).save(p, quality=90, optimize=True, progressive=False, subsampling="4:2:0")
            print(p, os.path.getsize(p))


if __name__ == "__main__":
    main()
