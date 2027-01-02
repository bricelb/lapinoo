# Yeeti: simplified firmware for the Waveshare ESP32-S3-Touch-AMOLED-1.43C

A simplified version of the firmware, for the round **ESP32-S3-Touch-AMOLED-1.43C** watch (466x466 AMOLED). Its
character is **Yeeti**, a little creature that looks like no known animal: calmer than Lapinoo and very cultured,
with a voice of her own. Lapinoo stays on the 1.85B (`../firmware`), and both watches go through the same relay
(`../relay`), each with its own agent.

It is the project's first firmware, the one the 1.85B firmware grew from. It has fewer animations, but the same
spoken conversations.

What it does:

- animated avatar in 9 loops (waiting, listening, thinking, speaking, falling asleep, sleeping, waking up) read from
  flash, at 25 frames per second;
- spoken conversation: a press on the top button (BOOT) opens the conversation, a second press closes it; it also
  closes by itself after 30 s of silence;
- echo cancellation: the mic stays open while the character speaks, so you can interrupt by voice;
- voice compressed as IMA ADPCM both ways (4 times less data than 16-bit PCM), whole sentences sent to the relay,
  and a voice buffer that grows as much as the Wi-Fi allows;
- local tools: volume, sleep, time (SNTP), timers and alarms that survive a restart;
- the stopwatch and timer screen, with Yeeti behind the time (see "Stopwatch and timer" in
  [`../firmware/README.md`](../firmware/README.md)); USB console: `chrono`, `minuteur N`, `tap x y`;
- touch screen: touching the character opens the volume choice (mute, 25 %, 50 %, 75 %, max) and sleep.

It has no microSD card, no scenes (game, story, painter, settings), no Wi-Fi portal and no battery gauge: see the
table of differences in [`../firmware/README.md`](../firmware/README.md). Tools that the agent declares for the
1.85B only (`mode_jeu`, `spectacle`…) get an error from the 43C, without disturbing the conversation.

## The character on the relay

The relay picks the character from the firmware the watch announces (`"fw":"avatar-fw …"`). In its `.env`:
`PERSONA_BY_FW=avatar-fw=yeeti` and `ELEVENLABS_AGENT_ID_YEETI=…` (see [`../relay/README.md`](../relay/README.md)).
Without these settings, the 43C talks with the default agent, Lapinoo's.

## Flash memory map (8 MB)

| Address    | Size       | Contents                                                   |
|------------|------------|------------------------------------------------------------|
| `0x0`      |            | bootloader                                                 |
| `0x8000`   |            | partition table (`partitions.csv`)                         |
| `0x9000`   | `0x6000`   | NVS: Wi-Fi, relay URL, tokens (`secrets/nvs_cfg.bin`)      |
| `0x10000`  | `0x2C0000` | application `avatar_fw.bin`                                |
| `0x2D0000` | `0x530000` | animation pack `avatar-466.tdv` (TDV1 format)              |

## 466 px animation pack

The pack is not in this repo: download `avatar-466.tdv`, Yeeti's, from the
[media-43c-yeeti-v0.1 release](https://github.com/bricelb/lapinoo/releases/tag/media-43c-yeeti-v0.1). Lapinoo's
466 px pack stays in the [media-43c-v0.1 release](https://github.com/bricelb/lapinoo/releases/tag/media-43c-v0.1)
and is flashed the same way. A pack is made with `../tools/encode_td.py` (466 px); it must hold at least the loops
`neutre`, `attente`, `ecoute`, `reflexion`, `parole1`, `parole2`, `endort`, `dodo` and `reveil`.

## Build

ESP-IDF **v5.5** (tested with 5.5.4). The `codec_board` component comes from `../firmware/components`: keep both
folders side by side.

```bash
. ~/esp/esp-idf-v5.5.4/export.sh
idf.py build
```

## Generate the configuration (`secrets/nvs_cfg.bin`)

As for the 1.85B:

1. Copy `secrets/wifi.env.example` to `secrets/wifi.env`. Fill in the Wi-Fi (a second network is optional) and
   `RELAY_URL`, the relay's address (`wss://…/ws` behind a tunnel, or `ws://<ip>:8780/ws` on the local network).
2. The script reads `DEVICE_TOKEN` (and, if you protect the relay with Cloudflare Access, `CF_ACCESS_CLIENT_ID` and
   `CF_ACCESS_CLIENT_SECRET`) from `../relay/.env`, or from the file given by `RELAY_ENV=…`.
3. Run it with the ESP-IDF environment loaded:

```bash
python3 tools/make_cfg.py
```

It writes `secrets/nvs_cfg.bin` without printing any value. The `secrets/` folder is excluded by `.gitignore`. This
version has no Wi-Fi portal: the network is chosen here only.

## Install

The board is flashed through its USB-C port (`/dev/cu.usbmodem…` on macOS). If you have several ESP32 boards, check
the MAC before writing (`esptool.py --port … read_mac`).

```bash
esptool.py --chip esp32s3 --port /dev/cu.usbmodemXXXX --baud 921600 write_flash 0x0 build/bootloader/bootloader.bin 0x8000 build/partition_table/partition-table.bin 0x9000 secrets/nvs_cfg.bin 0x10000 build/avatar_fw.bin 0x2D0000 avatar-466.tdv
```

Application only (keeps the Wi-Fi and the pack):

```bash
idf.py -p /dev/cu.usbmodemXXXX app-flash
```

Opening the USB serial port restarts the watch.

## Hardware

| Function | 1.43C |
|----------|-------|
| Screen | CO5300 AMOLED 466x466, QSPI 40 MHz, brightness via command 0x51 |
| Touch | CST820, RST 16, mounted rotated by 180° |
| Codec | ES8311 + ES7210, I2C 47/48, PA 46 (board `S3_AMOLED_1_43C` in `codec_board/board_cfg.txt`) |
| Battery | voltage through ADC (GPIO4) |
| Flash / PSRAM | 8 MB / 8 MB |
