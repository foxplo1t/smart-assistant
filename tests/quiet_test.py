"""Quiet hours: 23-08, with the morning part ending early once you're up (config.in_quiet_hours)."""
import sys
from datetime import datetime
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import config  # noqa: E402

results = []


def check(name, cond):
    results.append((name, bool(cond)))
    print(("PASS " if cond else "FAIL ") + name)


def at(h, mi=0):
    return datetime(2026, 12, 19, h, mi)


def quiet(now, active=None, hours="23-08"):
    return config.in_quiet_hours(now, active.timestamp() if active else 0.0, hours)


check("23:30 is quiet", quiet(at(23, 30)))
check("02:00 is quiet", quiet(at(2)))
check("06:39 is quiet when you haven't been up", quiet(at(6, 39)))
check("08:00 is not quiet", not quiet(at(8)))
check("12:00 is not quiet", not quiet(at(12)))
check("up at 06:25: 06:39 is not quiet", not quiet(at(6, 39), at(6, 25)))
check("active at 02:00 (before 04:00) doesn't count", quiet(at(6, 39), at(2)))
check("active yesterday evening doesn't count", quiet(at(6, 39), datetime(2026, 12, 18, 22, 0)))
check("activity never ends the night part: 23:30", quiet(at(23, 30), at(23, 20)))
check("activity never ends the night part: 03:00", quiet(at(3), at(2, 59)))
check("no quiet hours set: never quiet", not quiet(at(3), hours=""))
check("a daytime window: 13-15", quiet(at(14), hours="13-15") and not quiet(at(15), hours="13-15"))

failed = [n for n, ok in results if not ok]
print(f"\n{len(results) - len(failed)}/{len(results)} passed")
sys.exit(1 if failed else 0)
