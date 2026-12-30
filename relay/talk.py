#!/usr/bin/env python3
"""Talk to the avatar from the Mac, exactly like the watch will (end-to-end test of relay + tunnel + agent).

    python3 -m venv .venv && .venv/bin/pip install aiohttp sounddevice
    .venv/bin/python talk.py                      # RELAY_URL from .env, keys read from .env
    .venv/bin/python talk.py ws://<server-ip>:8780/ws   # straight to the server on the LAN

The mic is muted while the avatar speaks (no echo cancellation on the Mac); headphones work best.
"""
import asyncio
import json
import os
import sys
import time

import aiohttp
import sounddevice as sd

RATE, FRAME = 16000, 320  # 20 ms
ENV_PATH = os.environ.get("ENV_FILE", os.path.join(os.path.dirname(os.path.abspath(__file__)), ".env"))


def read_env():
    vals = {}
    for line in open(ENV_PATH, encoding="utf-8"):
        line = line.strip()
        if line and not line.startswith("#") and "=" in line:
            k, v = line.split("=", 1)
            vals[k.strip()] = v.split(" #", 1)[0].strip()
    return vals


async def main():
    env = read_env()
    url = sys.argv[1] if len(sys.argv) > 1 else env.get("RELAY_URL", "ws://localhost:8780/ws")
    headers = {"X-Device-Token": env["DEVICE_TOKEN"]}
    if url.startswith("wss://"):
        headers["CF-Access-Client-Id"] = env["CF_ACCESS_CLIENT_ID"]
        headers["CF-Access-Client-Secret"] = env["CF_ACCESS_CLIENT_SECRET"]
    loop = asyncio.get_running_loop()
    mic_q: asyncio.Queue = asyncio.Queue()
    play = bytearray()
    speaking_until = [0.0]

    def mic_cb(indata, frames, t, status):
        loop.call_soon_threadsafe(mic_q.put_nowait, bytes(indata))

    def spk_cb(outdata, frames, t, status):
        n = frames * 2
        chunk = bytes(play[:n]); del play[:n]
        if chunk:
            speaking_until[0] = time.monotonic() + 0.3
        outdata[:] = (chunk + bytes(n - len(chunk)))

    async with aiohttp.ClientSession() as s:
        async with s.ws_connect(url, headers=headers, heartbeat=20) as ws:
            print(f"connected to {url} — parle !")
            await ws.send_json({"type": "hello", "fw": "talk.py"})

            async def up():
                while True:
                    data = await mic_q.get()
                    if time.monotonic() < speaking_until[0]:
                        data = bytes(len(data))  # half-duplex: send silence while the avatar talks
                    await ws.send_bytes(data)

            async def down():
                async for m in ws:
                    if m.type == aiohttp.WSMsgType.BINARY:
                        play.extend(m.data)
                    elif m.type == aiohttp.WSMsgType.TEXT:
                        d = json.loads(m.data)
                        if d["type"] == "interrupt":
                            play.clear()
                        elif d["type"] in ("user_text", "agent_text"):
                            print(("toi   : " if d["type"] == "user_text" else "claude: ") + d["text"])
                        elif d["type"] == "state":
                            print(f"  [{d['value']}]")
                        elif d["type"] == "error":
                            print("erreur:", d)
                    else:
                        break

            with sd.RawInputStream(samplerate=RATE, blocksize=FRAME, channels=1, dtype="int16", callback=mic_cb), \
                 sd.RawOutputStream(samplerate=RATE, blocksize=FRAME, channels=1, dtype="int16", callback=spk_cb):
                await asyncio.gather(up(), down())


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
