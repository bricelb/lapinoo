#!/usr/bin/env python3
"""Listening bench for Lapinou: drive the watch over USB, record its speaker with the Mac's microphone,
then report what it said (Whisper) and where the sound cut out, next to the watch's own underrun counter.

Usage: listen_bench.py PORT OUT_DIR [step ...]
  steps: s:<text>     say <text> aloud with the Mac's voice
         b            press the top button (open / close a conversation)
         t:<text>     say <text> to Lapinou (sent as text)
         w:<seconds>  wait
  e.g.   listen_bench.py /dev/cu.usbmodem2101 run1 b w:8 "t:Raconte-moi une histoire courte" w:40 b
Needs: sox (rec), pyserial, numpy, faster-whisper. macOS asks once for microphone access.
"""
import os
import re
import subprocess
import sys
import threading
import time
import wave

import numpy as np
import serial

RATE = 16000


def main():
    port, out = sys.argv[1], sys.argv[2]
    steps = sys.argv[3:]
    os.makedirs(out, exist_ok=True)
    wav, slog = os.path.join(out, "mic.wav"), os.path.join(out, "serial.log")
    ser = serial.Serial(port, 115200, timeout=0.2)   # no DTR/RTS toggling: the watch keeps running
    stop = threading.Event()

    def reader():
        with open(slog, "wb") as f:
            while not stop.is_set():
                d = ser.read(4096)
                if d:
                    f.write(d); f.flush()
    th = threading.Thread(target=reader, daemon=True); th.start()
    rec = subprocess.Popen(["rec", "-q", "-c", "1", "-b", "16", wav, "rate", str(RATE)], stderr=subprocess.DEVNULL)
    t0 = time.time(); marks = []
    time.sleep(1)
    for st in steps:
        marks.append((round(time.time() - t0, 1), st))
        if st == "b":
            ser.write(b"b\n")
        elif st.startswith("t:"):
            ser.write(("t " + st[2:] + "\n").encode())
        elif st.startswith("s:"):   # speak with the Mac's voice, as a person would (tests the microphone path)
            subprocess.run(["say", "-v", os.environ.get("VOICE", "Thomas"), st[2:]])
        elif st.startswith("w:"):
            time.sleep(float(st[2:]))
            continue
        time.sleep(0.3)
    time.sleep(2)
    rec.terminate(); rec.wait(); stop.set(); th.join()

    # --- analysis
    with wave.open(wav) as w:
        x = np.frombuffer(w.readframes(w.getnframes()), np.int16).astype(np.float32) / 32768
    fr = 160   # 10 ms
    n = len(x) // fr
    db = 20 * np.log10(np.sqrt((x[:n * fr].reshape(n, fr) ** 2).mean(1)) + 1e-9)
    floor = np.percentile(db, 10)
    loud = db > floor + 20
    # a cut: loud speech, then >= 6 dB/10 ms drop to near the noise floor, back to loud within 60-700 ms
    cuts = []
    i = 1
    while i < n - 1:
        if loud[i - 1] and db[i] < floor + 8 and db[i - 1] - db[i] > 12:
            j = i
            while j < n and db[j] < floor + 8 and j - i < 80:
                j += 1
            if 6 <= j - i <= 70 and j < n and loud[j] and db[j] - db[j - 1] > 12:
                cuts.append((round(i / 100, 2), (j - i) * 10))
            i = j
        i += 1
    log = re.sub(r"\x1b\[[0-9;]*m", "", open(slog, errors="ignore").read())
    under = re.findall(r"underruns (\d+)", log)
    stalls = [float(v) for v in re.findall(r"uplink send avg [\d.]+ ms max ([\d.]+) ms", log)]
    text = ""
    try:
        from faster_whisper import WhisperModel
        m = WhisperModel(os.environ.get("WHISPER", "small"), device="cpu", compute_type="int8")
        segs, _ = m.transcribe(x, language="fr", vad_filter=True)
        text = "\n".join(f"[{s.start:6.1f}-{s.end:6.1f}] {s.text.strip()}" for s in segs)
    except Exception as e:   # noqa: BLE001
        text = f"(transcription failed: {e!r})"
    speech_s = loud.sum() / 100
    rep = [f"steps: {marks}",
           f"recording {n / 100:.1f} s, speech {speech_s:.1f} s, noise floor {floor:.0f} dBFS",
           f"abrupt cuts heard: {len(cuts)} " + ", ".join(f"{t}s ({d} ms)" for t, d in cuts[:30]),
           f"watch underrun counter: {under[0] if under else '?'} -> {under[-1] if under else '?'}",
           f"worst uplink stall: {max(stalls) if stalls else 0:.0f} ms",
           "transcript:", text]
    open(os.path.join(out, "report.txt"), "w").write("\n".join(rep) + "\n")
    print("\n".join(rep))


if __name__ == "__main__":
    main()
