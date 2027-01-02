# Lapinoo firmware for the Waveshare ESP32-S3-Touch-LCD-1.85B

Firmware for the round **ESP32-S3-Touch-LCD-1.85B** watch (360x360): animated avatar, full-duplex audio to the relay
(`../relay`), echo cancellation, touch screen (zones on the desk picture, settings), local tools (time, timers,
alarms, battery, brightness, Wi-Fi signal), scenes and sounds read from the microSD card, Wi-Fi portal. The same
folder also builds for the Waveshare ESP32-S3-Touch-AMOLED-2.06 ("06", see [Build](#build)).

It grew from a first firmware written for the ESP32-S3-Touch-AMOLED-1.43C (466 px); the table below keeps the
differences for anyone who would like to port it to another board.

## What changes from the 1.43C

| Function | 1.43C | 1.85B |
|----------|-------|-------|
| Screen | CO5300 AMOLED 466x466, QSPI 40 MHz, brightness via command 0x51 | ST77916 LCD 360x360, QSPI 80 MHz (CLK 40, D0-D3 46/45/42/41, CS 21, RST 3), PWM backlight on GPIO5 |
| Touch | CST820, RST 16, mounted rotated by 180° | CST816S (0x15), RST 1, no rotation (`TP_FLIP` in `ui.c` if needed) |
| Codec | ES8311 + ES7210, I2C 47/48, PA 46 | ES8311 + ES7210, I2C SDA 11 / SCL 10, I2S MCLK 2 BCLK 48 WS 38 DIN 39 DOUT 47, PA 9 (board `S3_LCD_1_85B` in `components/codec_board/board_cfg.txt`) |
| Battery | voltage through ADC (GPIO4) | BQ27220 gauge (0x55): voltage, %, current |
| Flash | 8 MB | 16 MB: 3 MB app, 12.9 MB animation pack |
| microSD | none | 4-bit SDMMC (CLK 15, CMD 14, D0-D3 16/17/12/13), FAT32 |

The echo reference stays on TDM slot 1 (checked: with a 440 Hz tone, slot 1 at 2682 RMS against ~290 on the mics,
AEC output at 56). The esp-sr AEC runs on core 1 (~5 ms per 16 ms block).

## Flash memory map (16 MB)

| Address    | Size       | Contents                                                   |
|------------|------------|------------------------------------------------------------|
| `0x0`      |            | bootloader                                                 |
| `0x8000`   |            | partition table (`partitions.csv`)                         |
| `0x9000`   | `0x6000`   | NVS: Wi-Fi, relay URL, tokens (`secrets/nvs_cfg.bin`)      |
| `0x10000`  | `0x300000` | application `avatar_fw.bin`                                |
| `0x310000` | `0xCF0000` | animation pack `avatar.tdv` 360 px (TDV1 format)           |

## 360 px animation pack

The pack (`avatar.tdv`, TDV1 format: 16 px delta tiles in JPEG over a shared background) is not in this repo. It is
made from video clips of Lapinoo with the tools in `../tools`:

- `encode360.py ref.png out.tdv name=clip.mp4 ...` encodes clips (which start and end on the reference picture) into
  a 360 px pack; `--base` adds loops to an existing pack, `--key` makes an extras pack that chains with the pack in
  flash.
- `resize_td.py pack466.tdv out 360` resizes a 466 px pack to 360 px.
- `encode_td.py` is the original encoder (466 px).

The pack in flash must hold at least the loops `neutre`, `endort`, `dodo` and `reveil`.

### Updating the pack through the SD card

Copy the file to the card (FAT32) as `lapinoo/avatar.tdv`. At startup, the firmware compares this file with the
`avatar` partition and, if it differs, copies it to flash before playing. The serial log also shows an SD versus
flash speed bench.

## Fonts

`main/font_title.h` (28 px), `font_bubble.h` (19 px) and `font_small.h` (13 px) are 4-bit tables made by
`../tools/make_font.py` from Fredoka SemiBold (SIL OFL 1.1, see `main/OFL-Fredoka.txt`):

```bash
python3 ../tools/make_font.py Fredoka-SemiBold.ttf 19 main/font_bubble.h FONT
python3 ../tools/make_font.py Fredoka-SemiBold.ttf 13 main/font_small.h FS
python3 ../tools/make_font.py Fredoka-SemiBold.ttf 28 main/font_title.h FT
```

The watch mode faces (`components/clockface`, shared with `firmware-43c`) have their own tables, sized to each
watch's animation: digits only for the time (`--only`), accented letters added for the date (`--extra`), for
example for the 06:

```bash
python3 ../tools/make_font.py Fredoka-SemiBold.ttf 80 components/clockface/font_clock_06.h FC --only "0123456789:"
python3 ../tools/make_font.py Fredoka-SemiBold.ttf 24 components/clockface/font_date_06.h FD --extra "éûÉ"
python3 ../tools/make_font.py Fredoka-SemiBold.ttf 31 components/clockface/font_num_06.h FN --only "0123456789"
```

(85B: 68, 20 and 27 px; 43C: 89, 25 and 35 px.)

## Watch mode

"Show the time", "watch mode": the agent's `mode_montre` tool shows Lapinoo still with the time, once he has said
his sentence. A long press (1 s) in the middle of the picture opens it too. Two faces: hands (a carrot for the
hours, an ear for the minutes), by default, or big digits with the date. A touch in the middle switches from one to
the other, `style` too; the choice is kept in NVS.

- For the battery: one drawing per minute, screen at 40 % of its brightness (15 % at night), mic not processed,
  Wi-Fi off after the sleep grace delay. The time shifts by a few pixels every minute (AMOLED).
- From 8 am to 10 pm: a little story from the card on every hour (it counts as one of the day's two stories), a
  surprise at 15, 30 and 45. At night, he sleeps at his desk and nothing plays.
- The top button leaves watch mode and opens the conversation; a touch outside the middle simply leaves it; so does
  an alarm or a timer. Once asked for, it is his resting state: he goes back to it one minute after a conversation,
  until `mode_montre(actif=false)` or going to sleep.
- The time: SNTP, and the time zone the relay sends (`clock` message), that of the person's city.
- On the 06, the date and the battery replace the buttons under the picture.
- USB console: `montre`, `montre aiguilles`, `montre chiffres`.

## Stopwatch and timer

"Start a stopwatch", "lance un chrono", "set a timer for 5 minutes", "mets un minuteur de 10 minutes": the agent's
`chrono` and `set_timer` tools show Lapinoo still (darker) with the time big in the middle, `hh:mm:ss` (the stopwatch adds tenths, `.d`), and four
round buttons on the diagonals: Start (top left), Pause (top right), Stop (bottom left), Reset (bottom right). A
button that does nothing at that moment is greyed. Drawn by `components/clockface` (`timer_draw`), counted by
`chrono.c`, on the watch only: once started, both run without Wi-Fi.

- Start starts, or resumes after Pause; after Stop or the end it starts again from zero (stopwatch) or from the
  duration (timer). Pause freezes. Stop stops and keeps the time shown. Reset goes back to zero / to the duration.
- A tap in the middle shows the watch face (the stopwatch or timer keeps running); the top button goes back to
  Lapinou and opens the conversation. Left stopped or paused for 3 minutes, the screen goes to the watch face.
- The timer's end brings its screen back from anywhere (watch face, asleep, another page), rings and blinks
  "Terminé !" until a touch or the top button. It is not announced aloud: the screen says it. A running timer is
  kept in NVS (`ui/tv`) and comes back after a restart. An older timer still running when a new one is set goes on
  in the background list of timers and alarms.
- By voice (`chrono` tool): `afficher`, `lancer` (from zero), `start`, `pause`, `stop`, `reset`, for the stopwatch
  or the timer. `list_timers` and `cancel_timers` include them. Agents get both tools from `tools/chrono_tools.py`
  (run in the relay container; it keeps every other tool).
- The screen redraws only the digits' band once a second; on the 06 the strip under the picture shows the date and
  the battery, as on the watch face.
- USB console: `chrono`, `minuteur N` (a timer of N seconds).

### Power on the 06: USB and battery

The AXP2101 power chip says whether USB is plugged in (register 0x00, bit 5, "VBUS good").

- **On USB**: Wi-Fi always on, also on the watch face and asleep (messages and films arrive as usual). The screen
  has the chosen brightness; after 3 minutes without a touch, the button, speech or a film it goes to half, and back
  on the next one. The watch face uses the same brightness and shifts by a few pixels every minute.
- **On battery**, three states:
  - at rest (a minute after the last touch, button press, speech or film; the wrist moving does not count): screen
    off (panel asleep), Wi-Fi off, microphone not processed;
  - a flick of the wrist: the time at 25 % for 5 seconds, without Wi-Fi;
  - a touch or the top button: Lapinou at full brightness and Wi-Fi, off again a minute after the last use.
  While the Wi-Fi is off nothing reaches the watch: stories, films and video messages wait for the next touch; he
  does not write first; an alarm still rings, and it is announced aloud only if it was stopped by hand.
  Wi-Fi comes back on the last access point, straight on its channel (about 3.5 s to the relay instead of 18 s
  with a scan).
- The clock chip (PCF85063A, 0x51) keeps the time across restarts; it is set from the network time.
- USB console: `power batt` / `power usb` / `power auto` (test the battery mode while plugged in), `reglage flick N`
  (how brisk the flick must be: 4500 by default, higher = firmer), `reglage glance S` (seconds the time stays on),
  `conso` (one line a minute: gauge %, voltage, state; and the % per hour used in each state on battery).

## microSD card (FAT32, 8.3 names)

| File | Role |
|------|------|
| `lapinoo/avatar.tdv` | new animation pack: copied to flash at startup if it differs |
| `lapinoo/extras.tdv` | startup entrances, surprises, weather, acts (`spectacle`) |
| `lapinoo/jeu.tdv`, `reglages.tdv`, `peintre.tdv`, `histoire.tdv` | game, settings, painter and story scenes |
| `lapinoo/snd/<loop>.pcm` | sound played with the loop of the same name (PCM16 mono 16 kHz) |
| `lapinoo/photos/pNN.jpg` | easel paintings (360 px JPEG) |
| `lapinoo/contes/cNN.mjp` + `cNN.pcm` | little stories with sound (`../tools/encode_story.py`): 2 a day at random (9 am–3 pm, 3 pm–9 pm), and 1 time in 10 when touching the painting |
| `lapinoo/msg/messages.txt` + `yNN`, `bNN`, `fNN`, `mNN` (`.mjp` + `.pcm`) | films outside the stories, one line `code name seconds` each. `y`/`b`: video messages from Yeeti and Bobaar, on two days in three between 10:00 and 19:30, each once before any comes back: a chime, he takes his smartphone out (`telprend`), the message, he puts it down (`telpose`), then a reaction: he answers his friend aloud (the relay opens the conversation), smiles (`sourire`) or laughs (`rire`), or nothing. `f`: special days, the name says which (`anniv`: the person's birthday from the relay's memory, `valentin`, `paques`, `halloween`, `nicolas`, `noel`), once that day between 9:00 and 21:30. `m`: the weather (`pluie`, `neige`, `soleil`, `orage`) from the sky the relay sends: in the morning, when it changes (3 h at least) and after he has given the weather |
| `lapinoo/msg/tel.mjp`, `telprend.mjp`, `telpose.mjp`, `sourire.mjp`/`.pcm`, `rire.mjp`/`.pcm` | around the messages. Lapinoo also writes first, on one day in two between 8:00 and 22:00: smartphone out, `tel` loops silently under his voice, put down. When he asks a question, his friend's reply comes 10 to 40 min later (the film is chosen first and the relay has him ask a question it answers); a simple remark gets none. The values are the `SEND_*` and `REPLY_*` defines above `send_message()` in `main.c` |
| `lapinoo/snd/notif.pcm` | the short chime when a message arrives |

`../tools/sd_upload.py PORT file [name]` copies a file to the card over USB, without taking it out (`--dir snd *.pcm`
for the sounds). Without a card, the watch runs on the pack in flash alone.

## Build

ESP-IDF **v5.5** (tested with 5.5.4). On macOS with Homebrew, for example:

```bash
. ~/esp/esp-idf-v5.5.4/export.sh
idf.py build
```

For the 06 (`sdkconfig.defaults.06`, `partitions-06.csv`, 32 MB flash):

```bash
idf.py -B build06 -DLAPINOO_BOARD=06 -DSDKCONFIG=build06/sdkconfig -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.06" build
```

## Generate the configuration (`secrets/nvs_cfg.bin`)

1. Copy `secrets/wifi.env.example` to `secrets/wifi.env`. Fill in the Wi-Fi (a second network is optional) and
   `RELAY_URL`, the relay's address (`wss://…/ws` behind a tunnel, or `ws://<ip>:8780/ws` on the local network).
2. The script reads `DEVICE_TOKEN` (and, if you protect the relay with Cloudflare Access, `CF_ACCESS_CLIENT_ID` and
   `CF_ACCESS_CLIENT_SECRET`) from `../relay/.env`, or from the file given by `RELAY_ENV=…`.
3. Run it with the ESP-IDF environment loaded (it uses `nvs_partition_gen`):

```bash
python3 tools/make_cfg.py
```

It writes `secrets/nvs_cfg.bin` without printing any value. The `secrets/` folder is excluded by `.gitignore`.

With no known Wi-Fi in range, the watch opens a `LAPINOO-XXXX` network and a setup page at <http://192.168.4.1> to
pick one. The Wi-Fi entered there is kept in NVS.

## Install

The board is flashed through its native USB-C port (`/dev/cu.usbmodem…` on macOS). If you have several ESP32
boards, check the MAC before writing (`esptool.py --port … read_mac`).

```bash
esptool.py --chip esp32s3 --port /dev/cu.usbmodemXXXX --baud 921600 write_flash 0x0 build/bootloader/bootloader.bin 0x8000 build/partition_table/partition-table.bin 0x9000 secrets/nvs_cfg.bin 0x10000 build/avatar_fw.bin 0x310000 avatar.tdv
```

Application only:

```bash
esptool.py --chip esp32s3 --port /dev/cu.usbmodemXXXX --baud 921600 write_flash 0x10000 build/avatar_fw.bin
```

## USB console

On the USB serial port, lines of text drive the watch for testing: `b` (button), `t <text>` (typed message, as if
spoken), `tap x y` (touch), `portal` (Wi-Fi portal), `wifireset`, `montre`, `chrono`, `minuteur N`.

## Back to the factory firmware

The factory firmware can be downloaded from <https://hub.waveshare.com/projects/WS-PB29V2HJ?device=ESP32-S3-Touch-LCD-1.85B>
(sources: <https://github.com/waveshareteam/ESP32-S3-Touch-LCD-1.85B>). Erase the flash, then write the merged BIN
at `0x0`.
