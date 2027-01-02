# Lapinoo

Lapinoo is a plush rabbit who lives in a round watch and talks with you out loud. He answers in French or English,
plays games, tells stories, gives the weather and the time, sets timers and alarms, reads his owner's calendar and
emails, and comes alive on screen while he listens, thinks and speaks.

A small relay connects the ESP32-S3 watch to an ElevenLabs voice agent with an LLM brain. This repo holds the watch
firmware, the relay and the tools.

## How it works

```
ESP32-S3 watch (mic, speaker, screen)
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

## Supported watches

| Watch | Character | Firmware folder | Firmware release | SD card / animation pack |
|-------|-----------|-----------------|------------------|--------------------------|
| [Waveshare ESP32-S3-Touch-LCD-1.85B](https://www.waveshare.com/esp32-s3-touch-lcd-1.85b.htm) ("85B"), round LCD 360x360 | Lapinoo | [`firmware/`](firmware/) (default build) | [v3.6-montre](https://github.com/bricelb/lapinoo/releases/tag/v3.6-montre): `lapinoo-firmware-3.6-beta-85b.zip` | [media-v0.3](https://github.com/bricelb/lapinoo/releases/tag/media-v0.3): `lapinoo-sd-85b.zip` |
| [Waveshare ESP32-S3-Touch-AMOLED-2.06](https://www.waveshare.com/esp32-s3-touch-amoled-2.06.htm) ("06"), AMOLED 410x502 | Lapinoo (a second one, outside the duo) | [`firmware/`](firmware/), built with `LAPINOO_BOARD=06` (see below) | [v3.6-montre](https://github.com/bricelb/lapinoo/releases/tag/v3.6-montre): `lapinoo-firmware-3.6-beta-06.zip` | [media-v0.3](https://github.com/bricelb/lapinoo/releases/tag/media-v0.3): `lapinoo-sd-06.zip` |
| [Waveshare ESP32-S3-Touch-AMOLED-1.43C](https://www.waveshare.com/esp32-s3-touch-amoled-1.43c.htm) ("43C"), round AMOLED 466x466 | Yeeti | [`firmware-43c/`](firmware-43c/) | [v3.6-montre](https://github.com/bricelb/lapinoo/releases/tag/v3.6-montre): `yeeti-firmware-43c-1.2.zip` | [media-43c-yeeti-v0.1](https://github.com/bricelb/lapinoo/releases/tag/media-43c-yeeti-v0.1): `avatar-466.tdv` (flash only, no SD card) |

The 85B and the 06 share the same firmware folder, `firmware/`: the 06 only has its own settings
(`sdkconfig.defaults.06`, `partitions-06.csv`). To build it for the 06:

```bash
cd firmware
idf.py -B build06 -DLAPINOO_BOARD=06 -DSDKCONFIG=build06/sdkconfig -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.06" build
```

The 85B and the 06 have 16 MB and 32 MB of flash, 8 MB of PSRAM, a touch screen, an ES8311 + ES7210 audio codec, an
IMU and a battery gauge.

## Also needed

- A microSD card (FAT32) for the scenes and sounds, optional.
- An always-on machine with Docker for the relay.

## Contents

| Folder | Contents |
|--------|----------|
| [`firmware/`](firmware/) | ESP-IDF firmware for the 85B and the 06 (Lapinoo): build, configure, flash, SD card |
| [`firmware-43c/`](firmware-43c/) | Yeeti, a simplified firmware for the ESP32-S3-Touch-AMOLED-1.43C (466 px): fewer animations, same conversations |
| [`relay/`](relay/) | Python relay (aiohttp) in Docker, agent creation, test client |
| [`tools/`](tools/) | agent tools (`agent_tools.py`), animation encoders, SD card upload, listening bench, fonts and icons |

## Setting it up, in order

1. **Accounts**: an [ElevenLabs](https://elevenlabs.io) key (conversational agents). Optional: a web search key
   (Tavily, Brave Search or Exa), an app password for email (IMAP/SMTP) and iCloud.
2. **Relay**: follow [`relay/README.md`](relay/README.md). At the end, `curl http://localhost:8780/health` answers
   and `talk.py` already lets you talk to Lapinoo from a computer.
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
