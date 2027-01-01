# Lapinoo

Lapinou est un lapin en peluche qui vit dans une montre ronde et avec qui on parle à voix haute. Il répond en
français ou en anglais, joue, raconte des histoires, donne la météo, l'heure, des minuteurs et des réveils, lit
l'agenda et les emails de son propriétaire, et s'anime à l'écran pendant qu'il écoute, réfléchit et parle.

*Lapinou is a plush rabbit living in a round ESP32-S3 watch. You talk to him out loud; a small relay connects the
watch to an ElevenLabs voice agent with an LLM brain. This repo holds the watch firmware, the relay and the tools.*

## Comment ça marche

```
Montre ESP32-S3 (micro, haut-parleur, écran 360 px)
   │  audio PCM 16 kHz dans les deux sens + messages JSON, en WebSocket (wss)
   ▼
Relais Docker (NAS, mini-PC…) : garde les clés, ajoute les outils (web, emails, agenda, mémoire)
   │
   ▼
Agent ElevenLabs : reconnaissance vocale, LLM (Claude Sonnet par défaut), synthèse vocale
```

La montre fait l'annulation d'écho, l'animation (format TDV1 : tuiles delta JPEG lues depuis la flash ou la carte
SD) et les outils locaux (volume, sommeil, heure, minuteurs, réveils, batterie, luminosité, Wi-Fi). Le relais fait
le reste et ne laisse jamais sortir une clé d'API.

## Matériel

- [Waveshare ESP32-S3-Touch-LCD-1.85B](https://www.waveshare.com/esp32-s3-touch-lcd-1.85b.htm) : ESP32-S3, 16 Mo
  de flash, 8 Mo de PSRAM, écran rond 360x360, tactile, codec audio ES8311 + ES7210, IMU, jauge de batterie.
- Une carte microSD (FAT32) pour les scènes et les sons, facultative.
- Une machine toujours allumée avec Docker pour le relais.

## Contenu

| Dossier | Contenu |
|---------|---------|
| [`firmware/`](firmware/) | firmware ESP-IDF de la montre : compiler, configurer, flasher, carte SD |
| [`firmware-43c/`](firmware-43c/) | Yeeti, firmware simplifié pour la ESP32-S3-Touch-AMOLED-1.43C (466 px) : moins d'animations, mêmes conversations |
| [`relay/`](relay/) | relais Python (aiohttp) en Docker, création de l'agent, client de test |
| [`tools/`](tools/) | outils de l'agent (`agent_tools.py`), encodeurs d'animation, copie sur la carte SD, banc d'écoute, polices et icônes |

## Mise en œuvre, dans l'ordre

1. **Comptes** : une clé [ElevenLabs](https://elevenlabs.io) (agents conversationnels). Facultatif : une clé de
   recherche web (Tavily, Brave Search ou Exa), un mot de passe d'application pour l'email (IMAP/SMTP) et iCloud.
2. **Relais** : suis [`relay/README.md`](relay/README.md). À la fin, `curl http://localhost:8780/health` répond et
   `talk.py` permet déjà de parler à Lapinou depuis un ordinateur.
3. **Accès depuis l'extérieur** : un tunnel ou un reverse proxy en HTTPS vers le port 8780, pour que la montre
   joigne le relais en `wss://` hors de chez toi.
4. **Animations et sons** : télécharge-les depuis la [release media-v0.3](https://github.com/bricelb/lapinoo/releases/tag/media-v0.3)
   (voir ci-dessous).
5. **Firmware** : suis [`firmware/README.md`](firmware/README.md) : générer `secrets/nvs_cfg.bin` (Wi-Fi, adresse
   du relais, jeton), compiler avec ESP-IDF 5.5, flasher.
6. **Premier démarrage** : sans Wi-Fi connu, la montre ouvre le réseau `LAPINOO-XXXX` ; connecte-toi et ouvre
   <http://192.168.4.1> pour choisir le Wi-Fi. Touche l'écran ou appuie sur le bouton du haut pour parler.

## Animations et sons

La [release media-v0.3](https://github.com/bricelb/lapinoo/releases/tag/media-v0.3) contient un jeu de fichiers par
montre :

| Montre | Carte microSD | Pack principal seul | Adresse en flash |
| --- | --- | --- | --- |
| 1.85B (ronde, 360 px) | `lapinoo-sd-85b.zip` | `avatar-360.tdv` | `0x310000` |
| AMOLED 2.06 (410 × 502 px) | `lapinoo-sd-06.zip` | `avatar-410.tdv` | `0x290000` |

Chaque zip contient tout le contenu de la carte, rangé comme sur la carte (`lapinoo/…`) : le pack principal, les
scènes (jeu, histoire, réglages, peintre, extras), les sons, les tableaux du chevalet et les histoires animées
(`contes/`).

Installation :

1. Formate une carte microSD en FAT32 et dézippe le zip de ta montre à sa racine : tu dois obtenir
   `lapinoo/avatar.tdv`, `lapinoo/extras.tdv`, `lapinoo/snd/…`, `lapinoo/photos/…`, `lapinoo/contes/…`.
2. Mets la carte dans la montre. Au démarrage, le firmware voit que `lapinoo/avatar.tdv` diffère de la flash et le
   recopie, puis joue. Tu peux aussi flasher le pack principal toi-même à l'adresse du tableau (voir
   [`firmware/README.md`](firmware/README.md)).

Tu peux aussi copier un fichier sur la carte sans la retirer, par le câble USB, avec `tools/sd_upload.py`.

Sans carte, la montre fonctionne avec le seul pack en flash, sans scènes ni sons. Les empreintes sha256 sont dans les
notes de la release.

## Secrets

Aucun secret n'est dans ce dépôt. Ils vivent dans `relay/.env` (sur le serveur) et `firmware/secrets/` (sur
l'ordinateur qui flashe), tous deux exclus par `.gitignore`. Les fichiers `*.example` montrent ce qu'il faut remplir.

---

Lapinoo © 2027 Ex Cursus SRL. Code sous [licence MIT](LICENSE).
Les polices de la montre sont tirées de [Fredoka](https://github.com/hafontia/Fredoka-One) (SIL Open Font License 1.1, voir
[`firmware/main/OFL-Fredoka.txt`](firmware/main/OFL-Fredoka.txt)).
