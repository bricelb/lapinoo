#!/usr/bin/env python3
"""Encode new Seedance clips into a 360 px TDV1 pack for the ESP32-S3-Touch-LCD-1.85B
(or another size with env SIZE, e.g. SIZE=410 for the 410 x 410 animation area of the AMOLED 2.06 "06").

Usage:
  encode360.py ref.png out.tdv [--base pack.tdv | --key pack.tdv] name=clip.mp4[@intro] ...

  ref.png   the reference image every clip starts and ends on (Seedance omni_reference, start = end = ref)
  --base    append to an existing 360 px pack: its loops are copied byte for byte and the new loops are
            deltas from its 'neutre' key frame (so they chain with the old loops). Without --base, a new pack
            is written whose 'neutre' key frame is ref.png (e.g. the game scene played from the SD card).
  --key     like --base, but only the base's 'neutre' loop is copied (a pack of extra loops for the SD card
            that chain with the flash pack, e.g. intros and surprises).
  @to=P.tdv the clip ends on another pack's 'neutre' (a transition back to the office scene); implies @intro
  @intro    the clip starts elsewhere (empty desk, dark room, spiral...) and ends on the key frame: no fade-in,
            no background lock, and its first frame is sent whole (loop flag 1) so it can play from any screen.

The clip work is encode_td.py's (466 px crop of the zoomed reference, background locked on the reference,
8-frame fades at both ends, last frame snapped to the key frame); each finished frame is then scaled to
360 px like resize_td.py and encoded as 16 px tile deltas. env: Q (85), THR (8).
Writes out.tdv, out.tdv.json (sizes) and out.tdv.png (first / middle / last frame of each loop, as decoded).
"""
import json
import os
import struct
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import encode_td as E          # 466 px clip pipeline (frames, lock_background, geometry)
import resize_td as R          # TDV1 reading / decoding / tile encoding

S, T = int(os.environ.get('SIZE', '360')), 16
TX = (S + T - 1) // T
P = TX * T
THR = float(os.environ.get('THR', '8'))
yy, xx = np.mgrid[0:S, 0:S]
MASK = (np.hypot(xx - (S - 1) / 2, yy - (S - 1) / 2) < S / 2)[..., None]


def to360(f466):
    img = Image.fromarray(np.clip(f466, 0, 255).round().astype(np.uint8)).resize((S, S), Image.LANCZOS)
    o = np.zeros((P, P, 3), np.uint8)
    o[:S, :S] = (np.asarray(img) * MASK).astype(np.uint8)
    return o


def encode_frames(fr, rec, ref, key):
    blob = bytearray(); counts = []
    n = len(fr)
    for fi, f in enumerate(fr):
        cur = R.tiles(f, TX).astype(np.int16)
        if key and fi == 0:
            sel = cur.reshape(TX, TX, -1).max(axis=2) > 0
        else:
            diff = np.abs(cur - ref).mean(axis=4).max(axis=(2, 3))
            sel = diff > (2 if fi == n - 1 else THR)
        idx = np.argwhere(sel)
        data = b''
        if len(idx):
            data, dec = R.encode_strip(cur[sel].clip(0, 255).astype(np.uint8))
            rec[sel] = dec; ref[sel] = cur[sel]
        ids = [int(ty * TX + tx) for ty, tx in idx]
        fb = struct.pack('<HHI', len(ids), 0, len(data)) + struct.pack(f'<{len(ids)}H', *ids)
        fb += b'\0' * (-len(fb) % 4) + data
        fb += b'\0' * (-len(fb) % 4)
        blob += fb; counts.append(len(ids))
    return bytes(blob), counts


def main():
    args = sys.argv[1:]
    ref_png, out = args[0], args[1]
    base = None
    rest = args[2:]
    only_key = False
    if rest and rest[0] in ('--base', '--key'):
        only_key = rest[0] == '--key'
        base, rest = rest[1], rest[2:]
    N466 = np.asarray(Image.open(ref_png).convert('RGB').resize((E.Z, E.Z), Image.LANCZOS), np.float32)[E.OY:E.OY + E.S, E.OX:E.OX + E.S]
    loops = []      # (name, n, flags, bytes)
    report = {}
    if base:
        b, W, tx, bl = R.read_pack(base)
        assert W == S and tx == TX, 'base pack is not %d px' % S
        for name, n, flags, off, size in bl:
            if not only_key or name == 'neutre':
                loops.append((name, n, flags, b[off:off + size]))
        k = [l for l in bl if l[0] == 'neutre'][0]
        keyfb = R.decode_loop(b, TX, k[3], 1, np.zeros((P, P, 3), np.uint8))[0]
        print('base: %d loops copied; neutre differs from ref.png by %.1f on average' %
              (len(bl), np.abs(keyfb.astype(float) - to360(N466).astype(float))[:S, :S][MASK[..., 0]].mean()))
    else:
        keyfb = to360(N466)
        rec = np.zeros((TX, TX, T, T, 3), np.int16); ref = rec.copy()
        data, counts = encode_frames([keyfb], rec, ref, True)
        loops.append(('neutre', 1, 1, data))
        keyfb = rec.transpose(0, 2, 1, 3, 4).reshape(P, P, 3).astype(np.uint8)
    key_tiles = R.tiles(keyfb, TX).astype(np.int16)
    for spec in rest:
        name, path = spec.split('=', 1)
        path, *opts = path.split('@')
        to = next((o[3:] for o in opts if o.startswith('to=')), None)
        intro = 'intro' in opts or to is not None
        target = None
        if to:
            tb, _, _, tl = R.read_pack(to)
            tk = [l for l in tl if l[0] == 'neutre'][0]
            target = R.decode_loop(tb, TX, tk[3], 1, np.zeros((P, P, 3), np.uint8))[0]
        print('clip', name, '(intro)' if intro else '', flush=True)
        fr = E.frames(path, ',hqdn3d=2:2:6:6')[1:]
        n = len(fr)
        if not intro:
            fr = E.lock_background(fr, N466)
        for i in range(E.K):
            a = (i + 1) / (E.K + 1)
            if not intro:
                fr[i] = N466 * (1 - a) + fr[i] * a
            if target is None:
                fr[n - 1 - i] = N466 * (1 - a) + fr[n - 1 - i] * a
        # the key frame is the base pack's (or ref.png's) JPEG rendering: shift every frame by the difference,
        # so pixels that match the reference land exactly on the key frame and only the motion is re-sent
        delta = keyfb.astype(np.int16) - to360(N466).astype(np.int16)
        f360 = [np.clip(to360(f).astype(np.int16) + delta, 0, 255).astype(np.uint8) for f in fr]
        if target is not None:   # ends on the other scene: fade into its key frame in 360 px
            f360 = [np.clip(to360(f), 0, 255).astype(np.uint8) for f in fr]
            for i in range(E.K):
                a = (i + 1) / (E.K + 1)
                f360[n - 1 - i] = (target * (1 - a) + f360[n - 1 - i] * a).astype(np.uint8)
            f360[-1] = target.copy()
        else:
            f360[-1] = keyfb.copy()                    # snap back to the key frame exactly
        rec = key_tiles.copy(); ref = key_tiles.copy()
        data, counts = encode_frames(f360, rec, ref, intro)
        loops.append((name, n, 1 if intro else 0, data))
        report[name] = dict(frames=n, bytes=len(data), mean_tiles=round(float(np.mean(counts)), 1), max_tiles=max(counts))
        print(' ', report[name], flush=True)
    hb = 16 + 32 * len(loops)
    hdr = struct.pack('<4sHHHHHH', b'TDV1', S, S, T, TX, len(loops), 0)
    tbl = b''; blob = b''
    for name, n, fl, data in loops:
        tbl += struct.pack('<16sHHIII', name.encode()[:16], n, fl, hb + len(blob), len(data), 0)
        blob += data
    open(out, 'wb').write(hdr + tbl + blob)
    report['_total_bytes'] = hb + len(blob)
    json.dump(report, open(out + '.json', 'w'), indent=1)
    # contact sheet of the new loops, decoded from the written file (sleep loops are skipped)
    rb = hdr + tbl + blob
    new = [l for l in loops if l[0] in report or l[0] == 'neutre']
    sheet = Image.new('RGB', (3 * S, len(new) * S))
    _, _, _, rl = R.read_pack(out)
    row = 0
    for name, n, fl, off, size in rl:
        if name not in report and name != 'neutre':
            continue
        fbo = np.zeros((P, P, 3), np.uint8) if fl & 1 else keyfb.copy()
        fr = R.decode_loop(rb, TX, off, n, fbo)
        for col, k in enumerate((0, n // 2, n - 1)):
            sheet.paste(Image.fromarray(fr[k][:S, :S]), (col * S, row * S))
        row += 1
    sheet.save(out + '.png')
    print('TOTAL', hb + len(blob))


if __name__ == '__main__':
    main()
