#!/usr/bin/env python3
"""Add the duo tools (duo, message_pour) and their rule to both characters' ElevenLabs agents, keeping every
other tool and the rest of the prompt as they are. Run it again after agent_tools.py, which rewrites the tools.
Only useful with two watches: duo mode is then started by voice (« parlez ensemble »), see relay/README.md.

Reads ELEVENLABS_API_KEY, ELEVENLABS_AGENT_ID (Lapinou) and ELEVENLABS_AGENT_ID_YEETI from the relay's .env, or
from the environment when run inside the relay container:
  docker exec -i claude-avatar-relay python - < duo_tools.py          (add --remove to take them away)
Saves each agent as it was in /app/data (or next to the .env) before changing it. Never prints a key.
"""
import json, os, sys, time, urllib.request, urllib.error

ENV = os.environ.get("RELAY_ENV", os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "relay", ".env"))
env = dict(os.environ)
if os.path.exists(ENV) and "ELEVENLABS_API_KEY" not in env:
    for line in open(ENV, encoding="utf-8"):
        line = line.strip()
        if line and not line.startswith("#") and "=" in line:
            k, v = line.split("=", 1)
            env[k.strip()] = v.strip()
KEY = env["ELEVENLABS_API_KEY"]
API = "https://api.elevenlabs.io"
REMOVE = "--remove" in sys.argv
BACKUP = "/app/data" if os.path.isdir("/app/data") else os.path.dirname(ENV)
CHARS = {"lapinou": ("Lapinou", env.get("ELEVENLABS_AGENT_ID")), "yeeti": ("Yeeti", env.get("ELEVENLABS_AGENT_ID_YEETI"))}


def call(method, path, body=None):
    req = urllib.request.Request(API + path, method=method, data=json.dumps(body).encode() if body is not None else None,
                                 headers={"xi-api-key": KEY, "Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        sys.exit(f"{method} {path} -> HTTP {e.code}: {e.read().decode()[:600]}")


def client_tool(name, desc, props=None, required=None, timeout=10):
    return {"type": "client", "name": name, "description": desc, "expects_response": True, "response_timeout_secs": timeout,
            "parameters": {"type": "object", "properties": props or {}, "required": required or []}}


def tools_for(me, you):
    S = lambda d, **kw: dict({"type": "string", "description": d}, **kw)
    return [
        client_tool("duo", f"Mode duo avec {you}, l'autre personnage, sur l'autre montre. action=commencer quand on vous demande de parler "
                    "ensemble (« parlez ensemble », « discutez tous les deux », « dis bonjour à " + you + " »...) ; action=arreter quand on "
                    "vous dit de vous taire ou d'arrêter (« taisez-vous », « chut tous les deux ») ; action=etat pour savoir si le mode est "
                    "actif et si l'autre est réveillé. Lis la réponse et suis-la.",
                    {"action": S("commencer, arreter ou etat", enum=["commencer", "arreter", "etat"])}, ["action"]),
        client_tool("message_pour", f"Transmet un message à {you}, qui le dira à voix haute sur sa montre, là où elle se trouve "
                    f"(« dis à {you} qu'on passe à table »). annonce : la phrase exacte que {you} dira, à la première personne, par exemple "
                    f"« {me} me dit qu'on doit passer à table. ». Dis ensuite honnêtement ce que la réponse indique : transmis, ou pas remis.",
                    {"annonce": S(f"La phrase que {you} dira, telle quelle"), "pour": S("Le personnage qui reçoit le message")}, ["annonce"]),
    ]


RULE = "\n- Duo : "
for persona, (me, aid) in CHARS.items():
    if not aid:
        print(f"{persona}: no agent id, skipped")
        continue
    you = next(n for p, (n, a) in CHARS.items() if p != persona)
    agent = call("GET", f"/v1/convai/agents/{aid}")
    json.dump(agent, open(os.path.join(BACKUP, f"agent_backup_{time.strftime('%Y%m%d_%H%M%S')}_{persona}.json"), "w"), ensure_ascii=False)
    pr = agent["conversation_config"]["agent"]["prompt"]
    tools = [t for t in pr.get("tools") or [] if t.get("name") not in ("duo", "message_pour")]
    text = pr["prompt"]
    i = text.find(RULE)
    if i >= 0:
        j = text.find("\n- ", i + 1)
        text = text[:i] + (text[j:] if j >= 0 else "")
    if not REMOVE:
        tools += tools_for(me, you)
        text = text.rstrip() + RULE + (f"{you} est l'autre personnage, sur une autre montre. N'en parle jamais de toi-même : utilise duo "
                                       f"et message_pour seulement quand on te le demande, ou quand un message [Système] dit que le "
                                       "mode duo est actif. Un message [Système] qui te demande de dire un message tel quel : dis-le tel quel.")
    res = call("PATCH", f"/v1/convai/agents/{aid}", {"conversation_config": {"agent": {"prompt": {"prompt": text, "tools": tools}}}})
    names = [t.get("name") for t in res["conversation_config"]["agent"]["prompt"].get("tools") or []]
    print(f"{persona}: {len(names)} tools, duo {'present' if 'duo' in names else 'absent'}, message_pour "
          f"{'present' if 'message_pour' in names else 'absent'}")
