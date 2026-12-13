"""Process manager behind start.sh / stop.sh / test_call.sh.

  python manage.py start [--no-claude] [PROJECT_DIR]   server + tunnel (+ a window running claude)
  python manage.py stop                                stop everything
  python manage.py status                              what's running / waiting / paused
  python manage.py on | off                            enable / disable calls
  python manage.py snooze [MINUTES]                    no calls for a while (0 clears)
  python manage.py test "text to read"                 place a real test call
  python manage.py autostart on|off                    start the call server by itself when the board phones (callme_watch.py)
  python manage.py restart-tunnel                      new cloudflared tunnel (used by the watchdog)
  python manage.py esp ports|flash|provision|status|watch|inbox|muted|mute|unmute|draft|tidy|profile|vault|release
                                                         the email-assistant board (see esp_link.py)
  python manage.py profile build [N]                   write ABOUT_ME.md from your last N sent emails (see profile_build.py)
  python manage.py relay config|upload|check             the Discord relay on the hosting (see relay_link.py)
  python manage.py timetable show|add|list|remove        your class timetable in your Apple calendar (see timetable.py)
"""
import glob
import json
import os
import re
import secrets
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

import config

PY = sys.executable
PIDS = {"server": config.STATE / "server.pid", "tunnel": config.STATE / "tunnel.pid",
        "console": config.CONSOLE_PID_FILE}
DETACHED, NEW_GROUP, NO_WINDOW, NEW_CONSOLE, BREAKAWAY = 0x8, 0x200, 0x08000000, 0x10, 0x01000000


def alive(pid):
    r = subprocess.run(["tasklist", "/FI", f"PID eq {pid}", "/NH"], capture_output=True, text=True)
    return str(pid) in r.stdout


def read_pid(name):
    try:
        return int(PIDS[name].read_text().strip())
    except (FileNotFoundError, ValueError):
        return None


def spawn(args, flags, **kw):
    try:
        return subprocess.Popen(args, creationflags=flags | BREAKAWAY, **kw)
    except OSError:
        return subprocess.Popen(args, creationflags=flags, **kw)


def find_cloudflared():
    exe = shutil.which("cloudflared")
    if exe:
        return exe
    cands = glob.glob(os.path.expandvars(r"%LOCALAPPDATA%\Microsoft\WinGet\Packages\Cloudflare.cloudflared*\cloudflared*.exe"))
    cands += glob.glob(os.path.expandvars(r"%LOCALAPPDATA%\Microsoft\WinGet\Links\cloudflared.exe"))
    cands += [r"C:\Program Files (x86)\cloudflared\cloudflared.exe", r"C:\Program Files\cloudflared\cloudflared.exe"]
    return next((c for c in cands if os.path.exists(c)), None)


def local(path, body=None):
    req = urllib.request.Request(
        f"http://127.0.0.1:{config.PORT}{path}",
        data=None if body is None else json.dumps(body).encode(),
        headers={"Content-Type": "application/json", "X-Local-Token": config.local_token()},
    )
    with urllib.request.urlopen(req, timeout=10) as r:
        return json.loads(r.read() or b"{}")


def wait_http(url, seconds):
    end = time.time() + seconds
    while time.time() < end:
        try:
            with urllib.request.urlopen(url, timeout=5) as r:
                if r.status == 200:
                    return True
        except (urllib.error.URLError, OSError):
            pass
        time.sleep(2)
    return False


TASK = "CallMe board watch"


def autostart(what):
    """A logon task (just you, no admin) that runs callme_watch.py hidden; started right away too."""
    if what == "on":
        pyw = config.BASE / ".venv" / "Scripts" / "pythonw.exe"
        ps = (f"$a = New-ScheduledTaskAction -Execute '{pyw}' -Argument '\"{config.BASE / 'callme_watch.py'}\"' "
              f"-WorkingDirectory '{config.BASE}'; "
              "$t = New-ScheduledTaskTrigger -AtLogOn -User $env:USERNAME; "
              "$s = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries "
              "-ExecutionTimeLimit ([TimeSpan]::Zero) -RestartCount 3 -RestartInterval (New-TimeSpan -Minutes 1); "
              f"Register-ScheduledTask -TaskName '{TASK}' -Action $a -Trigger $t -Settings $s -Force | Out-Null; "
              f"Start-ScheduledTask -TaskName '{TASK}'")
    elif what == "off":
        ps = (f"Stop-ScheduledTask -TaskName '{TASK}' -ErrorAction SilentlyContinue; "
              f"Unregister-ScheduledTask -TaskName '{TASK}' -Confirm:$false")
    else:
        sys.exit("usage: manage.py autostart on|off")
    r = subprocess.run(["powershell", "-NoProfile", "-Command", ps], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"Task Scheduler said: {(r.stderr or r.stdout).strip()}")
    print("Autostart on: the call server starts by itself when the board phones and it isn't running."
          if what == "on" else "Autostart off.")


def start(argv):
    no_claude = "--no-claude" in argv
    rest = [a for a in argv if a not in ("--no-claude", "--quiet")]
    workdir = rest[0] if rest else os.getcwd()
    missing = config.missing_twilio()
    if missing:
        sys.exit(f"Missing in .env: {', '.join(missing)}")
    stop(quiet=True, keep_console=no_claude)

    config.TOKEN_FILE.write_text(secrets.token_hex(24))
    (config.STATE / "port").write_text(str(config.PORT))
    config.PUBLIC_URL_FILE.unlink(missing_ok=True)

    print(f"Starting server on 127.0.0.1:{config.PORT} ...")
    srv_log = open(config.LOGS / "server.log", "ab")
    srv = spawn([PY, "-m", "uvicorn", "server:app", "--host", "127.0.0.1", "--port", str(config.PORT)],
                DETACHED | NEW_GROUP | NO_WINDOW, cwd=config.BASE, env=config.clean_env(), stdout=srv_log, stderr=srv_log,
                stdin=subprocess.DEVNULL)
    PIDS["server"].write_text(str(srv.pid))
    if not wait_http(f"http://127.0.0.1:{config.PORT}/health", 30):
        sys.exit("Server did not start; see logs/server.log")

    start_tunnel()

    if not no_claude:
        env = config.clean_env()
        spawn([PY, str(config.BASE / "launcher.py"), workdir], NEW_CONSOLE, env=env, cwd=workdir)
        for _ in range(20):
            if config.CONSOLE_PID_FILE.exists():
                break
            time.sleep(0.5)
        print(f"Opened a new window running claude in {workdir}")
    (config.STATE / "starting").unlink(missing_ok=True)
    print(f"Ready. Calls after {config.IDLE_MINUTES:g} min away. Log: calls.log. Stop with ./stop.sh")


def start_tunnel():
    cf = find_cloudflared()
    if not cf:
        sys.exit("cloudflared not found. Install: winget install Cloudflare.cloudflared")
    print("Starting cloudflared quick tunnel ...")
    tlog_path = config.LOGS / "tunnel.log"
    tlog = open(tlog_path, "wb")
    tun = spawn([cf, "tunnel", "--no-autoupdate", "--url", f"http://127.0.0.1:{config.PORT}"],
                DETACHED | NEW_GROUP | NO_WINDOW, stdout=tlog, stderr=tlog, stdin=subprocess.DEVNULL)
    PIDS["tunnel"].write_text(str(tun.pid))
    url, end = None, time.time() + 60
    while time.time() < end and not url:
        m = re.search(r"https://[a-z0-9-]+\.trycloudflare\.com", tlog_path.read_text(errors="ignore"))
        url = m.group(0) if m else None
        time.sleep(1)
    if not url:
        sys.exit("Could not read tunnel URL; see logs/tunnel.log")
    config.PUBLIC_URL_FILE.write_text(url)
    print(f"Tunnel: {url}  (waiting for it to go live ...)")
    if not wait_http(url + "/health", 120):
        print("Warning: tunnel not reachable yet; calls may fail for a minute.")
    return url


def restart_tunnel():
    pid = read_pid("tunnel")
    if pid and alive(pid):
        kill(pid)
    start_tunnel()


def kill(pid):
    subprocess.run(["taskkill", "/PID", str(pid), "/T", "/F"], capture_output=True)


def stop(quiet=False, keep_console=False):
    for name in ("server", "tunnel") + (() if keep_console else ("console",)):
        pid = read_pid(name)
        if pid and alive(pid):
            kill(pid)
            if not quiet:
                print(f"Stopped {name} (pid {pid})")
        PIDS[name].unlink(missing_ok=True)
    config.PUBLIC_URL_FILE.unlink(missing_ok=True)


def status():
    print(f"calls    {'OFF' if config.DISABLED_FILE.exists() else 'ON'} (after {config.IDLE_MINUTES:g} min"
          f"{' + away from PC' if config.AWAY_CHECK else ''})")
    for name in PIDS:
        pid = read_pid(name)
        print(f"{name:8} {'running' if pid and alive(pid) else 'stopped'}" + (f" (pid {pid})" if pid else ""))
    print(f"tunnel   {config.public_url() or '-'}")
    try:
        s = local("/internal/status")
        if s.get("paused"):  # the server's view: it knows when you were last up (quiet hours end early)
            print(f"paused   {s['paused']}")
        for w in s["waiting"]:
            print(f"waiting  {w['where']} (Claude finished {w['since_min']} min ago)")
        if s["call"]:
            print(f"on call  {s['call']['items']} item(s), answered={s['call']['answered']}")
        print(f"calls    {s['calls_last_hour']} in the last hour (max {config.MAX_CALLS_PER_HOUR})")
    except Exception:
        if config.calls_paused():
            print(f"paused   {config.calls_paused()}")


def test(text):
    if not (read_pid("server") and alive(read_pid("server")) and config.public_url()):
        sys.exit("Server/tunnel not running. Start with ./start.sh (or ./start.sh --no-claude).")
    jid = local("/internal/test", {"text": text})["id"]
    print(f"Calling {config.mask(config.MY_PHONE_NUMBER)} ... (job {jid})")
    end = time.time() + 15 * 60
    last = None
    while time.time() < end:
        s = local(f"/internal/job/{jid}")
        if s != last:
            print(f"  status={s['status']} answered={s['answered']} outcome={s['outcome']}")
            last = s
        if s.get("finished"):
            ok = bool(s.get("answered")) and str(s.get("outcome", "")).startswith("test answer")
            print("TEST PASSED" if ok else "TEST DID NOT COMPLETE - see calls.log")
            sys.exit(0 if ok else 1)
        time.sleep(2)
    sys.exit("Timed out waiting for the call")


if __name__ == "__main__":
    cmd, args = (sys.argv[1] if len(sys.argv) > 1 else ""), sys.argv[2:]
    if cmd == "start":
        start(args)
    elif cmd == "stop":
        stop()
    elif cmd == "status":
        status()
    elif cmd == "on":
        config.DISABLED_FILE.unlink(missing_ok=True)
        print("Call-me is ON")
    elif cmd == "off":
        config.DISABLED_FILE.write_text("off")
        print("Call-me is OFF (no calls until you turn it on)")
    elif cmd == "autostart":
        autostart(args[0] if args else "")
    elif cmd == "restart-tunnel":
        restart_tunnel()
    elif cmd == "snooze":
        mins = float(args[0]) if args else 60
        if mins <= 0:
            config.SNOOZE_FILE.unlink(missing_ok=True)
            print("Snooze cleared")
        else:
            config.SNOOZE_FILE.write_text(str(time.time() + mins * 60))
            print(f"No calls for the next {mins:g} minutes")
    elif cmd == "test":
        test(" ".join(args) or "This is a test, say anything.")
    elif cmd == "profile":
        import profile_build
        profile_build.main(args)
    elif cmd == "esp":
        import esp_link
        esp_link.main(args)
    elif cmd == "relay":
        import relay_link
        relay_link.main(args)
    elif cmd == "timetable":
        import timetable
        timetable.main(args)
    else:
        print(__doc__)
