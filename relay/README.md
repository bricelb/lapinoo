# Lapinoo relay

Connects the watch to an ElevenLabs conversational agent whose brain is an LLM (Claude Sonnet by default). The relay
runs in Docker on an always-on machine (a NAS, a mini-PC…), listens on port 8780 and keeps all the keys: the watch
only knows the relay's address and a device token.

```
watch ──wss──▶ tunnel / reverse proxy ──▶ relay (Docker, :8780) ──▶ ElevenLabs agent (STT, LLM, TTS)
                                              │
                                              ├─ web search (Tavily, Brave or Exa)
                                              ├─ emails (Himalaya, IMAP/SMTP), iCloud calendar and contacts (CalDAV/CardDAV)
                                              ├─ Lapinoo's memory (data/memoire.json)
                                              └─ Zoetrope frames on the local network (SSH, optional)
```

## Installation

1. Copy this folder to the server, then `cp .env.example .env`. Fill in at least `ELEVENLABS_API_KEY` and
   `OWNER_NAME` (the first name of the person Lapinoo lives with).
2. Create the agent: `python3 setup_agent.py`. The script creates a French-speaking agent, 16 kHz PCM in and out,
   and writes `ELEVENLABS_AGENT_ID` and a random `DEVICE_TOKEN` into `.env`, without printing any secret.
   `python3 setup_agent.py --list` shows the available voices and LLMs.
3. Start the relay: `docker compose up -d --build`. Check with `curl http://localhost:8780/health`.
4. Give the agent its tools and rules (games, stories, weather, emails…):
   `docker exec -i claude-avatar-relay python - < ../tools/agent_tools.py`. Run it again after every change of
   `OWNER_NAME`, `HOME_CITY` or `ZOETROPES`.
5. Make the relay reachable by the watch over `wss://`: a tunnel (Cloudflare Tunnel, Tailscale Funnel…) or a reverse
   proxy with a certificate, to `http://localhost:8780`. On the local network only, `ws://<ip>:8780/ws` is enough.

The relay refuses any connection without an `X-Device-Token` header equal to `DEVICE_TOKEN`. Behind Cloudflare
Access, the watch also sends `CF-Access-Client-Id` and `CF-Access-Client-Secret` (service token), checked by
Cloudflare.

## Several watches, several characters

One relay can serve several watches, each with its own character: Lapinoo (the default) and Yeeti are described in
`relay.py` (greetings, the `mes_capacites` sentence). The relay reads the watch's hello before opening the
conversation and picks the character from its firmware (`PERSONA_BY_FW=avatar-fw=yeeti`) or from `?persona=` in the
watch's address. Each character has its own ElevenLabs agent (`ELEVENLABS_AGENT_ID_YEETI`, its voice and its
prompt); the memory about people is shared. A new `.env` variable needs `docker compose up -d`, not just a restart.

`relay.py` is mounted read-only in the container: after a change, `docker restart claude-avatar-relay` is enough,
without rebuilding the image.

## Two characters together (duo mode)

With two watches (Lapinoo on the 1.85B, Yeeti on the 1.43C), the two characters can talk to each other. Nothing
changes with a single watch: duo mode only starts when both are awake and you ask them ("talk together"), and
"be quiet" stops it. It needs firmwares that keep their link to the relay while awake (hello `"presence":1`) and the
two tools `duo` and `message_pour` on the agents:

```bash
docker exec -i claude-avatar-relay python - < ../tools/duo_tools.py     # --remove to take them off
```

- **Near or far.** At startup, one character speaks out loud while the other watch's mic measures what it hears
  (only the loudness, never the sound). Heard: they are in the same room. Not heard after two tries: they are far
  apart and only communicate through the relay.
- **Messages.** "Tell Yeeti it's time for dinner": Yeeti says it on her watch, wherever it is. A character asleep for
  less than 3 minutes (its watch keeps the Wi-Fi that long) is woken up, except at night (10 pm to 8 am,
  `DUO_NIGHT`). Otherwise the message waits for them to wake up (12 h at most, `DUO_MSG_KEEP_H`), and the character
  who took it says right away that it was not delivered.
- **Taking turns.** The relay speaks each line itself in the character's voice (ElevenLabs synthesis, voice read from
  its agent) and waits until the watch has finished playing it (`played`) before the next one.
- **Theatre (in the same room).** "Tell me a story, both of you", "give me a quiz", a riddle, a puzzle, a debate,
  jokes, the daily bulletin, news, a fun fact, kind words: the relay has the scene written by an ElevenLabs text agent
  (the "writer", who checks facts on the web), then has it played line by line. Lapinoo adds his gestures (nod, pout,
  acts). When the scene asks a question, you answer by pressing the button of either watch; the scene goes on
  according to the answer (15 min at most, `DUO_ANSWER_MIN`). The writer is created once, and its id goes into
  `.env` (`ELEVENLABS_AGENT_ID_DUO`):

  ```bash
  docker exec -i claude-avatar-relay python - --writer < ../tools/duo_tools.py
  ```
- **The user first.** A press on a watch's button stops the duo and opens a normal conversation.
- The state (active, near or far, pending messages) is in `data/duo.json`.
- `../tools/duo_sim.py` simulates both watches to try it without hardware.

## Testing without the watch

```bash
python3 -m venv .venv && .venv/bin/pip install aiohttp sounddevice
.venv/bin/python talk.py                         # RELAY_URL from .env
.venv/bin/python talk.py ws://<ip>:8780/ws       # directly on the local network
```

The path is the watch's (token, relay, agent). The mic is muted while Lapinoo speaks: headphones avoid the echo.

## Watch ⇄ relay protocol (`/ws`)

- Headers: `X-Device-Token`, and `CF-Access-Client-Id` / `CF-Access-Client-Secret` behind Cloudflare Access.
- Binary frames: 16 kHz mono speech. The Lapinoo watch (hello `"codec":"adpcm"`) uses IMA ADPCM, 4 times lighter,
  both ways, and sends each whole sentence in a single message. Otherwise PCM16 LE in 20 ms frames (640 bytes).
- The relay sends `{"type":"audio_end"}` when the whole answer has arrived: the watch holds it until then, then plays
  it in one go.
- From the relay to the watch (JSON): `state` (`listening` | `thinking` | `speaking`), `interrupt` (empty the
  playback buffer), `user_text`, `agent_text`, `activity` (`read` | `act` | `zoe`), `tool` (tool run by the watch),
  `ready`, `error`.
- From the watch to the relay (JSON): `hello`, `text` (typed message), `tool_result`, `sleep` / `wake`.
- Presence link (hello `"presence":1`, `"asleep":0|1`): the relay does not open a conversation on connection.
  Watch → relay: `open` / `close` (the button), `asleep` / `awake`, `played` (speaker empty for 400 ms), `heard`
  (`rms`: one loudness value per 20 ms). Relay → watch: `wake`, `listen` (`ms` at most) / `listen_stop`, `end` (end
  of the conversation, the link stays).

## Memory and companionship

- Lapinoo remembers who is talking to him and a few dozen facts per person (tools `memoriser`, `oublier`,
  `souvenirs`, `changer_utilisateur`, `langue`) in `data/memoire.json`, a file you can read and edit by hand.
- Language: as soon as someone speaks English to a character, everything goes on in English (conversations with Lapinou and Yeeti, the duo's scenes and lines, video messages, screens, recorded phrases) until someone speaks French again. One language for the whole household, kept in `data/memoire.json` (`langue`) and sent to every watch as `{"type":"lang","code":"en"}` with each hello and on each change.
- The first sentence varies with the time since the last chat. After a long pause, he checks who woke him up; if it
  is `OWNER_NAME`, he gets the next appointment and the latest email to talk about them. `VARIED_GREETING=0` keeps
  the agent's fixed sentence.
- The agent must allow overriding the first sentence and the language (`agent_tools.py` turns this on).
- Watch time: to a watch whose hello contains `"clock":1`, the relay sends
  `{"type":"clock","epoch":…,"zone":"Europe/Paris","tz":"CET-1CEST,M3.5.0,M10.5.0/3"}`. The time zone is that of the
  person talking: their `fuseau` key, otherwise their `ville` looked up once in the Open-Meteo geocoder (no key
  needed), otherwise `TIMEZONE`. The agent's `fuseau(ville)` tool sets it and puts the watch back on time.

## Zoetrope frames (optional)

With `ZOETROPES=name=ip,…` in `.env`, Lapinoo drives Zoetrope photo frames over SSH (user `admin`): he drops a JSON
command into their queue. Put a dedicated key in `data/ssh/zoe_ed25519`, its public key in the frames'
`authorized_keys`, and their host keys in `data/ssh/known_hosts`.
