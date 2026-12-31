# Yeeti : firmware simplifié pour la Waveshare ESP32-S3-Touch-AMOLED-1.43C

Version simplifiée du firmware, pour la montre ronde **ESP32-S3-Touch-AMOLED-1.43C** (AMOLED 466x466). Son
personnage est **Yeeti**, une petite créature qui ne ressemble à aucun animal connu : plus posée que Lapinou et très
cultivée, avec sa propre voix. Lapinou reste sur la 1.85B (`../firmware`), et les deux montres passent par le même
relais (`../relay`), chacune avec son agent.

C'est le premier firmware du projet, d'où vient celui de la 1.85B. Il a moins d'animations, mais les mêmes
conversations à voix haute.

Ce qu'il fait :

- avatar animé en 9 boucles (attente, écoute, réflexion, parole, endormissement, sommeil, réveil) lues depuis la
  flash, à 25 images par seconde ;
- conversation à voix haute : un appui sur le bouton du haut (BOOT) ouvre la conversation, un second la ferme ;
  elle se ferme aussi seule après 30 s de silence ;
- annulation d'écho : le micro reste ouvert pendant que Lapinou parle, on peut l'interrompre à la voix ;
- voix compressée en IMA ADPCM dans les deux sens (4 fois moins de données que du PCM 16 bits), phrases envoyées
  entières au relais, et réserve de voix qui grossit autant que le Wi-Fi le permet ;
- outils locaux : volume, sommeil, heure (SNTP), minuteurs et réveils qui survivent à un redémarrage ;
- écran tactile : toucher Lapinou ouvre le choix du volume (muet, 25 %, 50 %, 75 %, max) et du sommeil.

Il n'a pas de carte microSD, de scènes (jeu, histoire, peintre, réglages), de portail Wi-Fi ni de jauge de batterie :
voir le tableau des différences dans [`../firmware/README.md`](../firmware/README.md). Les outils que l'agent
déclare pour la 1.85B seulement (`mode_jeu`, `spectacle`…) reçoivent une erreur de la 43C, sans gêner la conversation.

## Le personnage sur le relais

Le relais choisit le personnage d'après le firmware annoncé par la montre (`"fw":"avatar-fw …"`). Dans son `.env` :
`PERSONA_BY_FW=avatar-fw=yeeti` et `ELEVENLABS_AGENT_ID_YEETI=…` (voir [`../relay/README.md`](../relay/README.md)).
Sans ces réglages, la 43C parle avec l'agent par défaut, celui de Lapinou.

## Plan de la mémoire flash (8 Mo)

| Adresse    | Taille     | Contenu                                                    |
|------------|------------|------------------------------------------------------------|
| `0x0`      |            | bootloader                                                 |
| `0x8000`   |            | table des partitions (`partitions.csv`)                    |
| `0x9000`   | `0x6000`   | NVS : Wi-Fi, URL du relais, jetons (`secrets/nvs_cfg.bin`) |
| `0x10000`  | `0x2C0000` | application `avatar_fw.bin`                                |
| `0x2D0000` | `0x530000` | pack d'animation `avatar-466.tdv` (format TDV1)            |

## Pack d'animation 466 px

Le pack n'est pas dans ce dépôt : télécharge `avatar-466.tdv`, celui de Yeeti, depuis la
[release media-43c-yeeti-v0.1](https://github.com/bricelb/lapinoo/releases/tag/media-43c-yeeti-v0.1). Le pack de
Lapinou en 466 px reste dans la [release media-43c-v0.1](https://github.com/bricelb/lapinoo/releases/tag/media-43c-v0.1)
et se flashe de la même façon. Un pack se fabrique avec
`../tools/encode_td.py` (466 px) ; il doit contenir au moins les boucles `neutre`, `attente`, `ecoute`,
`reflexion`, `parole1`, `parole2`, `endort`, `dodo` et `reveil`.

## Compiler

ESP-IDF **v5.5** (testé avec 5.5.4). Le composant `codec_board` vient de `../firmware/components` : garde les deux
dossiers côte à côte.

```bash
. ~/esp/esp-idf-v5.5.4/export.sh
idf.py build
```

## Générer la configuration (`secrets/nvs_cfg.bin`)

Comme pour la 1.85B :

1. Copie `secrets/wifi.env.example` en `secrets/wifi.env`. Remplis le Wi-Fi (un second réseau est optionnel) et
   `RELAY_URL`, l'adresse du relais (`wss://…/ws` derrière un tunnel, ou `ws://<ip>:8780/ws` sur le réseau local).
2. Le script lit `DEVICE_TOKEN` (et, si tu protèges le relais par Cloudflare Access, `CF_ACCESS_CLIENT_ID` et
   `CF_ACCESS_CLIENT_SECRET`) dans `../relay/.env`, ou dans le fichier indiqué par `RELAY_ENV=…`.
3. Lance-le avec l'environnement ESP-IDF chargé :

```bash
python3 tools/make_cfg.py
```

Il écrit `secrets/nvs_cfg.bin` sans afficher de valeur. Le dossier `secrets/` est exclu par `.gitignore`. Cette
version n'a pas de portail Wi-Fi : le réseau se choisit seulement ici.

## Installer

La carte se flashe par son port USB-C (`/dev/cu.usbmodem…` sur macOS). Si tu as plusieurs cartes ESP32, vérifie la
MAC avant d'écrire (`esptool.py --port … read_mac`).

```bash
esptool.py --chip esp32s3 --port /dev/cu.usbmodemXXXX --baud 921600 write_flash 0x0 build/bootloader/bootloader.bin 0x8000 build/partition_table/partition-table.bin 0x9000 secrets/nvs_cfg.bin 0x10000 build/avatar_fw.bin 0x2D0000 avatar-466.tdv
```

Application seule (garde le Wi-Fi et le pack) :

```bash
idf.py -p /dev/cu.usbmodemXXXX app-flash
```

Ouvrir le port série USB redémarre la montre.

## Matériel

| Fonction | 1.43C |
|----------|-------|
| Écran | CO5300 AMOLED 466x466, QSPI 40 MHz, luminosité par la commande 0x51 |
| Tactile | CST820, RST 16, monté tourné de 180° |
| Codec | ES8311 + ES7210, I2C 47/48, PA 46 (carte `S3_AMOLED_1_43C` dans `codec_board/board_cfg.txt`) |
| Batterie | tension par ADC (GPIO4) |
| Flash / PSRAM | 8 Mo / 8 Mo |
