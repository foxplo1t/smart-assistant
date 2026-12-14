"""hook.py's grace period without the server: it waits on its own and only says a call is needed when
you stayed away. Offline; uses a temporary state folder. Run: python tests/hook_test.py"""
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import hook  # noqa: E402

fails = 0


def check(name, ok):
    global fails
    print(("ok   " if ok else "FAIL ") + name)
    fails += not ok


settings = {"IDLE_MINUTES_BEFORE_CALL": "0.02", "CALL_ONLY_WHEN_AWAY_FROM_PC": "true"}
hook.env_value = lambda name, default: settings.get(name, default)
hook.healthy = lambda: False
idle = {"s": 999.0}
hook.pc_idle_seconds = lambda: idle["s"]
real_sleep = time.sleep
hook.time.sleep = lambda s: real_sleep(0.05)

with tempfile.TemporaryDirectory() as tmp:
    hook.STATE = Path(tmp)

    t0 = time.time()
    check("away: a call is needed after the grace period", hook.wait_until_needed("s1", t0))
    check("  and not before it", time.time() - t0 >= 1.2)

    t0 = time.time()
    threading.Timer(0.3, lambda: hook.mark_typed("s2", 0)).start()
    check("typed in that session: no call", not hook.wait_until_needed("s2", t0))
    check("  noticed quickly", time.time() - t0 < 1.2)

    hook.mark_typed("s3", 0)
    real_sleep(0.01)
    check("typing before Claude stopped doesn't count", hook.wait_until_needed("s3", time.time()))

    idle["s"] = 0.5
    stop = time.time() + 1.0
    threading.Timer(1.5, lambda: hook.mark_typed("s4", 0)).start()
    check("at the PC the whole time: no call", not hook.wait_until_needed("s4", time.time()))
    check("  (it kept waiting past the grace period)", time.time() > stop)
    idle["s"] = 999.0

    (Path(tmp) / "disabled").write_text("")
    check("calls turned off: no call", not hook.wait_until_needed("s5", time.time()))
    (Path(tmp) / "disabled").unlink()

    hook.healthy = lambda: True
    t0 = time.time()
    check("server already up: still waits the grace period itself",
          hook.wait_until_needed("s6", t0) and time.time() - t0 >= 1.2)

    hook.mark_typed("s7", 120)
    check("typed from another device: remote_at written", (Path(tmp) / "remote_at").exists())
    hook.mark_typed("s7", 1)
    check("typed at the PC: remote_at cleared", not (Path(tmp) / "remote_at").exists())

print(f"{fails} failed")
sys.exit(1 if fails else 0)
