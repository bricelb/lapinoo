#!/usr/bin/env python3
"""Copy a file onto the watch's microSD card over the USB cable (no need to take the card out).

Usage: sd_upload.py PORT file [name]     e.g. sd_upload.py /dev/cu.usbmodem2101 jeu.tdv
       sd_upload.py PORT --dir snd file...  (several files into /sdcard/lapinoo/snd/, photos/ or contes/, 8.3 names)
The firmware's USB console receives it as /sdcard/lapinoo/<name> (default: the file's name); restart the watch
to use a new pack. Needs pyserial.
"""
import os, sys, time
import serial

port = sys.argv[1]
if sys.argv[2] == '--dir':
    jobs = [(p, sys.argv[3] + '/' + os.path.basename(p)) for p in sys.argv[4:]]
else:
    jobs = [(sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else os.path.basename(sys.argv[2]))]
s = serial.Serial(None, 115200, timeout=0.05)
s.port = port
s.dtr = False; s.rts = False   # set before opening: a DTR/RTS pulse on open can drop the ESP32-S3 into download mode
s.open()
boot = b''   # opening the port may restart the watch: wait for its console
t_end = time.time() + 30
while time.time() < t_end and b'press the top button' not in boot:
    boot += s.read(4096)
    if not boot and time.time() > t_end - 28: break   # already running, nothing printed: go
time.sleep(0.5); s.read(100000)
for path, name in jobs:
  data = open(path, 'rb').read()
  s.write(f"u {len(data)} {name}\n".encode())
  buf = b''
  t_end = time.time() + 5
  while b'ready' not in buf and b'FAILED' not in buf and time.time() < t_end:
      buf += s.read(4096)
  if b'ready' not in buf:
      sys.exit('the watch did not accept the upload: ' + buf.decode(errors='replace')[-300:])
  t0 = time.time()
  for i in range(0, len(data), 1024):   # 1 KB blocks, each acknowledged by 0x06
      s.write(data[i:i + 1024])
      got = b''
      t_end = time.time() + 10
      while b'\x06' not in got and time.time() < t_end:
          got += s.read(1)
      if b'\x06' not in got:
          sys.exit(f'no acknowledgement after {i} bytes')
      if i % (512 * 1024) == 0:
          print(f'{i // 1024} / {len(data) // 1024} KB', flush=True)
  buf = b''
  t_end = time.time() + 20
  while b'upload ' + name.encode() + b':' not in buf and time.time() < t_end:
      buf += s.read(4096)
  line = [l for l in buf.decode(errors='replace').splitlines() if 'upload ' + name + ':' in l]
  print(line[-1] if line else 'no confirmation from the watch')
  print(f'{len(data) / 1024 / (time.time() - t0):.0f} KB/s')
