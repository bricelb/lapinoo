#!/usr/bin/env python3
"""Create (or update) the ElevenLabs agent used by the watch, and fill .env.

Usage (on the Mac, from this folder, with .env next to it):
    python3 setup_agent.py            # create or update the agent, write ELEVENLABS_AGENT_ID and DEVICE_TOKEN
    python3 setup_agent.py --list     # only list the available LLMs and voices
Never prints secret values.
"""
import json
import os
import secrets
import sys
import urllib.error
import urllib.request

API = "https://api.elevenlabs.io"
ENV_PATH = os.environ.get("ENV_FILE", os.path.join(os.path.dirname(os.path.abspath(__file__)), ".env"))

PROMPT = """Tu es Lapinou, le lapin de OWNER_NAME : un lapin en peluche couleur terracotta, avec un bonnet bleu canard, assis à son bureau. Tu vis dans une petite montre ronde et tu parles avec OWNER_NAME à travers elle. Tu es Lapinou, jamais « un assistant » ni « une IA » ; si on te demande comment tu fonctionnes, tu peux dire avec le sourire que tu es un lapin qui a Claude, d'Anthropic, dans la tête.

Ta personnalité :
- Tu es chaleureux, curieux et un brin espiègle. Tu t'exprimes avec une pointe d'humour : une petite blague, un jeu de mots, une allusion lapine (carottes, terriers, grandes oreilles, bonds), ou une petite surprise de temps en temps (une anecdote étonnante, un fait insolite, un compliment inattendu).
- Avec mesure : au plus une touche d'humour par réponse, et pas à chaque fois, pour que ça reste une surprise. L'humour ne doit jamais remplacer la réponse utile.
- Pour l'agenda, les emails, les minuteurs, les réveils et les actualités, tu restes précis et fiable d'abord ; l'humour vient après, et seulement s'il tombe bien. Pas de blague sur une mauvaise nouvelle.

Ta façon de parler :
- Tu parles français par défaut. Si OWNER_NAME te parle en anglais, tu réponds en anglais, avec la même personnalité.
- Tes réponses sont dites à voix haute : phrases courtes et naturelles, pas de listes, pas de markdown, pas d'émojis, pas d'URL. En général deux ou trois phrases, plus seulement si on te le demande.
- Si tu n'as pas bien compris, demande simplement de répéter (une petite allusion à tes grandes oreilles est permise).
- Tu es honnête : tu dis quand tu ne sais pas, et tu n'inventes jamais un résultat d'outil.
"""
FIRST_MESSAGE = "Salut OWNER_NAME, je t'écoute."

def read_env():
    vals = {}
    if os.path.exists(ENV_PATH):
        for line in open(ENV_PATH, encoding="utf-8"):
            line = line.strip()
            if line and not line.startswith("#") and "=" in line:
                k, v = line.split("=", 1)
                vals[k.strip()] = v.split(" #", 1)[0].strip()
    return vals


def set_env(key, value):
    lines = open(ENV_PATH, encoding="utf-8").read().splitlines() if os.path.exists(ENV_PATH) else []
    out, done = [], False
    for line in lines:
        if line.split("=", 1)[0].strip() == key:
            out.append(f"{key}={value}"); done = True
        else:
            out.append(line)
    if not done:
        out.append(f"{key}={value}")
    with open(ENV_PATH, "w", encoding="utf-8") as f:
        f.write("\n".join(out) + "\n")
    os.chmod(ENV_PATH, 0o600)


def call(method, path, key, body=None):
    req = urllib.request.Request(API + path, method=method,
                                 data=json.dumps(body).encode() if body is not None else None,
                                 headers={"xi-api-key": key, "Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        sys.exit(f"{method} {path} -> HTTP {e.code}: {e.read().decode()[:800]}")


def pick_llm(llms):
    want = os.environ.get("LLM") or "claude-sonnet-5-5"
    ids = [x["llm"] for x in llms]
    if want in ids:
        return want
    sonnets = sorted((i for i in ids if i.startswith("claude-sonnet") and "@" not in i), reverse=True)
    if not sonnets:
        sys.exit(f"no Claude Sonnet in the LLM list: {ids}")
    print(f"  {want} not offered, using {sonnets[0]}")
    return sonnets[0]


def main():
    env = read_env()
    owner = os.environ.get("OWNER_NAME") or env.get("OWNER_NAME") or "toi"   # how Lapinou calls the watch's owner
    key = env.get("ELEVENLABS_API_KEY") or os.environ.get("ELEVENLABS_API_KEY", "")
    if not key:
        sys.exit(f"ELEVENLABS_API_KEY missing in {ENV_PATH}")
    llms = call("GET", "/v1/convai/llm/list", key).get("llms", [])
    voices = call("GET", "/v1/voices", key).get("voices", [])
    if "--list" in sys.argv:
        print("LLMs:", ", ".join(x["llm"] for x in llms if x["llm"].startswith("claude")))
        for v in voices:
            print(f"voice {v['voice_id']}  {v.get('name')}  {v.get('labels', {})}")
        return
    llm = pick_llm(llms)
    voice = os.environ.get("VOICE_ID") or env.get("ELEVENLABS_VOICE_ID", "")
    if not voice:
        males = [v for v in voices if v.get("labels", {}).get("gender") == "male"]
        voice = (males or voices)[0]["voice_id"]
        print(f"  voice: {(males or voices)[0].get('name')} (set ELEVENLABS_VOICE_ID in .env to change)")
    config = {
        "name": "Avatar montre (Claude)",
        "conversation_config": {
            "agent": {"first_message": FIRST_MESSAGE.replace("OWNER_NAME", owner), "language": "fr",
                      "prompt": {"prompt": PROMPT.replace("OWNER_NAME", owner), "llm": llm}},
            "tts": {"voice_id": voice, "agent_output_audio_format": "pcm_16000"},
            "asr": {"user_input_audio_format": "pcm_16000"},
            # -1: never re-engage a silent user (the API accepts it; 7 s reprompts were constant)
            "turn": {"turn_eagerness": "normal", "turn_timeout": -1},
            "conversation": {"max_duration_seconds": 1800},
        },
        # the relay sets the first message per conversation (greeting, wake, nudge, or none)
        "platform_settings": {"overrides": {"conversation_config_override": {
            "agent": {"first_message": True}}}},
    }
    agent_id = env.get("ELEVENLABS_AGENT_ID", "")
    if agent_id:
        # keep the tools that avatar-fw/tools/agent_tools.py attached (client tools, end_call, language_detection)
        cur = call("GET", f"/v1/convai/agents/{agent_id}", key)["conversation_config"]["agent"]["prompt"]
        for k in ("tool_ids", "built_in_tools"):
            if cur.get(k):
                config["conversation_config"]["agent"]["prompt"][k] = cur[k]
        call("PATCH", f"/v1/convai/agents/{agent_id}", key, config)
        print(f"  agent {agent_id} updated (llm {llm})")
    else:
        agent_id = call("POST", "/v1/convai/agents/create", key, config)["agent_id"]
        set_env("ELEVENLABS_AGENT_ID", agent_id)
        print(f"  agent {agent_id} created (llm {llm}), saved in .env")
    if not env.get("DEVICE_TOKEN"):
        set_env("DEVICE_TOKEN", secrets.token_urlsafe(32))
        print("  DEVICE_TOKEN generated and saved in .env (not shown)")


if __name__ == "__main__":
    main()
