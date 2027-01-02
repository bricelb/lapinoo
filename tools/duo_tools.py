#!/usr/bin/env python3
"""Add the duo tools (duo, message_pour) and their rule to both characters' ElevenLabs agents, keeping every
other tool and the rest of the prompt as they are. Run it again after agent_tools.py, which rewrites the tools.
Only useful with two watches: duo mode is then started by voice (« parlez ensemble »), see relay/README.md.

Reads ELEVENLABS_API_KEY, ELEVENLABS_AGENT_ID (Lapinou) and ELEVENLABS_AGENT_ID_YEETI from the relay's .env, or
from the environment when run inside the relay container:
  docker exec -i claude-avatar-relay python - < duo_tools.py          (add --remove to take them away)
  docker exec -i claude-avatar-relay python - --writer < duo_tools.py (creates or updates the scene writer agent)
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
                    "ensemble (« parlez ensemble », « discutez tous les deux », « dis bonjour à " + you + " », en anglais « talk together », "
                    "« talk to each other », « say hello to " + you + " »...) ; action=arreter quand on "
                    "vous dit de vous taire ou d'arrêter (« taisez-vous », « chut tous les deux », en anglais « be quiet », "
                    "« stop talking », « shush, you two ») ; action=etat pour savoir si le mode est "
                    "actif et si l'autre est réveillé ; action=scene quand on vous demande de jouer, raconter ou faire quelque chose "
                    "« tous les deux » / « both of you » (histoire, blagues, devinette, énigme, quiz, débat, bulletin du jour, nouvelles, anecdote, mots "
                    "gentils, papotage), et avec genre=capacites quand on vous demande ce que vous savez faire ensemble (« what can you do together? ») ; action=reponse quand une scène attend la réponse de la personne et qu'elle répond. "
                    "Lis la réponse et suis-la, et réponds toujours dans la langue de la conversation.",
                    {"action": S("commencer, arreter, etat, scene ou reponse", enum=["commencer", "arreter", "etat", "scene", "reponse"]),
                     "genre": S("Pour scene : le genre", enum=["histoire", "blague", "devinette", "enigme", "quiz", "debat", "bulletin",
                                                              "nouvelles", "anecdote", "gentillesse", "papotage", "capacites", "libre"]),
                     "sujet": S("Pour scene, facultatif : le sujet ou le thème demandé"),
                     "joueur": S("Pour devinette, énigme ou quiz : moi si la personne veut jouer elle-même (« pose-moi une devinette », "
                                 "« je veux deviner », « ask me a riddle », « I want to guess »), eux si les deux personnages jouent entre eux (par défaut, et toujours pour « tous les deux », "
                                 "« entre vous », « ensemble »)", enum=["eux", "moi"]),
                     "texte": S("Pour reponse : ce que la personne a répondu, tel quel")}, ["action"], timeout=20),
        client_tool("message_pour", f"Transmet un message à {you}, qui le dira à voix haute sur sa montre, là où elle se trouve "
                    f"(« dis à {you} qu'on passe à table », « tell {you} dinner is ready »). annonce : la phrase exacte que {you} dira, "
                    f"à la première personne, dans la langue de la conversation, par exemple « {me} me dit qu'on doit passer à table. » "
                    f"ou « {me} says dinner is ready. ». Dis ensuite honnêtement ce que la réponse indique : transmis, ou pas remis.",
                    {"annonce": S(f"La phrase que {you} dira, telle quelle"), "pour": S("Le personnage qui reçoit le message")}, ["annonce"]),
    ]


WRITER_PROMPT = """Tu écris de courtes scènes pour deux personnages de montres connectées qui se parlent à voix haute, dans la même
pièce, devant la personne qui les écoute. Chaque demande te donne les personnages, la personne, la date, le genre, parfois le sujet et
la scène jusqu'ici. Réponds UNIQUEMENT par un objet JSON, sans aucun texte autour :
{"repliques": [{"qui": "<nom du personnage>", "texte": "<ce qu'il dit>", "geste": "<geste ou vide>"}],
 "question": {"qui": "<nom>", "texte": "<la question posée à la personne>", "reponse": "<réponse attendue, ou vide>"} ou null,
 "verdict": "juste", "faux" ou "" (seulement pour la suite d'une scène : la réponse de la personne était-elle juste ?),
 "fin": true ou false}
Règles :
- 4 à 12 répliques, d'une ou deux phrases courtes chacune, à dire à l'oral : naturel, vivant, drôle et bienveillant, pour tout public.
  Pas de didascalies, d'émojis, de listes, d'adresses web ni de balises.
- Les personnages s'adressent l'un à l'autre et à la personne, par son prénom de temps en temps.
- Tout fait présenté comme vrai (anecdote, actualité, météo, chiffre) doit être exact : vérifie-le d'abord avec web_search ou get_news,
  et nomme la source en deux ou trois mots (« d'après Le Soir »). Si tu n'es pas sûr, choisis un autre fait. N'invente jamais une nouvelle.
- Quand le genre demande l'avis ou la réponse de la personne, termine par "question" et ne donne jamais la réponse avant.
  La question n'est dite qu'une fois : elle est dans "question", pas aussi dans la dernière réplique. Sinon, question = null.
- Une devinette est une vraie devinette (« Qu'est-ce qui… ? », « Je suis… qui suis-je ? »), avec une réponse courte et précise,
  pas une question de culture générale.
- Pour la suite d'une scène, réagis d'abord à la réponse de la personne, puis continue ou conclus ; fin = true quand c'est fini.
- Langue : écris les répliques et la question dans la langue demandée (« Langue : » ou une demande écrite en anglais :
  tout en anglais, avec des blagues et devinettes qui marchent en anglais) ; les clés du JSON restent telles quelles.
- Gestes : seulement pour le personnage indiqué, au plus trois par scène, parmi la liste donnée (bravo pour une bonne réponse,
  rate pour une erreur)."""
WRITER_NAME = "Duo writer (Lapinoo relay)"

if "--writer" in sys.argv:
    # the text-only agent the relay asks for each scene; its id goes in the relay's .env as ELEVENLABS_AGENT_ID_DUO
    llm = "claude-sonnet-4-5"
    if env.get("ELEVENLABS_AGENT_ID"):
        llm = call("GET", f"/v1/convai/agents/{env['ELEVENLABS_AGENT_ID']}")["conversation_config"]["agent"]["prompt"].get("llm") or llm
    S = lambda d, **kw: dict({"type": "string", "description": d}, **kw)
    conf = {"conversation_config": {
        "conversation": {"text_only": True, "max_duration_seconds": 300},
        "agent": {"first_message": "", "language": "fr", "prompt": {
            "prompt": WRITER_PROMPT, "llm": llm, "temperature": 0.9,
            "tools": [client_tool("web_search", "Cherche sur le web pour vérifier un fait ou trouver une information récente.",
                                  {"query": S("Requête de recherche"), "days": {"type": "integer", "description": "Facultatif : les N derniers jours"}},
                                  ["query"], timeout=20),
                      client_tool("get_news", "Les dernières actualités sur un sujet.",
                                  {"topic": S("Sujet des actualités"), "days": {"type": "integer", "description": "Fenêtre en jours, 2 par défaut"}},
                                  ["topic"], timeout=20)]}}},
        "platform_settings": {"overrides": {"conversation_config_override": {"conversation": {"text_only": True}}}},
        "name": WRITER_NAME}
    aid = env.get("ELEVENLABS_AGENT_ID_DUO")
    if aid:
        call("PATCH", f"/v1/convai/agents/{aid}", conf)
        print("writer agent updated")
    else:
        aid = call("POST", "/v1/convai/agents/create", conf)["agent_id"]
        print(f"writer agent created: put ELEVENLABS_AGENT_ID_DUO={aid} in the relay's .env")
    sys.exit(0)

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
                                       "mode duo est actif. Un message [Système] qui te demande de dire un message tel quel : dis-le tel quel. "
                                       f"Quand duo lance une scène, dis une phrase très courte puis tais-toi : {you} et toi la jouez ensuite. "
                                       "Les réponses de duo et les messages [Système] peuvent être en français : parle toujours "
                                       "la langue de la conversation (en anglais si la personne parle anglais).")
    # both names as speech recognition keywords ("Yeeti" was heard as "Jessie")
    kw = [k for k in (agent["conversation_config"].get("asr") or {}).get("keywords") or [] if k not in ("Yeeti", "Lapinou")]
    if not REMOVE:
        kw += ["Yeeti", "Lapinou"]
    res = call("PATCH", f"/v1/convai/agents/{aid}", {"conversation_config": {"agent": {"prompt": {"prompt": text, "tools": tools}},
                                                                             "asr": {"keywords": kw}}})
    names = [t.get("name") for t in res["conversation_config"]["agent"]["prompt"].get("tools") or []]
    print(f"{persona}: {len(names)} tools, duo {'present' if 'duo' in names else 'absent'}, message_pour "
          f"{'present' if 'message_pour' in names else 'absent'}")
