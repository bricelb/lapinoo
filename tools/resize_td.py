#!/usr/bin/env python3
"""Resize a TDV1 avatar pack (e.g. the 466 px v7 pack of the 1.43C) to another round panel size (default 360 px,
ESP32-S3-Touch-LCD-1.85B), without going back to the source clips.

Usage: resize_td.py in.tdv out_dir [size]      env: Q (JPEG quality, 85), THR (tile change threshold, 8)

Every frame of every loop is rebuilt exactly as the watch shows it (key frame, then tile deltas), scaled with
Lanczos, masked to the round panel, and re-encoded as TDV1 at the new size (same loops, names, flags and order).
The background-locking and seam work of encode_td.py is already baked into the input frames, so it is kept:
loops still start and end on the same reference pose. Loops that do not start from 'neutre' (dodo and reveil start
from the last frame of endort) are rebuilt and re-encoded from that pose, so the sleep seams stay exact.

Output: out_dir/avatar.tdv, out_dir/report.json, out_dir/sheet.png (first/middle/last frame of each loop).
Format: see encode_td.py (header w/h = size, tiles_x = ceil(size / 16), framebuffer stride tiles_x * 16).
"""
import io
import json
import os
import struct
import sys

import numpy as np
from PIL import Image

T = 16
Q = int(os.environ.get('Q', '85'))
THR = float(os.environ.get('THR', '8'))
STARTS = {'dodo': 'endort', 'reveil': 'endort'}   # loop -> loop whose last frame it starts from (default: neutre)


def read_pack(path):
    b = open(path, 'rb').read()
    magic, w, h, tile, tx, nl, _ = struct.unpack_from('<4sHHHHHH', b, 0)
    assert magic == b'TDV1' and tile == T, 'not a TDV1 pack'
    loops = []
    for i in range(nl):
        name, n, flags, off, size, _ = struct.unpack_from('<16sHHIII', b, 16 + 32 * i)
        loops.append((name.rstrip(b'\0').decode(), n, flags, off, size))
    return b, w, tx, loops


def decode_loop(b, tx, off, n, fb):
    """Play n frames starting at byte offset off onto fb (P x P x 3, modified in place); return the frames."""
    out = []
    for _ in range(n):
        nt, _, jl = struct.unpack_from('<HHI', b, off)
        ids = struct.unpack_from(f'<{nt}H', b, off + 8)
        hdr = (8 + 2 * nt + 3) & ~3
        if nt:
            strip = np.asarray(Image.open(io.BytesIO(b[off + hdr:off + hdr + jl])).convert('RGB')).reshape(-1, T, T, 3)
            for k, i in enumerate(ids):
                ty, tx_ = divmod(i, tx)
                fb[ty * T:(ty + 1) * T, tx_ * T:(tx_ + 1) * T] = strip[k]
        off += hdr + ((jl + 3) & ~3)
        out.append(fb.copy())
    return out


def tiles(img, tx):
    return img.reshape(tx, T, tx, T, 3).transpose(0, 2, 1, 3, 4)


def encode_strip(tl):
    strip = np.ascontiguousarray(tl.reshape(-1, T, 3))
    bio = io.BytesIO()
    Image.fromarray(strip).save(bio, 'JPEG', quality=Q, subsampling=2, optimize=True)
    data = bio.getvalue()
    return data, np.asarray(Image.open(io.BytesIO(data)).convert('RGB')).reshape(-1, T, T, 3)


def main():
    src, out = sys.argv[1], sys.argv[2]
    S = int(sys.argv[3]) if len(sys.argv) > 3 else 360
    TX = (S + T - 1) // T
    P = TX * T
    os.makedirs(out, exist_ok=True)
    b, W, TXI, loops = read_pack(src)
    PI = TXI * T
    yy, xx = np.mgrid[0:S, 0:S]
    c = (S - 1) / 2
    mask = (np.hypot(xx - c, yy - c) < S / 2)[..., None]

    def scale(f):
        img = Image.fromarray(f[:W, :W]).resize((S, S), Image.LANCZOS)
        o = np.zeros((P, P, 3), np.uint8)
        o[:S, :S] = (np.asarray(img) * mask).astype(np.uint8)
        return o

    # 1) rebuild every source frame as shown on the watch
    end_fb, src_frames = {}, {}
    for name, n, flags, off, size in loops:
        if flags & 1:
            fb = np.zeros((PI, PI, 3), np.uint8)
        else:
            fb = end_fb[STARTS.get(name, 'neutre')].copy()
        fr = decode_loop(b, TXI, off, n, fb)
        end_fb[name] = fr[-1]
        src_frames[name] = [scale(f) for f in fr]
        print(f'decoded {name}: {n} frames', flush=True)

    # 2) re-encode at the new size
    blob = bytearray(); table = []; report = {}; state = {}
    for name, n, flags, off, size in loops:
        fr = src_frames[name]
        if flags & 1:
            rec = np.zeros((TX, TX, T, T, 3), np.int16); ref = rec.copy()
        else:
            rec, ref = (x.copy() for x in state[STARTS.get(name, 'neutre')])
        start = len(blob); sizes = []; counts = []
        for fi, f in enumerate(fr):
            cur = tiles(f, TX).astype(np.int16)
            if flags & 1 and fi == 0:
                sel = cur.reshape(TX, TX, -1).max(axis=2) > 0
            else:
                diff = np.abs(cur - ref).mean(axis=4).max(axis=(2, 3))
                sel = diff > (2 if fi == n - 1 else THR)   # last frame: snap back to the pose exactly
            idx = np.argwhere(sel)
            data = b''
            if len(idx):
                data, dec = encode_strip(cur[sel].clip(0, 255).astype(np.uint8))
                rec[sel] = dec; ref[sel] = cur[sel]
            ids = [int(ty * TX + tx) for ty, tx in idx]
            fb = struct.pack('<HHI', len(ids), 0, len(data)) + struct.pack(f'<{len(ids)}H', *ids)
            fb += b'\0' * (-len(fb) % 4) + data
            fb += b'\0' * (-len(fb) % 4)
            blob += fb; sizes.append(len(fb)); counts.append(len(ids))
        state[name] = (rec.copy(), ref.copy())
        table.append((name, n, flags, start, len(blob) - start))
        report[name] = dict(frames=n, bytes=len(blob) - start, mean_frame_bytes=round(float(np.mean(sizes))),
                            max_frame_bytes=max(sizes), mean_tiles=round(float(np.mean(counts)), 1), max_tiles=max(counts))
        print(name, report[name], flush=True)
    base = 16 + 32 * len(table)
    hdr = struct.pack('<4sHHHHHH', b'TDV1', S, S, T, TX, len(table), 0)
    tbl = b''.join(struct.pack('<16sHHIII', nm.encode()[:16], n, fl, base + o, sz, 0) for nm, n, fl, o, sz in table)
    with open(os.path.join(out, 'avatar.tdv'), 'wb') as f:
        f.write(hdr + tbl + blob)
    report.update(_total_bytes=base + len(blob), _size=S, _Q=Q, _THR=THR, _source=os.path.basename(src))
    json.dump(report, open(os.path.join(out, 'report.json'), 'w'), indent=1)

    # 3) contact sheet of the decoded output (first / middle / last frame per loop)
    check = {}
    sheet = Image.new('RGB', (3 * S, len(table) * S))
    rb = bytes(hdr + tbl + blob)
    for r, (nm, n, fl, o, sz) in enumerate(table):
        fbo = np.zeros((P, P, 3), np.uint8) if fl & 1 else check[STARTS.get(nm, 'neutre')].copy()
        fr = decode_loop(rb, TX, base + o, n, fbo)
        check[nm] = fr[-1]
        for col, k in enumerate((0, n // 2, n - 1)):
            sheet.paste(Image.fromarray(fr[k][:S, :S]), (col * S, r * S))
    sheet.save(os.path.join(out, 'sheet.png'))
    print('TOTAL', base + len(blob))


if __name__ == '__main__':
    main()
