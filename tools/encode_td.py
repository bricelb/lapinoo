#!/usr/bin/env python3
"""Tile-delta encoder for the Waveshare 1.43C avatar (466x466 RGB, 25 fps).

Usage: encode_td.py neutral.png out_dir name=clip.mp4 ...
  env: Q (JPEG quality, 72 used for v5), THR (tile change threshold, 12 used for v5),
       ZOOM/OX/OY (zoom-crop that pushes the reference image's cream ring off-screen),
       MOVE/DIL/FEATHER (motion mask). v5 command:
  Q=72 THR=12 encode_td.py a.png out attente=attente3.mp4 ecoute=ecoute2.mp4 reflexion=reflexion2.mp4 \
      parole1=p1b.mp4 parole2=parole2b.mp4

Every clip must start and end on the reference image (Seedance 2.5 omni_reference, start = end = reference).
Each clip is composited over ONE shared background (the reference image): shift + per-frame colour fit on the
pixels that never move, and outside a dilated motion mask every frame is exactly the reference. So all loops share
the same background, nothing flickers, and loops chain without a key frame.

File format 'TDV1' (little endian):
  header 16 B: char magic[4]='TDV1'; u16 width=466; u16 height=466; u16 tile=16; u16 tiles_x=30; u16 nloops; u16 reserved
  loop table nloops x 32 B: char name[16]; u16 nframes; u16 flags; u32 offset; u32 size; u32 reserved
    flags bit0 = key loop: clear the framebuffer to black, then draw. Loop 0 'neutre' is the only key loop
    (1 frame = the reference image). The other loops are deltas starting from 'neutre', and their last frame
    snaps back to it exactly, so they can be chained in any order.
  per frame (4-byte aligned): u16 ntiles; u16 reserved; u32 jpeg_len; u16 idx[ntiles] (ty*30+tx); pad to 4;
    jpeg bytes; pad to 4
  The JPEG is baseline 4:2:0, 16 px wide x 16*ntiles high: tile k = rows 16k..16k+15, copied to (tx*16, ty*16).
  Tiles not listed keep their previous content. The framebuffer is 480x480 and the display shows 466x466.
"""
import io
import json
import os
import struct
import subprocess
import sys

import numpy as np
from PIL import Image

S, FPS, T, K = 466, 25, 16, 8          # size, fps, tile, fade length (frames) to the reference at both ends
P = 480; TX = P // T
Z = int(os.environ.get('ZOOM', '478')); OX, OY = int(os.environ.get('OX', '6')), int(os.environ.get('OY', '5'))
Q = int(os.environ.get('Q', '75')); THR = float(os.environ.get('THR', '10'))
MOVE, DIL, FEATHER = float(os.environ.get('MOVE', '14')), int(os.environ.get('DIL', '10')), int(os.environ.get('FEATHER', '6'))
yy, xx = np.mgrid[0:S, 0:S]; MASK = (np.hypot(xx - 232.5, yy - 232.5) < 233)[..., None]


def frames(path, vf_extra=''):
    vf = f'fps={FPS},scale={Z}:{Z}:flags=lanczos,crop={S}:{S}:{OX}:{OY}{vf_extra}'
    raw = subprocess.run(['ffmpeg', '-v', 'error', '-i', path, '-vf', vf, '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'],
                         capture_output=True, check=True).stdout
    return np.frombuffer(raw, np.uint8).reshape(-1, S, S, 3).astype(np.float32)


def pad(f):
    o = np.zeros((P, P, 3), np.uint8); o[:S, :S] = f; return o


def tiles(img):  # (TX,TX,T,T,3)
    return img.reshape(TX, T, TX, T, 3).transpose(0, 2, 1, 3, 4)


def encode_strip(tl):
    strip = np.ascontiguousarray(tl.reshape(-1, T, 3))
    b = io.BytesIO(); Image.fromarray(strip).save(b, 'JPEG', quality=Q, subsampling=2, optimize=True)
    data = b.getvalue()
    dec = np.asarray(Image.open(io.BytesIO(data)).convert('RGB')).reshape(-1, T, T, 3)
    return data, dec


def blur(m, r=6):
    k = np.ones(2 * r + 1) / (2 * r + 1)
    m = np.apply_along_axis(lambda v: np.convolve(v, k, 'same'), 0, m)
    return np.apply_along_axis(lambda v: np.convolve(v, k, 'same'), 1, m)


def dilate(m, r):
    o = m.copy()
    for dy in range(-r, r + 1, 2):
        for dx in range(-r, r + 1, 2):
            if dx * dx + dy * dy <= r * r:
                o |= np.roll(np.roll(m, dy, 0), dx, 1)
    return o


def lock_background(fr, N):
    """Composite the clip's moving part over ONE shared background (the reference N)."""
    med = np.median(fr[::4], axis=0)
    a = med.mean(2); b = N.mean(2)              # global shift by phase correlation
    F = np.fft.fft2(a - a.mean()) * np.conj(np.fft.fft2(b - b.mean())); r = np.fft.ifft2(F / (np.abs(F) + 1e-6)).real
    sy, sx = np.unravel_index(r.argmax(), r.shape); sy = sy if sy < S // 2 else sy - S; sx = sx if sx < S // 2 else sx - S
    if sy or sx:
        fr = np.roll(np.roll(fr, -sy, 1), -sx, 2); med = np.roll(np.roll(med, -sy, 0), -sx, 1)
    sd = fr[::4].std(axis=0).mean(axis=2)
    st = (sd < np.percentile(sd, 50)) & MASK[..., 0]
    for c in range(3):                           # clip-wide colour fit
        g, o = np.polyfit(med[..., c][st], N[..., c][st], 1)
        fr[..., c] = fr[..., c] * g + o; med[..., c] = med[..., c] * g + o
    M = np.abs(fr - med[None]).mean(axis=3).max(axis=0)
    move = dilate(blur(M, 2) > MOVE, DIL)
    ref_px = (~dilate(move, 6)) & MASK[..., 0]   # per-frame exposure fix (the generator drifts mid-clip)
    if ref_px.sum() < 2000:                      # whole-scene effect (storm, clouds): keep its light changes
        print('  whole-frame motion: no per-frame exposure fix', flush=True)
    for i in range(len(fr) if ref_px.sum() >= 2000 else 0):
        for c in range(3):
            g, o = np.polyfit(fr[i, ..., c][ref_px], N[..., c][ref_px], 1)
            fr[i, ..., c] = fr[i, ..., c] * g + o
    al = np.clip(blur(move.astype(np.float32), FEATHER) * 1.6, 0, 1)[..., None]
    print('  shift (%d,%d), shared background on %.0f%% of pixels' % (sy, sx, 100 * (al == 0).mean()), flush=True)
    return N[None] + al[None] * (fr - N[None])


def main():
    neutral, out = sys.argv[1], sys.argv[2]; os.makedirs(out, exist_ok=True)
    N = np.asarray(Image.open(neutral).convert('RGB').resize((Z, Z), Image.LANCZOS), np.float32)[OY:OY + S, OX:OX + S]
    Nm = (N * MASK).clip(0, 255).round().astype(np.uint8)
    loops = []; blob = bytearray(); report = {}; recon_all = []
    specs = [('neutre', None)] + [tuple(sp.split('=', 1)) for sp in sys.argv[3:]]
    recN = refN = None
    for name, path in specs:
        if path is None:
            fr = Nm[None]; n = 1
        else:
            fr = frames(path, ',hqdn3d=2:2:6:6')[1:]          # drop frame 0
            n = len(fr)
            fr = lock_background(fr, N)
            for i in range(K):                                  # fade in/out to the reference
                a = (i + 1) / (K + 1)
                fr[i] = N * (1 - a) + fr[i] * a
                fr[n - 1 - i] = N * (1 - a) + fr[n - 1 - i] * a
            fr = (fr * MASK).clip(0, 255).round().astype(np.uint8)
            fr[-1] = Nm                                         # snap back to the shared key frame
        start = len(blob); rec = None; sizes = []; counts = []
        for fi, f in enumerate(fr):
            cur = tiles(pad(f)).astype(np.int16)
            diff = None
            if rec is None and recN is None:                    # the key frame: every non-black tile
                rec = np.zeros_like(cur); ref = np.zeros_like(cur)
                sel = cur.reshape(TX, TX, -1).max(axis=2) > 0
            else:
                if rec is None:
                    rec = recN.copy(); ref = refN.copy()
                # compare against the source of the last sent tile (JPEG error does not count)
                diff = np.abs(cur - ref).mean(axis=4).max(axis=(2, 3))
                sel = diff > (2 if fi == n - 1 else THR)
            idx = np.argwhere(sel)
            data = b''
            if len(idx):
                data, dec = encode_strip(cur[sel].clip(0, 255).astype(np.uint8))
                rec[sel] = dec; ref[sel] = cur[sel]
            ids = [int(ty * TX + tx) for ty, tx in idx]
            fb = struct.pack('<HHI', len(ids), 0, len(data)) + struct.pack(f'<{len(ids)}H', *ids)
            fb += b'\0' * (-len(fb) % 4) + data; fb += b'\0' * (-len(fb) % 4)
            blob += fb; sizes.append(len(fb)); counts.append(len(ids))
            recon_all.append(rec.transpose(0, 2, 1, 3, 4).reshape(P, P, 3)[:S, :S].clip(0, 255).astype(np.uint8))
        if path is None:
            recN, refN = rec.copy(), ref.copy()
        loops.append((name, n, start, len(blob) - start))
        report[name] = dict(frames=n, bytes=len(blob) - start, first_frame_bytes=sizes[0],
                            mean_frame_bytes=float(np.mean(sizes)), max_frame_bytes=max(sizes),
                            mean_tiles=float(np.mean(counts)), max_tiles=max(counts))
        print(name, report[name], flush=True)
    hdr = struct.pack('<4sHHHHHH', b'TDV1', S, S, T, TX, len(loops), 0)
    base = len(hdr) + 32 * len(loops)
    table = b''.join(struct.pack('<16sHHIII', nm.encode()[:16], n, 1 if nm == 'neutre' else 0, base + off, sz, 0)
                     for nm, n, off, sz in loops)
    with open(os.path.join(out, 'avatar.tdv'), 'wb') as f:
        f.write(hdr + table + blob)
    total = base + len(blob)
    report.update(_total_bytes=total, _budget_pct=round(100 * total / 5177344, 1), _Q=Q, _THR=THR)
    json.dump(report, open(os.path.join(out, 'report.json'), 'w'), indent=1)
    p = subprocess.Popen(['ffmpeg', '-v', 'error', '-y', '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-s', f'{S}x{S}',
                          '-r', str(FPS), '-i', '-', '-c:v', 'libx264', '-crf', '16', '-pix_fmt', 'yuv420p',
                          os.path.join(out, 'recon_preview.mp4')], stdin=subprocess.PIPE)
    for r in recon_all:
        p.stdin.write(r.tobytes())
    p.stdin.close(); p.wait()
    print('TOTAL', total, report['_budget_pct'], '%')


if __name__ == '__main__':
    main()
