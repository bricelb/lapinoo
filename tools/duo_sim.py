#!/usr/bin/env python3
"""Two simulated watches on presence links, to try the relay's duo mode without hardware.

Each simulated watch says hello like a presence firmware, plays what it receives in real time (it only waits
for the audio's length), says "played" afterwards, answers "listen" with the loudness its microphone would
hear and wakes up on "wake". With --near, each one "hears" what the other plays (attenuated, with room noise).

Runs where the relay's token is in the environment, for example inside the relay's container:
  docker exec -i claude-avatar-relay python - --near \
      --steps "lapinou:text:Parlez ensemble avec Yeeti;wait:45;lapinou:text:Dis à Yeeti qu'on doit passer à table;wait:25" < duo_sim.py
Steps: <watch>:text:<words> (typed to its conversation), <watch>:open, <watch>:close, <watch>:sleep,
<watch>:wake, wait:<seconds>. Watches: lapinou (fw "lapinoo-sim") and yeeti (fw "avatar-fw sim").
Each watch writes what it played to /tmp/duo_<watch>.wav.
"""
import argparse, asyncio, json, math, os, random, struct, time, wave
from array import array

import aiohttp

STEP = [7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
        107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
        876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871,
        5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623,
        27086, 29794, 32767]
IDX = [-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8]


def _st(pred, index, code):
    step = STEP[index]
    diff = step >> 3
    if code & 4: diff += step
    if code & 2: diff += step >> 1
    if code & 1: diff += step >> 2
    pred = pred - diff if code & 8 else pred + diff
    pred = max(-32768, min(32767, pred))
    return pred, max(0, min(88, index + IDX[code]))


def adpcm_decode(block):
    if len(block) < 4:
        return b""
    pred, index, _ = struct.unpack_from("<hBB", block)
    out = array("h")
    for b in block[4:]:
        pred, index = _st(pred, index, b & 15); out.append(pred)
        pred, index = _st(pred, index, b >> 4); out.append(pred)
    return out.tobytes()


def rms(pcm):
    a = array("h"); a.frombytes(pcm[: len(pcm) // 2 * 2])
    return int(math.sqrt(sum(x * x for x in a) / len(a))) if a else 0


class Watch:
    def __init__(self, name, fw, args):
        self.name, self.fw, self.args = name, fw, args
        self.ws = None
        self.pending = bytearray()
        self.playing = []          # (start time, pcm) of what the speaker played
        self.listen_t0 = None
        self.asleep = False
        self.peer = None
        self.wav = wave.open(f"/tmp/duo_{name}.wav", "wb")
        self.wav.setnchannels(1); self.wav.setsampwidth(2); self.wav.setframerate(16000)
        self.busy_until = 0.0

    def log(self, *a):
        print(f"{time.strftime('%H:%M:%S')} [{self.name}]", *a, flush=True)

    async def send(self, obj):
        await self.ws.send_str(json.dumps(obj, ensure_ascii=False))

    def heard_at(self, t):
        """what this watch's microphone hears at time t: room noise, plus the other watch if it is near"""
        v = random.uniform(25, 60)
        if self.args.near and self.peer:
            for t0, pcm in self.peer.playing:
                off = int((t - t0) * 16000) * 2
                if 0 <= off < len(pcm) - 640:
                    v += rms(pcm[off:off + 640]) * self.args.atten
        return int(v)

    async def play(self, pcm):
        start = max(time.monotonic(), self.busy_until)
        self.busy_until = start + len(pcm) / 32000
        self.playing.append((start, pcm))
        self.wav.writeframes(pcm)
        if self.args.speaker:   # really play it (macOS), for a proximity test with a real watch nearby
            path = f"/tmp/duo_line_{self.name}.wav"
            with wave.open(path, "wb") as f:
                f.setnchannels(1); f.setsampwidth(2); f.setframerate(16000); f.writeframes(pcm)
            await asyncio.sleep(max(0.0, start - time.monotonic()))
            p = await asyncio.create_subprocess_exec("afplay", path)
            await p.wait()
        await asyncio.sleep(max(0.0, self.busy_until - time.monotonic()) + 0.4)
        if time.monotonic() >= self.busy_until:
            await self.send({"type": "played"})

    async def run(self, url, headers):
        async with aiohttp.ClientSession() as http:
            async with http.ws_connect(url, headers=headers, heartbeat=15) as ws:
                self.ws = ws
                await self.send({"type": "hello", "fw": self.fw, "codec": "adpcm", "sentence": "pieces", "presence": 1,
                                 "converse": 1, "asleep": 0})
                self.log("connected")
                async for msg in ws:
                    if msg.type == aiohttp.WSMsgType.BINARY:
                        self.pending += adpcm_decode(msg.data)
                        continue
                    if msg.type != aiohttp.WSMsgType.TEXT:
                        break
                    m = json.loads(msg.data)
                    t = m.get("type")
                    if t == "audio_end":
                        pcm, self.pending = bytes(self.pending), bytearray()
                        if pcm:
                            self.log(f"plays {len(pcm) / 32000:.1f} s")
                            asyncio.create_task(self.play(pcm))
                    elif t in ("agent_text", "user_text"):
                        self.log(t, m.get("text"))
                    elif t == "listen":
                        self.listen_t0 = time.monotonic()
                        self.log("listens")
                    elif t == "listen_stop" and self.listen_t0:
                        t0, self.listen_t0 = self.listen_t0, None
                        n = int((time.monotonic() - t0) / 0.02)
                        vals = [self.heard_at(t0 + i * 0.02) for i in range(n)]
                        self.log(f"heard {n} values, max {max(vals) if vals else 0}")
                        await self.send({"type": "heard", "rms": vals})
                    elif t == "wake" and self.asleep:
                        await asyncio.sleep(1.0)
                        self.asleep = False
                        self.log("woken by the relay")
                        await self.send({"type": "awake"})
                    elif t == "converse":
                        self.log("conversation opened by the relay")
                        await self.send({"type": "open"})
                    elif t == "end":
                        self.log("conversation over")
                        await self.send({"type": "close"})
                    elif t == "interrupt":
                        self.pending.clear()
                        self.log("interrupted")
                    elif t == "tool":
                        self.log("tool", m.get("name"), m.get("params"))
                        await self.send({"type": "tool_result", "id": m.get("id"), "name": m.get("name"), "result": "ok", "is_error": False})
                    elif t not in ("state", "ready"):
                        self.log(m)


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", default=os.environ.get("RELAY_URL", "ws://localhost:8780/ws"))
    ap.add_argument("--near", action="store_true", help="each watch hears the other")
    ap.add_argument("--atten", type=float, default=0.15, help="how much of the other's sound reaches the microphone")
    ap.add_argument("--steps", default="")
    ap.add_argument("--speaker", action="store_true", help="play what the simulated watch says on this computer")
    ap.add_argument("--only", default="", help="simulate only this watch (the other one is real)")
    a = ap.parse_args()
    headers = {"X-Device-Token": os.environ["DEVICE_TOKEN"]}
    w = {"lapinou": Watch("lapinou", "lapinoo-sim", a), "yeeti": Watch("yeeti", "avatar-fw sim", a)}
    w["lapinou"].peer, w["yeeti"].peer = w["yeeti"], w["lapinou"]
    tasks = [asyncio.create_task(x.run(a.url, headers)) for k, x in w.items() if not a.only or k == a.only]
    await asyncio.sleep(3)
    for step in [s.strip() for s in a.steps.split(";") if s.strip()]:
        who, _, rest = step.partition(":")
        if who == "wait":
            await asyncio.sleep(float(rest)); continue
        kind, _, words = rest.partition(":")
        x = w[who]
        x.log(">>", kind, words)
        if kind == "text":
            await x.send({"type": "text", "text": words})
        elif kind == "open":
            await x.send({"type": "open"})
        elif kind == "close":
            await x.send({"type": "close"})
        elif kind == "sleep":
            x.asleep = True
            await x.send({"type": "asleep"})
        elif kind == "wake":
            x.asleep = False
            await x.send({"type": "awake"})
    for x in w.values():
        x.wav.close()
    for t in tasks:
        t.cancel()


if __name__ == "__main__":
    asyncio.run(main())
