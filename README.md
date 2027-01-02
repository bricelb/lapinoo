# Lapinoo

Lapinou is a plush rabbit who lives in a round watch and talks with you out loud. He answers in French or English,
plays games, tells stories, gives the weather and the time, sets timers and alarms, reads his owner's calendar and
emails, and comes alive on screen while he listens, thinks and speaks.

A small relay connects the ESP32-S3 watch to an ElevenLabs voice agent with an LLM brain. This repo holds the watch
firmware, the relay and the tools.

## How it works

```
ESP32-S3 watch (mic, speaker, 360 px screen)
   │  16 kHz PCM audio both ways + JSON messages, over WebSocket (wss)
   ▼
Docker relay (NAS, mini-PC…): keeps the keys, adds the tools (web, emails, calendar, memory)
   │
   ▼
ElevenLabs agent: speech recognition, LLM (Claude Sonnet by default), speech synthesis
```

The watch does the echo cancellation, the animation (TDV1 format: delta JPEG tiles read from flash or the SD card)
and the local tools (volume, sleep, time, timers, alarms, battery, brightness, Wi-Fi). The relay does the rest and
never lets an API key out.

## Hardware

- [Waveshare ESP32-S3-Touch-LCD-1.85B](https://www.waveshare.com/esp32-s3-touch-lcd-1.85b.htm): ESP32-S3, 16 MB
  flash, 8 MB PSRAM, round 360x360 touch screen, ES8311 + ES7210 audio codec, IMU, battery gauge.
- A microSD card (FAT32) for the scenes and sounds, optional.
- An always-on machine with Docker for the relay.

## Contents

| Folder | Contents |
|--------|----------|
| [`firmware/`](firmware/) | ESP-IDF firmware for the watch: build, configure, flash, SD card |
| [`firmware-43c/`](firmware-43c/) | Yeeti, a simplified firmware for the ESP32-S3-Touch-AMOLED-1.43C (466 px): fewer animations, same conversations |
| [`relay/`](relay/) | Python relay (aiohttp) in Docker, agent creation, test client |
| [`tools/`](tools/) | agent tools (`agent_tools.py`), animation encoders, SD card upload, listening bench, fonts and icons |

## Setting it up, in order

1. **Accounts**: an [ElevenLabs](https://elevenlabs.io) key (conversational agents). Optional: a web search key
   (Tavily, Brave Search or Exa), an app password for email (IMAP/SMTP) and iCloud.
2. **Relay**: follow [`relay/README.md`](relay/README.md). At the end, `curl http://localhost:8780/health` answers
   and `talk.py` already lets you talk to Lapinou from a computer.
3. **Access from outside**: a tunnel or an HTTPS reverse proxy to port 8780, so the watch can reach the relay over
   `wss://` when you are away from home.
4. **Animations and sounds**: download them from the [media-v0.3 release](https://github.com/bricelb/lapinoo/releases/tag/media-v0.3)
   (see below).
5. **Firmware**: follow [`firmware/README.md`](firmware/README.md): generate `secrets/nvs_cfg.bin` (Wi-Fi, relay
   address, token), build with ESP-IDF 5.5, flash.
6. **First start**: with no known Wi-Fi, the watch opens the `LAPINOO-XXXX` network; join it and open
   <http://192.168.4.1> to pick your Wi-Fi. Touch the screen or press the top button to talk.

## Animations and sounds

The [media-v0.3 release](https://github.com/bricelb/lapinoo/releases/tag/media-v0.3) holds one set of files per
watch:

| Watch | microSD card | Main pack only | Flash address |
| --- | --- | --- | --- |
| 1.85B (round, 360 px) | `lapinoo-sd-85b.zip` | `avatar-360.tdv` | `0x310000` |
| AMOLED 2.06 (410 × 502 px) | `lapinoo-sd-06.zip` | `avatar-410.tdv` | `0x290000` |

Each zip holds the whole content of the card, laid out as on the card (`lapinoo/…`): the main pack, the scenes
(game, story, settings, painter, extras), the sounds, the easel paintings and the animated stories (`contes/`).

Installation:

1. Format a microSD card as FAT32 and unzip your watch's zip at its root: you should get `lapinoo/avatar.tdv`,
   `lapinoo/extras.tdv`, `lapinoo/snd/…`, `lapinoo/photos/…`, `lapinoo/contes/…`.
2. Put the card in the watch. At startup, the firmware sees that `lapinoo/avatar.tdv` differs from the flash, copies
   it over, then plays. You can also flash the main pack yourself at the address in the table (see
   [`firmware/README.md`](firmware/README.md)).

You can also copy a file to the card without taking it out, over the USB cable, with `tools/sd_upload.py`.

Without a card, the watch runs on the pack in flash alone, with no scenes or sounds. The sha256 checksums are in the
release notes.

## Secrets

No secret is in this repo. They live in `relay/.env` (on the server) and `firmware/secrets/` (on the computer that
flashes), both excluded by `.gitignore`. The `*.example` files show what to fill in.

---

Lapinoo © 2027 Ex Cursus SRL. Code under the [MIT license](LICENSE).
The watch fonts come from [Fredoka](https://github.com/hafontia/Fredoka-One) (SIL Open Font License 1.1, see
[`firmware/main/OFL-Fredoka.txt`](firmware/main/OFL-Fredoka.txt)).
