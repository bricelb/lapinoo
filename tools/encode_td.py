#!/usr/bin/env python3
"""Tile-delta encoder for the Waveshare 1.43C avatar (466x466 RGB, 25 fps).
Usage: encode_td.py neutral.png out_dir name=clip.mp4[@A>B] ...
  A>B are poses, default N>N (the neutral key frame). Sleep loops: endort=x.mp4@N>S dodo=y.mp4@S>S reveil=z.mp4@S>N
  (a held pose such as S takes its plate from its own clip; reveil can be endort played backwards).
  env: Q (JPEG quality, default 75; 72 used for the packs), THR (tile change threshold, default 10; 12 used),
       ZOOM/OX/OY (zoom-crop that pushes the reference image's cream ring off-screen), MOVE/DIL/FEATHER (motion mask).
  Budget: the 1.43C avatar partition is 0x530000 bytes (firmware-43c/partitions.csv).
File format 'TDV1' (little endian):
  header 16 B: char magic[4]='TDV1'; u16 width=466; u16 height=466; u16 tile=16; u16 tiles_x=30; u16 nloops; u16 reserved
  loop table nloops x 32 B: char name[16]; u16 nframes; u16 flags(bit0=first frame is key); u32 offset; u32 size; u32 reserved
  per frame (4-byte aligned): u16 ntiles; u16 reserved; u32 jpeg_len; u16 idx[ntiles] (ty*30+tx); pad to 4; jpeg bytes; pad to 4
  The jpeg is baseline 4:2:0, 16 px wide x 16*ntiles high: tile k occupies rows 16k..16k+15, to be copied to (tx*16, ty*16).
  Tiles not listed keep their previous content. Framebuffer is 480x480, cleared to black before a key frame; display shows 466x466.
"""
import sys, os, io, json, struct, subprocess
import numpy as np
from PIL import Image
S, FPS, T, K = 466, 25, 16, 8
P = 480; TX = P // T
Z = int(os.environ.get('ZOOM', '478')); OX, OY = int(os.environ.get('OX', '6')), int(os.environ.get('OY', '5'))  # sources have a cream ring at r~227/466: zoom it off-screen
Q = int(os.environ.get('Q', '75')); THR = float(os.environ.get('THR', '10'))
yy, xx = np.mgrid[0:S, 0:S]; MASK = (np.hypot(xx - 232.5, yy - 232.5) < 233)[..., None]

def frames(path, vf_extra=''):
    vf = f'fps={FPS},scale={Z}:{Z}:flags=lanczos,crop={S}:{S}:{OX}:{OY}{vf_extra}'
    raw = subprocess.run(['ffmpeg', '-v', 'error', '-i', path, '-vf', vf, '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-'], capture_output=True, check=True).stdout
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

MOVE, DIL, FEATHER = float(os.environ.get('MOVE', '14')), int(os.environ.get('DIL', '10')), int(os.environ.get('FEATHER', '6'))
LO, HI = float(os.environ.get('LOCK_LO', '10')), float(os.environ.get('LOCK_HI', '22'))
def blur(m, r=6):
    k = np.ones(2 * r + 1) / (2 * r + 1)
    m = np.apply_along_axis(lambda v: np.convolve(v, k, 'same'), 0, m)
    return np.apply_along_axis(lambda v: np.convolve(v, k, 'same'), 1, m)
def dilate(m, r):
    o = m.copy()
    for dy in range(-r, r + 1, 2):
        for dx in range(-r, r + 1, 2):
            if dx * dx + dy * dy <= r * r: o |= np.roll(np.roll(m, dy, 0), dx, 1)
    return o
def lock_background(fr, N, pose=False):
    """Composite the clip's moving part over ONE shared background (the neutral frame N).
    1) shift/colour-match the clip to N on static pixels, 2) motion mask = pixels that ever move vs the clip median,
    dilated + feathered, 3) outside the mask every frame is exactly N (identical in all loops -> no flicker, no tile updates)."""
    med = np.median(fr[::4], axis=0)
    a = med.mean(2); b = N.mean(2)
    F = np.fft.fft2(a - a.mean()) * np.conj(np.fft.fft2(b - b.mean())); r = np.fft.ifft2(F / (np.abs(F) + 1e-6)).real
    sy, sx = np.unravel_index(r.argmax(), r.shape); sy = sy if sy < S // 2 else sy - S; sx = sx if sx < S // 2 else sx - S
    if sy or sx:
        fr = np.roll(np.roll(fr, -sy, 1), -sx, 2); med = np.roll(np.roll(med, -sy, 0), -sx, 1)
    sd = fr[::4].std(axis=0).mean(axis=2)
    st = (sd < np.percentile(sd, 50)) & MASK[..., 0]
    if pose:
        st &= np.abs(med - N).mean(axis=2) < 20
    for c in range(3):
        g, o = np.polyfit(med[..., c][st], N[..., c][st], 1)
        fr[..., c] = fr[..., c] * g + o; med[..., c] = med[..., c] * g + o
    M = np.abs(fr - med[None]).mean(axis=3).max(axis=0)
    move = blur(M, 2) > MOVE
    if pose:  # a held pose other than N (e.g. asleep): the still character also differs from N
        move |= blur(np.abs(med - N).mean(axis=2), 2) > MOVE
    move = dilate(move, DIL)
    # per-frame exposure fix: the generator drifts exposure/contrast mid-clip; fit gain/offset per frame and channel
    # on pixels that never move (outside the dilated motion mask) against the shared plate N
    ref_px = (~dilate(move, 6)) & MASK[..., 0]
    if ref_px.sum() < 2000:                      # whole-scene effect (storm, clouds): keep its light changes
        print('  whole-frame motion: no per-frame exposure fix', flush=True)
    for i in range(len(fr) if ref_px.sum() >= 2000 else 0):
        for c in range(3):
            g, o = np.polyfit(fr[i, ..., c][ref_px], N[..., c][ref_px], 1)
            fr[i, ..., c] = fr[i, ..., c] * g + o
    al = np.clip(blur(move.astype(np.float32), FEATHER) * 1.6, 0, 1)[..., None]
    print('  shift (%d,%d), shared background on %.0f%% of pixels, feather %.0f%%' % (sy, sx, 100 * (al == 0).mean(), 100 * ((al > 0) & (al < 1)).mean()), flush=True)
    out = N[None] + al[None] * (fr - N[None])
    return (out, N + al * (np.median(fr[::4], axis=0) - N)) if pose else out

def main():
    neutral, out = sys.argv[1], sys.argv[2]; os.makedirs(out, exist_ok=True)
    N = np.asarray(Image.open(neutral).convert('RGB').resize((Z, Z), Image.LANCZOS), np.float32)[OY:OY + S, OX:OX + S]
    loops = []; blob = bytearray(); report = {}
    recon_all = []
    Nm = (N * MASK).clip(0, 255).round().astype(np.uint8)
    # spec: name=clip.mp4[@A>B] : the loop starts at pose A and ends at pose B (default N>N, the neutral key frame).
    # A pose other than N (e.g. S, asleep) is defined by the last frames of the first loop that ends in it.
    specs = [('neutre', None, 'N', 'N')]
    for sp in sys.argv[3:]:
        name, rest = sp.split('=', 1)
        path, _, ab = rest.partition('@')
        a, b = (ab.split('>') if ab else ('N', 'N'))
        specs.append((name, path, a, b))
    plates = {'N': N}; states = {}; held = {}
    for name, path, A, B in specs:   # held poses (A == B != N) define their plate from their own clip
        if path and A == B != 'N' and A not in plates:
            fr = frames(path, ',hqdn3d=2:2:6:6')[1:]
            held[name], plates[A] = lock_background(fr, N, pose=True)
    for name, path, A, B in specs:
        if path is None:
            fr = Nm[None]; n = 1
        else:
          if name in held:
              fr = held.pop(name)
          else:
              fr = frames(path, ',hqdn3d=2:2:6:6')[1:]          # drop frame 0
              fr = lock_background(fr, N)
          if B not in plates:
              plates[B] = fr[-4:].mean(axis=0)
          PA, PB = plates[A], plates[B]
          if A != B:   # pose change: start where the clip best matches pose A, end where it best matches pose B
              k = len(fr)
              dA = np.array([np.abs(f - PA)[MASK[..., 0]].mean() for f in fr[:int(k * 0.4)]])
              dB = np.array([np.abs(f - PB)[MASK[..., 0]].mean() for f in fr[int(k * 0.6):]])
              i0 = int(dA.argmin()); i1 = int(k * 0.6) + int(dB.argmin())
              fr = fr[i0:i1 + 1]
              print('  %s: frames %d..%d of %d (diff to A %.1f, to B %.1f)' % (name, i0, i1, k, dA[i0], dB.min()), flush=True)
          n = len(fr)
          # fade in from pose A, out to pose B; short fade on a held-pose side of a pose change (cut there already)
          KA = KB = 3 if A != B else K
          for i in range(KA):
              a = (i + 1) / (KA + 1)
              fr[i] = PA * (1 - a) + fr[i] * a
          for i in range(KB):
              a = (i + 1) / (KB + 1)
              fr[n - 1 - i] = PB * (1 - a) + fr[n - 1 - i] * a
          fr = (fr * MASK).clip(0, 255).round().astype(np.uint8)
          fr[-1] = (PB * MASK).clip(0, 255).round().astype(np.uint8)   # snap to the pose's exact frame
        recN, refN = states.get(A, (None, None))

        start = len(blob); rec = None; sizes = []; counts = []
        for fi, f in enumerate(fr):
            cur = tiles(pad(f)).astype(np.int16)
            if rec is None and recN is None:
                rec = np.zeros_like(cur); ref = np.zeros_like(cur)
                sel = cur.reshape(TX, TX, -1).max(axis=2) > 0
            elif rec is None:
                rec = recN.copy(); ref = refN.copy()
                sel = np.abs(cur - ref).mean(axis=4).max(axis=(2, 3)) > THR
            elif fi == n - 1:
                sel = np.abs(cur - ref).mean(axis=4).max(axis=(2, 3)) > 2
            else:  # compare against the source of the last sent tile (JPEG error does not count)
                sel = np.abs(cur - ref).mean(axis=4).max(axis=(2, 3)) > THR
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
        if B not in states: states[B] = (rec.copy(), ref.copy())
        loops.append((name, n, start, len(blob) - start))
        report[name] = dict(frames=n, bytes=len(blob) - start, key_bytes=sizes[0], mean_delta_bytes=float(np.mean(sizes[1:] or [0])),
                            max_frame_bytes=max(sizes), mean_tiles=float(np.mean(counts[1:] or [0])), max_tiles=max(counts[1:] or [0]))
        print(name, report[name], flush=True)
    hdr = struct.pack('<4sHHHHHH', b'TDV1', S, S, T, TX, len(loops), 0)
    table_len = 32 * len(loops); base = len(hdr) + table_len
    table = b''.join(struct.pack('<16sHHIII', nm.encode()[:16], n, 1 if nm == 'neutre' else 0, base + off, sz, 0) for nm, n, off, sz in loops)
    with open(os.path.join(out, 'avatar.tdv'), 'wb') as f: f.write(hdr + table + blob)
    total = base + len(blob); report['_total_bytes'] = total; report['_budget_pct'] = round(100 * total / 0x530000, 1)
    report['_Q'] = Q; report['_THR'] = THR
    json.dump(report, open(os.path.join(out, 'report.json'), 'w'), indent=1)
    p = subprocess.Popen(['ffmpeg', '-v', 'error', '-y', '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-s', f'{S}x{S}', '-r', str(FPS), '-i', '-',
                          '-c:v', 'libx264', '-crf', '16', '-pix_fmt', 'yuv420p', os.path.join(out, 'recon_preview.mp4')], stdin=subprocess.PIPE)
    for r in recon_all: p.stdin.write(r.tobytes())
    p.stdin.close(); p.wait()
    print('TOTAL', total, report['_budget_pct'], '%')

if __name__ == '__main__':
    main()
