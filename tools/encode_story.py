#!/usr/bin/env python3
"""Encode a story video for the Lapinoo watches' SD card.

  encode_story.py in.mp4 out_prefix --size 360 --fps 20 --q 5 [--crop x:y:size]

Writes out_prefix.mjp and out_prefix.pcm.
.mjp layout (little endian): 'MJP1', u16 width, u16 height, u16 fps, u16 0, u32 frames,
u32 offset[frames+1] (from file start; frame i = [offset[i], offset[i+1])), then the JPEG frames.
Frames are baseline JPEG, yuv420, masked to the round screen (black outside the circle).
.pcm: raw PCM16 LE mono 16 kHz (same as snd/), loudness normalised.
"""
import argparse, glob, os, struct, subprocess, tempfile
p = argparse.ArgumentParser()
p.add_argument('src'); p.add_argument('out')
p.add_argument('--size', type=int, default=360); p.add_argument('--fps', type=int, default=20)
p.add_argument('--q', type=int, default=5)
p.add_argument('--crop', help='x:y:size of a round picture inside the video, to fill the screen with it')
a = p.parse_args()
S = a.size
with tempfile.TemporaryDirectory() as t:
    crop = 'crop=%s:%s:%s:%s,' % tuple(a.crop.split(':')[i] for i in (2, 2, 0, 1)) if a.crop else ''
    vf = (f"{crop}fps={a.fps},scale={S}:{S}:flags=lanczos,format=yuv420p,"
          f"geq=lum='if(lte(hypot(X-{S/2}+0.5,Y-{S/2}+0.5),{S/2}),lum(X,Y),0)':"
          f"cb='if(lte(hypot(2*X-{S/2}+1,2*Y-{S/2}+1),{S/2}),cb(X,Y),128)':"
          f"cr='if(lte(hypot(2*X-{S/2}+1,2*Y-{S/2}+1),{S/2}),cr(X,Y),128)'")
    subprocess.run(['ffmpeg', '-v', 'error', '-y', '-i', a.src, '-vf', vf, '-q:v', str(a.q),
                    '-pix_fmt', 'yuvj420p', os.path.join(t, 'f%05d.jpg')], check=True)
    frames = [open(f, 'rb').read() for f in sorted(glob.glob(os.path.join(t, 'f*.jpg')))]
    n = len(frames); hdr = 4 + 2 * 4 + 4; off = hdr + 4 * (n + 1); offs = []
    for fr in frames: offs.append(off); off += len(fr)
    offs.append(off)
    with open(a.out + '.mjp', 'wb') as o:
        o.write(b'MJP1' + struct.pack('<HHHHI', S, S, a.fps, 0, n) + struct.pack(f'<{n+1}I', *offs))
        for fr in frames: o.write(fr)
    subprocess.run(['ffmpeg', '-v', 'error', '-y', '-i', a.src, '-vn', '-af', 'loudnorm=I=-16:TP=-1.5',
                    '-ac', '1', '-ar', '16000', '-f', 's16le', a.out + '.pcm'], check=True)
    print(f"{a.out}: {n} frames, {off/1e6:.2f} MB video, avg {(off-hdr)/n/1024:.1f} KB/frame")
