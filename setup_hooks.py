"""Back up ~/.claude/settings.json and merge in the call-me hooks (idempotent)."""
import json
import shutil
import time
from pathlib import Path

BASE = Path(__file__).resolve().parent
SETTINGS = Path.home() / ".claude" / "settings.json"
PY = (BASE / ".venv" / "Scripts" / "python.exe").as_posix()
CMD = f'"{PY}" "{(BASE / "hook.py").as_posix()}"'


def entry(timeout, matcher=None, **extra):
    e = {"hooks": [{"type": "command", "command": CMD, "timeout": timeout, **extra}]}
    if matcher:
        e = {"matcher": matcher, **e}
    return e


WANTED = {
    "SessionStart": [entry(15)],
    "UserPromptSubmit": [entry(10)],
    # Runs in the background; exit 2 wakes Claude with your phoned-in answer.
    "Stop": [entry(3600, asyncRewake=True)],
    # Only acts when you're away from the PC; otherwise returns at once and the dialog shows.
    "PermissionRequest": [entry(1800)],
}


def ours(group):
    return any("hook.py" in h.get("command", "") and BASE.as_posix() in h.get("command", "")
               for h in group.get("hooks", []))


def main():
    data = json.loads(SETTINGS.read_text(encoding="utf-8")) if SETTINGS.exists() else {}
    if SETTINGS.exists():
        backup = SETTINGS.with_name(f"settings.json.bak-{time.strftime('%Y%m%d-%H%M%S')}")
        shutil.copy2(SETTINGS, backup)
        print(f"Backed up to {backup}")
    hooks = data.setdefault("hooks", {})
    for event in list(hooks):  # drop all our old entries (incl. the old Notification ones)
        hooks[event] = [g for g in hooks[event] if not ours(g)]
        if not hooks[event]:
            del hooks[event]
    for event, new in WANTED.items():
        hooks[event] = hooks.get(event, []) + new
    SETTINGS.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    print(f"Hooks written to {SETTINGS}")


if __name__ == "__main__":
    main()
