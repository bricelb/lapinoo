#!/usr/bin/env python3
"""Render the boot 'spiral' intro: the office scene appears from black through a widening spiral iris
while the picture untwists (a swirl warp that fades out). Writes an mp4 that encode360.py takes as an intro.

Usage: spiral_intro.py ref.png out.mp4 [seconds]
"""
import sys

import imageio_ffmpeg
import numpy as np
from PIL import Image

ref, out = sys.argv[1], sys.argv[2]
secs = float(sys.argv[3]) if len(sys.argv) > 3 else 3.2
N, FPS = 960, 24
img = np.asarray(Image.open(ref).convert('RGB').resize((N, N), Image.LANCZOS), np.float32)
yy, xx = np.mgrid[0:N, 0:N].astype(np.float32)
cx = cy = (N - 1) / 2
dx, dy = xx - cx, yy - cy
r = np.hypot(dx, dy) / (N / 2)            # 0 at the centre, 1 at the edge of the round screen
th = np.arctan2(dy, dx)
nf = int(secs * FPS)
w = imageio_ffmpeg.write_frames(out, (N, N), fps=FPS, quality=9, macro_block_size=16)
w.send(None)
for i in range(nf + 12):                    # 12 still frames at the end: the encoder fades into the key frame
    t = min(1.0, i / (nf - 1))
    e = 1 - (1 - t) ** 3                    # ease out
    # swirl: rotation that decreases with radius and vanishes as the intro ends
    twist = (1 - e) * 7.0 * (1 - np.clip(r, 0, 1)) ** 1.5
    a = th + twist
    sx = np.clip(cx + r * (N / 2) * np.cos(a), 0, N - 1).astype(np.int32)
    sy = np.clip(cy + r * (N / 2) * np.sin(a), 0, N - 1).astype(np.int32)
    f = img[sy, sx]
    # spiral iris: a two-armed spiral band whose opening grows from the centre outwards
    reach = e * 1.25                         # radius already uncovered
    arm = ((th / (2 * np.pi) * 2 + r * 3.0 - t * 4.0) % 1.0)   # position across the spiral arms
    # inside the spiral arms the picture shows through ahead of the iris
    band = np.clip((0.5 - np.abs(arm - 0.5)) * 6 - 1.2, 0, 1)
    soft = np.clip((reach - r) / 0.18 + band * np.clip(reach + 0.5 - r, 0, 1) * (1 - e) * 1.5, 0, 1)
    m = np.clip(soft * (0.4 + 0.6 * e) + e ** 4, 0, 1)
    f = f * m[..., None]
    w.send(np.clip(f, 0, 255).astype(np.uint8).tobytes())
w.close()
print('frames', nf + 12)
