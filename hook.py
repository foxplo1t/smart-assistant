"""Claude Code hook entry point. Works in the desktop app and the CLI.

  SessionStart      -> nothing (the server only runs while a call may be needed)
  UserPromptSubmit  -> note that you typed (cancels any pending call for this session)
  Stop              -> (asyncRewake) wait in the background for the grace period without the server; if you
                       stay away and Claude's last message asks you something, start the server + tunnel and
                       let it phone you. Your spoken answer is
                       returned here and we exit 2, which wakes Claude with it. The server shuts itself down
                       once nothing needs it (SERVER_IDLE_EXIT_MINUTES).
  PermissionRequest -> only if you've been away from the PC (no keyboard/mouse) for the grace period:
                       phone you and return allow/deny. Otherwise exit silently -> normal dialog.

Stdlib only. Does nothing when disabled (/callme off), or inside the summariser's own `claude -p`.
"""
import ctypes
import json
import os
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

BASE = Path(__file__).resolve().parent
STATE = BASE / "state"
PY = BASE / ".venv" / "Scripts" / "python.exe"
AUTOMATIC_PROMPTS = ("<task-notification", "[SYSTEM NOTIFICATION", "<system-reminder", "<side-sessions-event",
                     "<ci-monitor-event", "<scheduled-task", "<agent-message")


def log(msg):
    try:
        (BASE / "logs").mkdir(exist_ok=True)
        with open(BASE / "logs" / "hook.log", "a", encoding="utf-8") as f:
            f.write(time.strftime("%Y-%m-%d %H:%M:%S ") + msg + "\n")
    except OSError:
        pass


def env_value(name, default):
    try:
        for line in (BASE / ".env").read_text(encoding="utf-8").splitlines():
            if line.strip().startswith(name + "="):
                return line.split("=", 1)[1].strip() or default
    except OSError:
        pass
    return default


def port():
    return env_value("PORT", "8765")


def token():
    try:
        return (STATE / "local_token").read_text().strip()
    except OSError:
        return ""


def healthy():
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{port()}/health", timeout=2) as r:
            return r.status == 200 and (STATE / "public_url").exists()
    except (urllib.error.URLError, OSError):
        return False


def ensure_server(wait):
    """Start server + tunnel in the background if they're not running."""
    if healthy():
        return True
    lock = STATE / "starting"
    if not (lock.exists() and time.time() - lock.stat().st_mtime < 150):
        STATE.mkdir(exist_ok=True)
        lock.write_text(str(time.time()))
        logf = open(BASE / "logs" / "autostart.log", "ab")
        subprocess.Popen([str(PY), str(BASE / "manage.py"), "start", "--no-claude", "--quiet"],
                         cwd=BASE, stdout=logf, stderr=logf, stdin=subprocess.DEVNULL,
                         creationflags=0x00000008 | 0x00000200 | 0x08000000)
        log("autostart: launching server + tunnel")
    end = time.time() + wait
    while time.time() < end:
        if healthy():
            return True
        time.sleep(2)
    return healthy()


def mark_typed(sid, idle):
    """Kept on disk so a Stop hook can see you typed without the server running."""
    try:
        (STATE / "typed").mkdir(parents=True, exist_ok=True)
        (STATE / "typed" / sid).write_text(str(time.time()))
        if idle >= 30:  # from another device: the server reads this when it starts
            (STATE / "remote_at").write_text(str(time.time()))
        else:
            (STATE / "remote_at").unlink(missing_ok=True)
    except OSError:
        pass


def typed_since(sid, t0):
    try:
        return float((STATE / "typed" / sid).read_text()) > t0
    except (OSError, ValueError):
        return False


def wait_until_needed(sid, t0):
    """The grace period, without the server: True once you've been away long enough for a call; False if
    you typed, calls were turned off, or the Stop hook would time out first. Even with the server up this
    waits here, so a session you're working in doesn't keep the server busy (it exits when idle)."""
    idle_needed = float(env_value("IDLE_MINUTES_BEFORE_CALL", "5")) * 60
    away_check = env_value("CALL_ONLY_WHEN_AWAY_FROM_PC", "true").lower() not in ("false", "0", "no")
    while time.time() < t0 + 50 * 60:
        if typed_since(sid, t0) or (STATE / "disabled").exists():
            return False
        if time.time() - t0 >= idle_needed and (not away_check or pc_idle_seconds() >= idle_needed):
            return True
        time.sleep(10)
    return False


def spoken_question(data):
    """The call's question from Claude's last message, worked out before starting the server: "" when it
    asks nothing of you (no call), None if that couldn't be done (the server works it out instead)."""
    try:
        r = subprocess.run([str(PY), str(BASE / "speech.py")], cwd=BASE, capture_output=True, timeout=150,
                           input=json.dumps({"text": data.get("last_assistant_message") or "",
                                             "transcript_path": data.get("transcript_path")}).encode("utf-8"),
                           creationflags=0x08000000)
        return json.loads(r.stdout.decode("utf-8").strip().splitlines()[-1])["question"]
    except Exception as e:
        log(f"question: {e}")
        return None


def post(path, data, timeout):
    req = urllib.request.Request(
        f"http://127.0.0.1:{port()}{path}", data=json.dumps(data).encode(),
        headers={"Content-Type": "application/json", "X-Local-Token": token()})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.loads(r.read() or b"{}")


class LASTINPUTINFO(ctypes.Structure):
    _fields_ = [("cbSize", ctypes.c_uint), ("dwTime", ctypes.c_uint)]


def pc_idle_seconds():
    lii = LASTINPUTINFO(ctypes.sizeof(LASTINPUTINFO), 0)
    if not ctypes.windll.user32.GetLastInputInfo(ctypes.byref(lii)):
        return 0
    return ((ctypes.windll.kernel32.GetTickCount() - lii.dwTime) & 0xFFFFFFFF) / 1000.0


def main():
    if os.environ.get("CALLME_DISABLE") == "1" or (STATE / "disabled").exists():
        return 0
    try:
        data = json.loads(sys.stdin.buffer.read().decode("utf-8") or "{}")
    except ValueError:
        return 0
    event = data.get("hook_event_name")
    sid = data.get("session_id", "")[:8]

    if event == "SessionStart":
        return 0

    if event == "UserPromptSubmit":
        prompt = (data.pop("prompt", None) or "").lstrip()
        # Automatic messages (background-task notifications, session events) also arrive as
        # prompts. They aren't you typing, so they must not cancel a pending call.
        if prompt.startswith(AUTOMATIC_PROMPTS):
            return 0
        # If nobody touched this PC's keyboard/mouse, the prompt came from another device
        # (e.g. the Claude app on your phone). The server then holds calls while you're there.
        data["pc_idle_seconds"] = pc_idle_seconds()
        mark_typed(data.get("session_id", ""), data["pc_idle_seconds"])
        if healthy():
            try:
                post("/internal/typed", data, 3)
            except Exception:
                pass
        return 0

    if event == "Stop":
        # Note: stop_hook_active is true after we woke Claude with a phone answer. We still arm a
        # call then, so a back-and-forth by phone keeps working; every call needs you to actually
        # answer, and the server caps calls per hour, so this can't loop on its own.
        t0 = time.time()
        if not wait_until_needed(data.get("session_id", ""), t0):
            log(f"Stop {sid}: no call needed")
            return 0
        data["started_at"] = t0
        question = spoken_question(data)
        if question == "":
            log(f"Stop {sid}: nothing to ask, no call")
            return 0
        if question:
            data["question"] = question
        if not ensure_server(wait=120):
            log(f"Stop {sid}: server not available")
            return 0
        try:
            res = post("/internal/stop", data, timeout=3500)  # blocks until answered or cancelled
        except Exception as e:
            log(f"Stop {sid}: {e}")
            return 0
        answer = (res or {}).get("answer")
        log(f"Stop {sid}: {'answer received' if answer else res.get('reason', 'no call')}")
        if answer:
            sys.stderr.write(
                "The user was away and answered your last message by PHONE (speech-to-text, so allow "
                f"for small transcription errors). Their reply:\n\n{answer}\n\n"
                "Treat this exactly as if the user had typed it, and continue.")
            return 2  # asyncRewake: wakes Claude with stderr
        return 0

    if event == "PermissionRequest":
        idle_needed = float(env_value("IDLE_MINUTES_BEFORE_CALL", "5")) * 60
        if pc_idle_seconds() < idle_needed or not ensure_server(wait=60):
            return 0  # you're at the PC: show the normal permission dialog
        is_question = data.get("tool_name") == "AskUserQuestion"
        try:
            res = post("/internal/ask" if is_question else "/internal/permission", data, timeout=1700)
        except Exception as e:
            log(f"PermissionRequest {sid}: {e}")
            return 0
        choice = (res or {}).get("decision")
        log(f"PermissionRequest {sid} {data.get('tool_name')}: {choice or res.get('reason', 'no decision')}")
        if choice in ("allow", "deny"):
            decision = {"behavior": choice}
            if choice == "allow" and res.get("updatedInput"):
                decision["updatedInput"] = res["updatedInput"]  # AskUserQuestion answers
            if choice == "deny":
                decision["message"] = "The user denied this by phone."
            print(json.dumps({"hookSpecificOutput": {"hookEventName": "PermissionRequest",
                                                     "decision": decision}}))
        return 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
