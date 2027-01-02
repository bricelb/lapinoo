#!/usr/bin/env python3
"""Give both characters' ElevenLabs agents the timer / stopwatch tools (set_timer with its on-screen countdown,
chrono), changing nothing else: every other tool and the prompt stay as they are. Run inside the relay container:
    docker exec -i claude-avatar-relay python - < chrono_tools.py
Reads ELEVENLABS_API_KEY, ELEVENLABS_AGENT_ID and ELEVENLABS_AGENT_ID_YEETI (if set); never prints them.
Keeps a copy of each agent in data/ first, and prints the tool names before and after.
(agent_tools.py defines the same two tools for a fresh Lapinou agent.)
"""
import json, os, sys, time, urllib.request, urllib.error

KEY = os.environ["ELEVENLABS_API_KEY"]
API = "https://api.elevenlabs.io/v1/convai/agents/"
S = lambda d, **kw: dict({"type": "string", "description": d}, **kw)


def client_tool(name, desc, props=None, required=None, timeout=10):
    return {"type": "client", "name": name, "description": desc, "expects_response": True, "response_timeout_secs": timeout,
            "parameters": {"type": "object", "properties": props or {}, "required": required or []}}


NEW = [
    client_tool("set_timer", "Lance un minuteur : son décompte s'affiche en grand sur la montre (boutons start, pause, stop, reset) "
                "et elle sonne à la fin, même sans Wi-Fi. Pour « crée / lance / fais / prépare / règle / mets un minuteur de "
                "(x heures,) x minutes (et x secondes) », « set a timer for 5 minutes »... Convertis la durée en secondes. "
                "Après l'appel, dis une phrase très courte : la montre affiche le minuteur.",
                {"duration_seconds": {"type": "integer", "description": "Durée en secondes"},
                 "label": S("Courte étiquette facultative, ex. « pâtes »")}, ["duration_seconds"]),
    client_tool("chrono", "Le chronomètre de la montre (ou le minuteur affiché) : l'affiche en grand, avec les boutons start, pause, "
                "stop, reset, et peut appuyer sur l'un d'eux. Pour « active / lance / affiche un chrono / chronomètre », « start a "
                "stopwatch », « mets le chrono en pause », « arrête le chrono », « remets le chrono à zéro », « affiche le minuteur »... "
                "« lance / démarre un chrono », « start a stopwatch » : action lancer (repart de zéro) ; « reprends le chrono », « resume » : "
                "action start ; « affiche / active / montre le chrono » : action afficher. Il tourne sur la montre, "
                "même sans Wi-Fi. Après l'appel, dis une phrase très courte : la montre affiche le chrono.",
                {"quoi": S("chrono (par défaut) ou minuteur", enum=["chrono", "minuteur"]),
                 "action": S("afficher (par défaut), lancer (repart de zéro et démarre), start (démarre ou reprend après une "
                             "pause), pause, stop (arrête, le temps reste affiché), reset (remet à zéro, ou à la durée de départ du minuteur)",
                             enum=["afficher", "lancer", "start", "pause", "stop", "reset"])}),
]


def call(method, aid, body=None):
    req = urllib.request.Request(API + aid, method=method, data=json.dumps(body).encode() if body is not None else None,
                                 headers={"xi-api-key": KEY, "Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        sys.exit(f"{method} -> HTTP {e.code}: {e.read().decode()[:600]}")


data = next((d for d in ("/app/data", "data") if os.path.isdir(d)), ".")
remove = "--remove" in sys.argv
for who, var in (("lapinou", "ELEVENLABS_AGENT_ID"), ("yeeti", "ELEVENLABS_AGENT_ID_YEETI")):
    aid = os.environ.get(var)
    if not aid:
        print(f"{who}: no agent configured, skipped")
        continue
    agent = call("GET", aid)
    json.dump(agent, open(os.path.join(data, f"agent_backup_{time.strftime('%Y%m%d_%H%M%S')}_chrono_{who}.json"), "w"), ensure_ascii=False)
    tools = agent["conversation_config"]["agent"]["prompt"].get("tools") or []
    before = [t.get("name") for t in tools]
    new = [] if remove else [json.loads(json.dumps(t, ensure_ascii=False).replace("Lapinou", "Yeeti" if who == "yeeti" else "Lapinou")) for t in NEW]
    names = {t["name"] for t in NEW}
    # set_timer keeps its place; chrono goes right after it
    out = []
    for t in tools:
        if t.get("name") == "set_timer" and new:
            out += new
        elif t.get("name") not in names:
            out.append(t)
    if new and "set_timer" not in before:
        out += new
    for t in out:
        t.pop("id", None) if t.get("name") in names else None
    res = call("PATCH", aid, {"conversation_config": {"agent": {"prompt": {"tools": out}}}})
    after = [t.get("name") for t in res["conversation_config"]["agent"]["prompt"].get("tools") or []]
    lost = [n for n in before if n not in after and n not in names]
    print(f"{who}: {len(before)} tools before, {len(after)} after; added {sorted(set(after) - set(before))}; lost {lost}")
    print(f"{who} after: {after}")
    if lost:
        sys.exit(f"{who}: tools lost, restore from the backup in {data}")
