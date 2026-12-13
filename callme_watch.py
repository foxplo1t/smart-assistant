"""Starts the call server when the board wants to phone you and the server isn't running.

Runs hidden from logon (`manage.py autostart on` registers it with Task Scheduler). While the
server is up it does nothing: the server collects the board's alerts from the relay itself. While
it's down, this asks the relay every 20 s. Asking takes the alerts off the relay, so when there
are some they're handed to the server in state/pending_alerts.json, and the server phones about
them as soon as it's up (server.alert_poller).
"""
import json
import socket
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

import config
import relay_link

BASE = Path(__file__).resolve().parent
PENDING = config.STATE / "pending_alerts.json"
LOG = config.LOGS / "watch.log"
EVERY_S = 20


def log(msg):
    with open(LOG, "a", encoding="utf-8") as f:
        f.write(time.strftime("%Y-%m-%d %H:%M:%S ") + msg + "\n")


def server_up():
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{config.PORT}/health", timeout=3) as r:
            return r.status == 200
    except OSError:
        return False


def waiting_alerts(secret, url):
    status, j = relay_link.post(url, "pc", secret, {"probe": True}, 20)
    if status != 200 or not isinstance(j, dict):
        raise RuntimeError(f"HTTP {status}")
    return [a for a in j.get("alerts") or [] if str(a.get("text") or "").strip()]


def start_server(alerts):
    old = []
    try:
        old = json.loads(PENDING.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        pass
    PENDING.write_text(json.dumps(old + alerts), encoding="utf-8")
    log(f"{len(alerts)} alert(s) from the board while the call server was off: starting it")
    py = BASE / ".venv" / "Scripts" / "python.exe"
    r = subprocess.run([str(py if py.exists() else sys.executable), str(BASE / "manage.py"), "start", "--no-claude"],
                       cwd=BASE, capture_output=True, text=True, timeout=180,
                       creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    log((r.stdout.strip().splitlines() or ["(no output)"])[-1] if r.returncode == 0
        else f"start failed ({r.returncode}): {(r.stderr or r.stdout).strip()[-300:]}")


def main():
    try:  # one copy only
        lock = socket.socket()
        lock.bind(("127.0.0.1", config.PORT + 2))
    except OSError:
        return
    secret = relay_link.board_secret()
    if not secret or not config.ALERT_CALLS:
        log("not watching: no RELAY_BOARD_SECRET, or ALERT_CALLS=false")
        return
    url = config.env("RELAY_URL") or relay_link.DEFAULT_URL
    log("watching for the board's alerts while the call server is off")
    last_error = 0.0
    while True:
        try:
            if not server_up():
                alerts = waiting_alerts(secret, url)
                if alerts:
                    start_server(alerts)
        except Exception as e:
            if time.time() - last_error > 3600:
                log(f"can't check the relay ({e}); retrying")
                last_error = time.time()
        time.sleep(EVERY_S)


if __name__ == "__main__":
    main()
