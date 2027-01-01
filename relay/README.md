# Relais de Lapinoo

Relie la montre à un agent conversationnel ElevenLabs dont le cerveau est un LLM (Claude Sonnet par défaut). Le
relais tourne dans Docker sur une machine toujours allumée (un NAS, un mini-PC…), écoute sur le port 8780 et garde
toutes les clés : la montre ne connaît que l'adresse du relais et un jeton d'appareil.

```
montre ──wss──▶ tunnel / reverse proxy ──▶ relais (Docker, :8780) ──▶ agent ElevenLabs (STT, LLM, TTS)
                                              │
                                              ├─ recherche web (Tavily, Brave ou Exa)
                                              ├─ emails (Himalaya, IMAP/SMTP), agenda et contacts iCloud (CalDAV/CardDAV)
                                              ├─ mémoire de Lapinou (data/memoire.json)
                                              └─ cadres Zoetrope sur le réseau local (SSH, optionnel)
```

## Installation

1. Copie ce dossier sur le serveur, puis `cp .env.example .env`. Remplis au moins `ELEVENLABS_API_KEY` et
   `OWNER_NAME` (le prénom de la personne avec qui Lapinou vit).
2. Crée l'agent : `python3 setup_agent.py`. Le script crée un agent en français, PCM 16 kHz en entrée et en sortie,
   et écrit `ELEVENLABS_AGENT_ID` et un `DEVICE_TOKEN` aléatoire dans `.env`, sans afficher de secret.
   `python3 setup_agent.py --list` affiche les voix et les LLM disponibles.
3. Démarre le relais : `docker compose up -d --build`. Vérifie avec `curl http://localhost:8780/health`.
4. Donne à l'agent ses outils et ses règles (jeux, histoires, météo, emails…) :
   `docker exec -i claude-avatar-relay python - < ../tools/agent_tools.py`. Relance-le après chaque changement de
   `OWNER_NAME`, `HOME_CITY` ou `ZOETROPES`.
5. Rends le relais joignable par la montre en `wss://` : un tunnel (Cloudflare Tunnel, Tailscale Funnel…) ou un
   reverse proxy avec un certificat, vers `http://localhost:8780`. Sur le réseau local seul, `ws://<ip>:8780/ws`
   suffit.

Le relais refuse toute connexion sans l'en-tête `X-Device-Token` égal à `DEVICE_TOKEN`. Derrière Cloudflare Access,
la montre envoie aussi `CF-Access-Client-Id` et `CF-Access-Client-Secret` (jeton de service), vérifiés par Cloudflare.

## Plusieurs montres, plusieurs personnages

Un même relais peut servir plusieurs montres, chacune avec son personnage : Lapinou (par défaut) et Yeeti sont décrits
dans `relay.py` (accueils, phrase de `mes_capacites`). Le relais lit le hello de la montre avant d'ouvrir la conversation
et choisit le personnage d'après son firmware (`PERSONA_BY_FW=avatar-fw=yeeti`) ou d'après `?persona=` dans l'adresse
de la montre. Chaque personnage a son propre agent ElevenLabs (`ELEVENLABS_AGENT_ID_YEETI`, sa voix et son prompt) ;
la mémoire des personnes est commune. Une variable `.env` ajoutée demande `docker compose up -d`, pas un simple restart.

`relay.py` est monté en lecture seule dans le conteneur : après une modification, `docker restart claude-avatar-relay`
suffit, sans reconstruire l'image.

## Deux personnages ensemble (mode duo)

Avec deux montres (Lapinou sur la 1.85B, Yeeti sur la 1.43C), les deux personnages peuvent se parler. Rien ne change
avec une seule montre : le mode duo ne démarre que si les deux sont réveillés et qu'on le leur demande
(« parlez ensemble »), et « taisez-vous » l'arrête. Il demande des firmwares qui gardent leur liaison avec le relais
pendant l'éveil (hello `"presence":1`) et les deux outils `duo` et `message_pour` sur les agents :

```bash
docker exec -i claude-avatar-relay python - < ../tools/duo_tools.py     # --remove pour les retirer
```

- **Proches ou loin.** Au démarrage, un personnage parle à voix haute pendant que le micro de l'autre montre mesure
  ce qu'il entend (seulement le volume, jamais le son). Entendu : ils sont dans la même pièce. Pas entendu après
  deux essais : ils sont loin et ne communiquent plus que par le relais.
- **Messages.** « Dis à Yeeti qu'on doit passer à table » : Yeeti le dit sur sa montre, là où elle est. Un personnage
  endormi depuis moins de 3 minutes (sa montre garde le Wi-Fi ce temps-là) est réveillé, sauf la nuit (22 h à 8 h,
  `DUO_NIGHT`). Sinon le message attend son réveil (12 h au plus, `DUO_MSG_KEEP_H`), et le personnage qui l'a reçu
  dit tout de suite qu'il n'est pas remis.
- **Tour de parole.** Le relais dit lui-même chaque réplique avec la voix du personnage (synthèse ElevenLabs, voix lue
  sur son agent) et attend que la montre ait fini de la jouer (`played`) avant la suivante.
- **Théâtre (dans la même pièce).** « Racontez-moi une histoire tous les deux », « faites-moi un quiz », une devinette,
  une énigme, un débat, des blagues, le bulletin du jour, des nouvelles, une anecdote, des mots gentils : le relais fait
  écrire la scène par un agent texte ElevenLabs (le « scénariste », qui vérifie les faits sur le web), puis la fait jouer
  réplique par réplique. Lapinou ajoute ses gestes (hochet, moue, numéros). Quand la scène pose une question, on y
  répond en appuyant sur le bouton d'une des deux montres ; la scène reprend selon la réponse (15 min au plus,
  `DUO_ANSWER_MIN`). Le scénariste se crée une fois, et son id va dans `.env` (`ELEVENLABS_AGENT_ID_DUO`) :

  ```bash
  docker exec -i claude-avatar-relay python - --writer < ../tools/duo_tools.py
  ```
- **L'utilisateur d'abord.** Un appui sur le bouton d'une montre arrête le duo et ouvre une conversation normale.
- L'état (actif, proches ou loin, messages en attente) est dans `data/duo.json`.
- `../tools/duo_sim.py` simule les deux montres pour essayer sans matériel.

## Tester sans la montre

```bash
python3 -m venv .venv && .venv/bin/pip install aiohttp sounddevice
.venv/bin/python talk.py                         # RELAY_URL de .env
.venv/bin/python talk.py ws://<ip>:8780/ws       # directement sur le réseau local
```

Le chemin est celui de la montre (jeton, relais, agent). Le micro est coupé pendant que Lapinou parle : un casque
évite l'écho.

## Protocole montre ⇄ relais (`/ws`)

- En-têtes : `X-Device-Token`, et `CF-Access-Client-Id` / `CF-Access-Client-Secret` derrière Cloudflare Access.
- Trames binaires : parole 16 kHz mono. La montre Lapinoo (hello `"codec":"adpcm"`) utilise l'IMA ADPCM, 4 fois plus léger,
  dans les deux sens, et envoie chaque phrase entière en un seul message. Sinon PCM16 LE en trames de 20 ms (640 octets).
- Le relais envoie `{"type":"audio_end"}` quand toute la réponse est arrivée : la montre la garde jusque-là, puis la joue d'un trait.
- Du relais vers la montre (JSON) : `state` (`listening` | `thinking` | `speaking`), `interrupt` (vider le tampon de
  lecture), `user_text`, `agent_text`, `activity` (`read` | `act` | `zoe`), `tool` (outil exécuté par la montre),
  `ready`, `error`.
- De la montre vers le relais (JSON) : `hello`, `text` (message tapé), `tool_result`, `sleep` / `wake`.
- Liaison de présence (hello `"presence":1`, `"asleep":0|1`) : le relais n'ouvre pas de conversation à la connexion.
  Montre → relais : `open` / `close` (le bouton), `asleep` / `awake`, `played` (haut-parleur vide depuis 400 ms),
  `heard` (`rms` : un volume par 20 ms). Relais → montre : `wake`, `listen` (`ms` au plus) / `listen_stop`, `end`
  (fin de la conversation, la liaison reste).

## Mémoire et compagnon

- Lapinou retient qui lui parle et quelques dizaines d'infos par personne (outils `memoriser`, `oublier`,
  `souvenirs`, `changer_utilisateur`, `langue`) dans `data/memoire.json`, un fichier lisible et modifiable à la main.
- Il parle français ou anglais selon la personne, et retient sa langue.
- La première phrase varie selon le temps écoulé depuis la dernière discussion. Après une longue pause, il vérifie
  qui l'a réveillé ; si c'est `OWNER_NAME`, il reçoit le prochain rendez-vous et le dernier email pour en parler.
  `VARIED_GREETING=0` garde la phrase fixe de l'agent.
- L'agent doit autoriser le remplacement de la première phrase et de la langue (`agent_tools.py` l'active).
- Heure des montres : à une montre dont le hello contient `"clock":1`, le relais envoie
  `{"type":"clock","epoch":…,"zone":"Europe/Paris","tz":"CET-1CEST,M3.5.0,M10.5.0/3"}`. Le fuseau est celui de la
  personne qui parle : sa clé `fuseau`, sinon sa `ville` cherchée une fois dans le géocodeur Open-Meteo (sans clé),
  sinon `TIMEZONE`. L'outil `fuseau(ville)` de l'agent le règle et remet la montre à l'heure.

## Cadres Zoetrope (optionnel)

Avec `ZOETROPES=nom=ip,…` dans `.env`, Lapinou pilote des cadres photo Zoetrope par SSH (utilisateur `admin`) : il
dépose une commande JSON dans leur file d'attente. Mets une clé dédiée dans `data/ssh/zoe_ed25519`, sa clé publique
dans les `authorized_keys` des cadres, et leurs clés d'hôte dans `data/ssh/known_hosts`.
