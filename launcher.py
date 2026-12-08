"""Runs inside the console window opened by start.sh and runs `claude` in the chosen folder."""
import ctypes
import os
import shutil
import subprocess
import sys
from pathlib import Path

BASE = Path(__file__).resolve().parent
PID_FILE = BASE / "state" / "console.pid"


def main():
    workdir = sys.argv[1] if len(sys.argv) > 1 else os.getcwd()
    ctypes.windll.kernel32.SetConsoleTitleW(f"Claude (call-me) - {Path(workdir).name}")
    PID_FILE.write_text(str(os.getpid()))
    exe = shutil.which("claude") or shutil.which("claude.cmd")
    if not exe:
        print("Could not find the `claude` command. Install it with: npm install -g @anthropic-ai/claude-code")
        input("Press Enter to close.")
        return
    for k in [k for k in os.environ if k.startswith(("CLAUDE_", "CLAUDECODE")) or k == "ANTHROPIC_BASE_URL"]:
        del os.environ[k]  # never inherit a parent Claude session (it disables transcripts)
    try:
        subprocess.call([exe, *sys.argv[2:]], cwd=workdir)
    finally:
        if PID_FILE.exists() and PID_FILE.read_text().strip() == str(os.getpid()):
            PID_FILE.unlink()


if __name__ == "__main__":
    main()
