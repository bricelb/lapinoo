#!/usr/bin/env python3
"""Give Yeeti's agent the watch-mode tools (mode_montre, fuseau) and the timer / stopwatch ones (set_timer, chrono),
copied from Lapinou's agent.
Run agent_tools.py first (it defines them on Lapinou's agent), then this, inside the relay container:
    docker exec -i claude-avatar-relay python - < yeeti_watch_tools.py
Reads ELEVENLABS_API_KEY, ELEVENLABS_AGENT_ID and ELEVENLABS_AGENT_ID_YEETI from the environment; never prints them.
Keeps a copy of Yeeti's agent in data/ before changing it. Its other tools (duo, message_pour...) are kept.
"""
import json, os, sys, time, urllib.request, urllib.error

KEY = os.environ["ELEVENLABS_API_KEY"]
LAP, YEETI = os.environ["ELEVENLABS_AGENT_ID"], os.environ["ELEVENLABS_AGENT_ID_YEETI"]
API = "https://api.elevenlabs.io/v1/convai/agents/"
NAMES = ("mode_montre", "fuseau", "set_timer", "chrono")


def call(method, aid, body=None):
    req = urllib.request.Request(API + aid, method=method, data=json.dumps(body).encode() if body is not None else None,
                                 headers={"xi-api-key": KEY, "Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        sys.exit(f"{method} -> HTTP {e.code}: {e.read().decode()[:600]}")


src = {t["name"]: t for t in call("GET", LAP)["conversation_config"]["agent"]["prompt"].get("tools", []) if t.get("name") in NAMES}
missing = [n for n in NAMES if n not in src]
if missing:
    sys.exit(f"Lapinou's agent has no {missing}: run agent_tools.py first")
agent = call("GET", YEETI)
data = next((d for d in ("/app/data", "data") if os.path.isdir(d)), ".")
json.dump(agent, open(os.path.join(data, f"agent_backup_{time.strftime('%Y%m%d_%H%M%S')}_yeeti.json"), "w"), ensure_ascii=False)
tools = [t for t in agent["conversation_config"]["agent"]["prompt"].get("tools", []) if t.get("name") not in NAMES]
new = []
for n in NAMES:
    t = json.loads(json.dumps(src[n], ensure_ascii=False).replace("Lapinou", "Yeeti"))
    t.pop("id", None)
    new.append(t)
names = [t.get("name") for t in tools]
i = names.index("langue") if "langue" in names else len(tools)
res = call("PATCH", YEETI, {"conversation_config": {"agent": {"prompt": {"tools": tools[:i] + new + tools[i:]}}}})
print("yeeti tools:", [t.get("name") for t in res["conversation_config"]["agent"]["prompt"].get("tools", [])])
