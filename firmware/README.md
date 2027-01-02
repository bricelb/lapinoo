# Firmware Lapinoo pour la Waveshare ESP32-S3-Touch-LCD-1.85B

Firmware de la montre ronde **ESP32-S3-Touch-LCD-1.85B** (360x360) : avatar animé, audio full-duplex vers le relais
(`../relay`), annulation d'écho, écran tactile (zones sur l'image du bureau, réglages), outils locaux (heure,
minuteurs, réveils, batterie, luminosité, signal Wi-Fi), scènes et sons lus depuis la carte microSD, portail Wi-Fi.

Il vient d'un premier firmware écrit pour la ESP32-S3-Touch-AMOLED-1.43C (466 px) ; le tableau ci-dessous garde
les différences pour qui voudrait le reporter sur une autre carte.

## Ce qui change par rapport à la 1.43C

| Fonction | 1.43C | 1.85B |
|----------|-------|-------|
| Écran | CO5300 AMOLED 466x466, QSPI 40 MHz, luminosité par commande 0x51 | ST77916 LCD 360x360, QSPI 80 MHz (CLK 40, D0-D3 46/45/42/41, CS 21, RST 3), rétroéclairage PWM sur GPIO5 |
| Tactile | CST820, RST 16, monté tourné de 180° | CST816S (0x15), RST 1, pas de rotation (`TP_FLIP` dans `ui.c` si besoin) |
| Codec | ES8311 + ES7210, I2C 47/48, PA 46 | ES8311 + ES7210, I2C SDA 11 / SCL 10, I2S MCLK 2 BCLK 48 WS 38 DIN 39 DOUT 47, PA 9 (carte `S3_LCD_1_85B` dans `components/codec_board/board_cfg.txt`) |
| Batterie | tension par ADC (GPIO4) | jauge BQ27220 (0x55) : tension, %, courant |
| Flash | 8 Mo | 16 Mo : app 3 Mo, pack d'animation 12,9 Mo |
| microSD | aucune | SDMMC 4 bits (CLK 15, CMD 14, D0-D3 16/17/12/13), FAT32 |

La référence d'écho reste sur le slot TDM 1 (vérifié : avec un son de 440 Hz, slot 1 à 2682 de RMS contre ~290 sur
les micros, sortie AEC à 56). L'AEC esp-sr tourne sur le cœur 1 (~5 ms par bloc de 16 ms).

## Plan de la mémoire flash (16 Mo)

| Adresse    | Taille     | Contenu                                                    |
|------------|------------|------------------------------------------------------------|
| `0x0`      |            | bootloader                                                 |
| `0x8000`   |            | table des partitions (`partitions.csv`)                    |
| `0x9000`   | `0x6000`   | NVS : Wi-Fi, URL du relais, jetons (`secrets/nvs_cfg.bin`) |
| `0x10000`  | `0x300000` | application `avatar_fw.bin`                                |
| `0x310000` | `0xCF0000` | pack d'animation `avatar.tdv` 360 px (format TDV1)         |

## Pack d'animation 360 px

Le pack (`avatar.tdv`, format TDV1 : tuiles delta de 16 px en JPEG sur un décor commun) n'est pas dans ce dépôt.
Il se fabrique à partir de clips vidéo de Lapinou avec les outils de `../tools` :

- `encode360.py ref.png out.tdv name=clip.mp4 ...` encode des clips (qui partent et finissent sur l'image de
  référence) en un pack 360 px ; `--base` ajoute des boucles à un pack existant, `--key` fait un pack d'extras qui
  s'enchaîne avec le pack en flash.
- `resize_td.py pack466.tdv out 360` redimensionne un pack 466 px en 360 px.
- `encode_td.py` est l'encodeur d'origine (466 px).

Le pack en flash doit contenir au moins les boucles `neutre`, `endort`, `dodo` et `reveil`.

### Mettre à jour le pack par la carte SD

Copie le fichier sur la carte (FAT32) sous `lapinoo/avatar.tdv`. Au démarrage, le firmware compare ce fichier à la
partition `avatar` et, s'il diffère, le recopie en flash avant de jouer. Le journal série affiche aussi un banc de
vitesse SD contre flash.

## Polices

`main/font_title.h` (28 px), `font_bubble.h` (19 px) et `font_small.h` (13 px) sont des tables 4 bits produites par
`../tools/make_font.py` depuis Fredoka SemiBold (SIL OFL 1.1, voir `main/OFL-Fredoka.txt`) :

```bash
python3 ../tools/make_font.py Fredoka-SemiBold.ttf 19 main/font_bubble.h FONT
python3 ../tools/make_font.py Fredoka-SemiBold.ttf 13 main/font_small.h FS
python3 ../tools/make_font.py Fredoka-SemiBold.ttf 28 main/font_title.h FT
```

Les cadrans du mode montre (`components/clockface`, partagé avec `firmware-43c`) ont leurs propres tables, à la
taille de l'animation de chaque montre : chiffres seuls pour l'heure (`--only`), lettres accentuées ajoutées pour la
date (`--extra`), par exemple pour la 06 :

```bash
python3 ../tools/make_font.py Fredoka-SemiBold.ttf 80 components/clockface/font_clock_06.h FC --only "0123456789:"
python3 ../tools/make_font.py Fredoka-SemiBold.ttf 24 components/clockface/font_date_06.h FD --extra "éûÉ"
python3 ../tools/make_font.py Fredoka-SemiBold.ttf 31 components/clockface/font_num_06.h FN --only "0123456789"
```

(85B : 68, 20 et 27 px ; 43C : 89, 25 et 35 px.)

## Mode montre

« Affiche l'heure », « mode montre » : l'outil `mode_montre` de l'agent montre Lapinoo immobile avec l'heure, une fois
sa phrase dite. Un appui long (1 s) au milieu de l'image l'ouvre aussi. Deux cadrans : aiguilles (une carotte pour
les heures, une oreille pour les minutes), par défaut, ou grands chiffres avec la date. Un toucher au milieu passe de
l'un à l'autre, `style` aussi ; le choix est gardé en NVS.

- Pour la batterie : un dessin par minute, écran à 40 % de sa luminosité (15 % la nuit), micro non traité, Wi-Fi
  coupé après le délai de grâce du sommeil. L'heure se décale de quelques pixels chaque minute (AMOLED).
- De 8 h à 22 h : une petite histoire de la carte à chaque heure pile (elle compte dans les deux histoires du jour),
  une surprise à 15, 30 et 45. La nuit, il dort à son bureau et rien ne joue.
- Le bouton du haut quitte le mode montre et ouvre la conversation ; un toucher hors du milieu le quitte simplement ; un réveil ou
  un minuteur aussi. Une fois demandé, c'est son état de repos : il y revient une minute après une conversation,
  jusqu'à `mode_montre(actif=false)` ou une mise en sommeil.
- L'heure : SNTP, et le fuseau que le relais envoie (message `clock`), celui de la ville de la personne.
- Sur la 06, la date et la batterie remplacent les boutons sous l'image.
- Console USB : `montre`, `montre aiguilles`, `montre chiffres`.

## Carte microSD (FAT32, noms 8.3)

| Fichier | Rôle |
|---------|------|
| `lapinoo/avatar.tdv` | nouveau pack d'animation : recopié en flash au démarrage s'il diffère |
| `lapinoo/extras.tdv` | entrées au démarrage, surprises, météo, numéros (`spectacle`) |
| `lapinoo/jeu.tdv`, `reglages.tdv`, `peintre.tdv`, `histoire.tdv` | scènes de jeu, réglages, peintre, histoire |
| `lapinoo/snd/<boucle>.pcm` | son joué avec la boucle de même nom (PCM16 mono 16 kHz) |
| `lapinoo/photos/pNN.jpg` | tableaux du chevalet (JPEG 360 px) |
| `lapinoo/contes/cNN.mjp` + `cNN.pcm` | petites histoires sonorisées (`../tools/encode_story.py`) : 2 par jour au hasard (9 h-15 h, 15 h-21 h), et 1 fois sur 10 en touchant le tableau |
| `lapinoo/msg/messages.txt` + `yNN`, `bNN`, `fNN`, `mNN` (`.mjp` + `.pcm`) | films outside the stories, one line `code name seconds` each. `y`/`b`: video messages from Yeeti and Bobaar, on two days in three between 10:00 and 19:30, each once before any comes back: a chime, he takes his smartphone out (`telprend`), the message, he puts it down (`telpose`), then a reaction: he answers his friend aloud (the relay opens the conversation), smiles (`sourire`) or laughs (`rire`), or nothing. `f`: special days, the name says which (`anniv`: the person's birthday from the relay's memory, `valentin`, `paques`, `halloween`, `nicolas`, `noel`), once that day between 9:00 and 21:30. `m`: the weather (`pluie`, `neige`, `soleil`, `orage`) from the sky the relay sends: in the morning, when it changes (3 h at least) and after he has given the weather |
| `lapinoo/msg/tel.mjp`, `telprend.mjp`, `telpose.mjp`, `sourire.mjp`/`.pcm`, `rire.mjp`/`.pcm` | around the messages. Lapinou also writes first, on one day in two between 8:00 and 22:00: smartphone out, `tel` loops silently under his voice, put down. When he asks a question, his friend's reply comes 10 to 40 min later (the film is chosen first and the relay has him ask a question it answers); a simple remark gets none. The values are the `SEND_*` and `REPLY_*` defines above `send_message()` in `main.c` |
| `lapinoo/snd/notif.pcm` | the short chime when a message arrives |

`../tools/sd_upload.py PORT fichier [nom]` copie un fichier sur la carte par l'USB, sans la retirer
(`--dir snd *.pcm` pour les sons). Sans carte, la montre fonctionne avec le seul pack en flash.

## Compiler

ESP-IDF **v5.5** (testé avec 5.5.4). Sur macOS avec Homebrew par exemple :

```bash
. ~/esp/esp-idf-v5.5.4/export.sh
idf.py build
```

## Générer la configuration (`secrets/nvs_cfg.bin`)

1. Copie `secrets/wifi.env.example` en `secrets/wifi.env`. Remplis le Wi-Fi (un second réseau est optionnel) et
   `RELAY_URL`, l'adresse du relais (`wss://…/ws` derrière un tunnel, ou `ws://<ip>:8780/ws` sur le réseau local).
2. Le script lit `DEVICE_TOKEN` (et, si tu protèges le relais par Cloudflare Access, `CF_ACCESS_CLIENT_ID` et
   `CF_ACCESS_CLIENT_SECRET`) dans `../relay/.env`, ou dans le fichier indiqué par `RELAY_ENV=…`.
3. Lance-le avec l'environnement ESP-IDF chargé (il utilise `nvs_partition_gen`) :

```bash
python3 tools/make_cfg.py
```

Il écrit `secrets/nvs_cfg.bin` sans afficher de valeur. Le dossier `secrets/` est exclu par `.gitignore`.

Sans Wi-Fi connu à portée, la montre ouvre un réseau `LAPINOO-XXXX` et une page de configuration sur
<http://192.168.4.1> pour en choisir un. Le Wi-Fi saisi là est gardé en NVS.

## Installer

La carte se flashe par son port USB-C natif (`/dev/cu.usbmodem…` sur macOS). Si tu as plusieurs cartes ESP32,
vérifie la MAC avant d'écrire (`esptool.py --port … read_mac`).

```bash
esptool.py --chip esp32s3 --port /dev/cu.usbmodemXXXX --baud 921600 write_flash 0x0 build/bootloader/bootloader.bin 0x8000 build/partition_table/partition-table.bin 0x9000 secrets/nvs_cfg.bin 0x10000 build/avatar_fw.bin 0x310000 avatar.tdv
```

Application seule :

```bash
esptool.py --chip esp32s3 --port /dev/cu.usbmodemXXXX --baud 921600 write_flash 0x10000 build/avatar_fw.bin
```

## Console USB

Sur le port série USB, des lignes de texte pilotent la montre pour les tests : `b` (bouton), `t <texte>` (message
tapé comme s'il était dit), `tap x y` (toucher), `portal` (portail Wi-Fi), `wifireset`.

## Revenir au firmware d'usine

Le firmware d'usine se télécharge sur <https://hub.waveshare.com/projects/WS-PB29V2HJ?device=ESP32-S3-Touch-LCD-1.85B>
(sources : <https://github.com/waveshareteam/ESP32-S3-Touch-LCD-1.85B>). Efface la flash, puis écris le BIN fusionné
à `0x0`.
