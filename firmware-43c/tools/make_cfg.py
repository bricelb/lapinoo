#!/usr/bin/env python3
"""Build the watch's NVS config image from local key files. Never prints a secret value.

Reads   ../relay/.env (or RELAY_ENV)       CF_ACCESS_CLIENT_ID, CF_ACCESS_CLIENT_SECRET, DEVICE_TOKEN
        secrets/wifi.env                     WIFI_SSID, WIFI_PASSWORD, optional RELAY_URL
Writes  secrets/nvs_cfg.bin                  flash at 0x9000 (size 0x6000)
"""
import csv, os, subprocess, sys

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RELAY_ENV = os.environ.get("RELAY_ENV", os.path.join(HERE, "..", "relay", ".env"))
WIFI_ENV = os.path.join(HERE, "secrets", "wifi.env")
OUT_CSV = os.path.join(HERE, "secrets", "nvs_cfg.csv")
OUT_BIN = os.path.join(HERE, "secrets", "nvs_cfg.bin")


def load(path):
    d = {}
    if not os.path.exists(path):
        return d
    for line in open(path, encoding="utf-8"):
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        v = v.strip()
        if len(v) >= 2 and v[0] == v[-1] and v[0] in "\"'":
            v = v[1:-1]
        d[k.strip()] = v
    return d


relay, wifi = load(RELAY_ENV), load(WIFI_ENV)
cfg = {
    "wifi_ssid": wifi.get("WIFI_SSID", ""),
    "wifi_pass": wifi.get("WIFI_PASSWORD", ""),
    "wifi_ssid2": wifi.get("WIFI_SSID_2", ""),
    "wifi_pass2": wifi.get("WIFI_PASSWORD_2", ""),
    "relay_url": os.environ.get("RELAY_URL") or wifi.get("RELAY_URL", ""),
    "cf_id": relay.get("CF_ACCESS_CLIENT_ID", ""),
    "cf_secret": relay.get("CF_ACCESS_CLIENT_SECRET", ""),
    "dev_token": relay.get("DEVICE_TOKEN", ""),
}
for k, v in cfg.items():
    print(f"  {k:11s} {'set (' + str(len(v)) + ' chars)' if v else 'MISSING'}" + (f"  {v}" if k == "relay_url" else ""))
missing = [k for k in ("wifi_ssid", "relay_url", "dev_token") if not cfg[k]]
if missing:
    sys.exit(f"missing: {', '.join(missing)}")
with open(OUT_CSV, "w", newline="") as f:
    w = csv.writer(f)
    w.writerow(["key", "type", "encoding", "value"])
    w.writerow(["cfg", "namespace", "", ""])
    for k, v in cfg.items():
        if v:
            w.writerow([k, "data", "string", v])
os.chmod(OUT_CSV, 0o600)
gen = os.path.join(os.environ["IDF_PATH"], "components", "nvs_flash", "nvs_partition_generator", "nvs_partition_gen.py")
subprocess.run([sys.executable, gen, "generate", OUT_CSV, OUT_BIN, "0x6000"], check=True, stdout=subprocess.DEVNULL)
os.remove(OUT_CSV)
os.chmod(OUT_BIN, 0o600)
print("wrote", OUT_BIN, "-> flash at 0x9000")
