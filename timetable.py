"""Put your class timetable in your Apple (iCloud) calendar.

  python manage.py timetable show [FILE]     what would be added (nothing is sent)
  python manage.py timetable add [FILE]      write it to its own calendar ("Σχολή"), made if missing;
                                             running it again updates the same events
  python manage.py timetable list [FILE]     what that calendar holds now
  python manage.py timetable remove [FILE]   delete the events this tool added (only those; the
                                             calendar itself and anything you added by hand stay)

FILE defaults to timetable_2026_winter.json (your own, kept out of git), or to
timetable.example.json when that's missing: the weekly classes (day 0 = Monday), the weeks
without classes, and the term dates (all-day). Uses ICLOUD_EMAIL and ICLOUD_APP_PASSWORD
from .env (the same app-specific password the board uses), over CalDAV. Passwords are
never printed. The board reads the new calendar on its next calendar check.
"""
import base64
import datetime as dt
import hashlib
import json
import sys
import urllib.error
import urllib.request
import uuid
import xml.etree.ElementTree as ET
from pathlib import Path

import config

ROOT = Path(__file__).resolve().parent
DEFAULT_FILE = ROOT / "timetable_2026_winter.json"
if not DEFAULT_FILE.exists():
    DEFAULT_FILE = ROOT / "timetable.example.json"
ICLOUD = "https://caldav.icloud.com"
NS = {"d": "DAV:", "c": "urn:ietf:params:xml:ns:caldav", "a": "http://apple.com/ns/ical/"}
DAYS = ["Δευτέρα", "Τρίτη", "Τετάρτη", "Πέμπτη", "Παρασκευή", "Σάββατο", "Κυριακή"]
ATHENS = """BEGIN:VTIMEZONE
TZID:Europe/Athens
BEGIN:STANDARD
DTSTART:19701025T040000
RRULE:FREQ=YEARLY;BYMONTH=10;BYDAY=-1SU
TZOFFSETFROM:+0300
TZOFFSETTO:+0200
TZNAME:EET
END:STANDARD
BEGIN:DAYLIGHT
DTSTART:19700329T030000
RRULE:FREQ=YEARLY;BYMONTH=3;BYDAY=-1SU
TZOFFSETFROM:+0200
TZOFFSETTO:+0300
TZNAME:EEST
END:DAYLIGHT
END:VTIMEZONE"""


def out(*a):
    print(*a, flush=True)


# ---- the events ---------------------------------------------------------------------------

def day(s):
    return dt.date.fromisoformat(s)


def athens_offset(d):
    """Hours east of UTC in Greece on date d (EU summer time: last Sunday of March to last of October)."""
    def last_sunday(y, m):
        x = dt.date(y, m + 1, 1) - dt.timedelta(days=1) if m < 12 else dt.date(y, 12, 31)
        return x - dt.timedelta(days=(x.weekday() + 1) % 7)
    return 3 if last_sunday(d.year, 3) <= d < last_sunday(d.year, 10) else 2


def text(s):
    return s.replace("\\", "\\\\").replace(";", "\\;").replace(",", "\\,").replace("\n", "\\n")


def fold(line):
    """Lines of at most 75 bytes, never splitting a UTF-8 character (RFC 5545 3.1)."""
    raw, parts, cur = line, [], ""
    for ch in raw:
        if len((cur + ch).encode("utf-8")) > (75 if not parts else 74):
            parts.append(cur)
            cur = ""
        cur += ch
    parts.append(cur)
    return "\r\n ".join(parts)


def stamp():
    return dt.datetime.now(dt.timezone.utc).strftime("%Y%m%dT%H%M%SZ")


def uid_for(prefix, kind, *keys):
    return f"{prefix}-{kind}-{hashlib.sha1('|'.join(keys).encode()).hexdigest()[:12]}@mail-board"


def no_class(d, gaps):
    return any(day(a) <= d <= day(b) for a, b in gaps)


def build(data):
    """[(uid, summary line, ics text)] for every class and term date in the file."""
    first, last, gaps = day(data["from"]), day(data["until"]), data.get("no_classes", [])
    place, prefix = data.get("place", ""), data["id"]
    note = (f"{place}. " if place else "") + "Από το πρόγραμμα μαθημάτων. Προστέθηκε από το email board (python manage.py timetable)."
    items = []
    for c in data["classes"]:
        if "dates" in c:  # only on these days (labs every other week); "topics" names what each one covers
            hh, mm = c["start"].replace(":", ""), c["end"].replace(":", "")
            for ds in c["dates"]:
                d = day(ds)
                topic = c.get("topics", {}).get(ds, "")
                title = c["title"] + (f": {topic}" if topic else "")
                uid = uid_for(prefix, "once", c["title"], ds, c["start"])
                lines = ["BEGIN:VEVENT", f"UID:{uid}", f"DTSTAMP:{stamp()}",
                         f"DTSTART;TZID=Europe/Athens:{d:%Y%m%d}T{hh}00", f"DTEND;TZID=Europe/Athens:{d:%Y%m%d}T{mm}00",
                         f"SUMMARY:{text(title)}", f"LOCATION:{text(c.get('room') or place)}",
                         f"DESCRIPTION:{text(note)}", "END:VEVENT"]
                when = f"{DAYS[d.weekday()]} {d:%d/%m} {c['start']}-{c['end']}"
                items.append((uid, f"{when:24} {title}  ({c.get('room', '')})", lines))
            continue
        d0 = first + dt.timedelta(days=(c["day"] - first.weekday()) % 7)
        if d0 > last:
            continue
        dates, d = [], d0
        while d <= last:
            dates.append(d)
            d += dt.timedelta(days=7)
        skipped = [d for d in dates if no_class(d, gaps)]
        hh, mm = c["start"].replace(":", ""), c["end"].replace(":", "")
        until = dt.datetime.combine(last, dt.time(23, 59, 59)) - dt.timedelta(hours=athens_offset(last))
        uid = uid_for(prefix, "class", c["title"], str(c["day"]), c["start"])
        lines = ["BEGIN:VEVENT", f"UID:{uid}", f"DTSTAMP:{stamp()}",
                 f"DTSTART;TZID=Europe/Athens:{d0:%Y%m%d}T{hh}00", f"DTEND;TZID=Europe/Athens:{d0:%Y%m%d}T{mm}00",
                 f"RRULE:FREQ=WEEKLY;UNTIL={until:%Y%m%dT%H%M%S}Z"]
        if skipped:
            lines.append("EXDATE;TZID=Europe/Athens:" + ",".join(f"{d:%Y%m%d}T{hh}00" for d in skipped))
        lines += [f"SUMMARY:{text(c['title'])}",
                  f"LOCATION:{text(c.get('room') or place)}",
                  f"DESCRIPTION:{text(note)}", "END:VEVENT"]
        when = f"{DAYS[c['day']]} {c['start']}-{c['end']}"
        items.append((uid, f"{when:24} {c['title']}  ({c.get('room', '')}; {len(dates) - len(skipped)} times, "
                           f"{d0:%d/%m} to {max(set(dates) - set(skipped)):%d/%m}" + (f", not {len(skipped)} in the break)" if skipped else ")"),
                      lines))
    for p in data.get("periods", []):
        a, b = day(p["from"]), day(p["to"])
        uid = uid_for(prefix, "period", p["title"], p["from"])
        lines = ["BEGIN:VEVENT", f"UID:{uid}", f"DTSTAMP:{stamp()}", f"DTSTART;VALUE=DATE:{a:%Y%m%d}",
                 f"DTEND;VALUE=DATE:{b + dt.timedelta(days=1):%Y%m%d}", f"SUMMARY:{text(p['title'])}",
                 "TRANSP:TRANSPARENT", f"DESCRIPTION:{text(note)}", "END:VEVENT"]
        span = f"{a:%d/%m/%Y}" + (f" to {b:%d/%m/%Y}" if b != a else "")
        items.append((uid, f"{'all day':24} {p['title']}  ({span})", lines))
    result = []
    for uid, summary, lines in items:
        body = ["BEGIN:VCALENDAR", "VERSION:2.0", "PRODID:-//mail-board//timetable//EL", "CALSCALE:GREGORIAN"]
        if any("TZID=" in l for l in lines):
            body += ATHENS.splitlines()
        body += lines + ["END:VCALENDAR"]
        result.append((uid, summary, "\r\n".join(fold(l) for l in body) + "\r\n"))
    return result


BOARD_MARK = "X-MAIL-BOARD"  # on every event the board changed or added from university email or news (school.cpp)


def weekly_changed(ics):
    """True when the board changed the weekly class itself (another day, time or room from some date on)."""
    block = None
    for line in ics.splitlines():
        if line == "BEGIN:VEVENT":
            block = [line]
        elif block is not None:
            block.append(line)
            if line == "END:VEVENT":
                if not any(l.startswith("RECURRENCE-ID") for l in block) and any(l.startswith(BOARD_MARK) for l in block):
                    return True
                block = None
    return False


def board_changes(ics):
    """The single-date exceptions (RECURRENCE-ID) the board added to a weekly class, as unfolded lines."""
    kept, block = [], None
    for line in ics.splitlines():
        if line == "BEGIN:VEVENT":
            block = [line]
        elif block is not None:
            block.append(line)
            if line == "END:VEVENT":
                if any(l.startswith("RECURRENCE-ID") for l in block) and any(l.startswith(BOARD_MARK) for l in block):
                    kept += block
                block = None
    return kept


# ---- CalDAV ---------------------------------------------------------------------------------

class ICloud:
    def __init__(self):
        user = (config.env("ICLOUD_EMAIL") or "").strip()
        pw = (config.env("ICLOUD_APP_PASSWORD") or "").replace(" ", "").lower()
        if not user or not pw:
            sys.exit("Add ICLOUD_EMAIL and ICLOUD_APP_PASSWORD to .env first.")
        self.auth = "Basic " + base64.b64encode(f"{user}:{pw}".encode()).decode()

    def call(self, method, url, body=b"", depth=None, ctype="application/xml; charset=utf-8", extra=None, ok=(200, 207)):
        headers = {"Authorization": self.auth, "Content-Type": ctype}
        if depth is not None:
            headers["Depth"] = depth
        headers.update(extra or {})
        req = urllib.request.Request(url, data=body if isinstance(body, bytes) else body.encode("utf-8"),
                                     method=method, headers=headers)
        try:
            with urllib.request.urlopen(req, timeout=30) as r:
                return r.status, r.read().decode("utf-8", "replace")
        except urllib.error.HTTPError as e:
            if e.code in (401, 403):
                sys.exit("iCloud refused the address or app-specific password (ICLOUD_EMAIL / ICLOUD_APP_PASSWORD).")
            if e.code in ok:
                return e.code, e.read().decode("utf-8", "replace")
            raise SystemExit(f"iCloud said {e.code} to {method} ({e.read()[:200]!r})")

    def href(self, xml, prop):
        el = ET.fromstring(xml).find(f".//{prop}/d:href", NS)
        if el is None or not el.text:
            sys.exit(f"iCloud's reply had no {prop}")
        return el.text.strip()

    def home(self):
        _, x = self.call("PROPFIND", ICLOUD + "/", '<d:propfind xmlns:d="DAV:"><d:prop><d:current-user-principal/>'
                                                   '</d:prop></d:propfind>', depth="0")
        principal = ICLOUD + self.href(x, "d:current-user-principal")
        _, x = self.call("PROPFIND", principal, '<d:propfind xmlns:d="DAV:" xmlns:c="urn:ietf:params:xml:ns:caldav">'
                                                '<d:prop><c:calendar-home-set/></d:prop></d:propfind>', depth="0")
        h = self.href(x, "c:calendar-home-set")
        return h if h.startswith("http") else ICLOUD + h

    def find(self, home, name):
        """URL of the calendar called `name`, or None."""
        _, x = self.call("PROPFIND", home, '<d:propfind xmlns:d="DAV:"><d:prop><d:displayname/><d:resourcetype/>'
                                           '</d:prop></d:propfind>', depth="1")
        origin = home.split("/", 3)[:3]
        for r in ET.fromstring(x).findall("d:response", NS):
            n = r.find(".//d:displayname", NS)
            if r.find(".//d:resourcetype/c:calendar", NS) is not None and n is not None and (n.text or "").strip() == name:
                h = r.find("d:href", NS).text.strip()
                return h if h.startswith("http") else "/".join(origin) + h
        return None

    def make(self, home, name, color):
        url = home.rstrip("/") + "/" + str(uuid.uuid4()).upper() + "/"
        body = ('<c:mkcalendar xmlns:d="DAV:" xmlns:c="urn:ietf:params:xml:ns:caldav" xmlns:a="http://apple.com/ns/ical/">'
                f'<d:set><d:prop><d:displayname>{name}</d:displayname><a:calendar-color>{color}FF</a:calendar-color>'
                '<c:supported-calendar-component-set><c:comp name="VEVENT"/></c:supported-calendar-component-set>'
                '</d:prop></d:set></c:mkcalendar>')
        self.call("MKCALENDAR", url, body, ok=(201,))
        return url

    def events(self, cal):
        """{uid: (href, summary, dtstart, rrule, ics)} of every event in the calendar (ics unfolded)."""
        body = ('<c:calendar-query xmlns:d="DAV:" xmlns:c="urn:ietf:params:xml:ns:caldav"><d:prop><c:calendar-data/>'
                '</d:prop><c:filter><c:comp-filter name="VCALENDAR"><c:comp-filter name="VEVENT"/></c:comp-filter>'
                '</c:filter></c:calendar-query>')
        _, x = self.call("REPORT", cal, body, depth="1")
        found = {}
        for r in ET.fromstring(x).findall("d:response", NS):
            data = r.find(".//c:calendar-data", NS)
            if data is None or not data.text:
                continue
            ics = data.text.replace("\r\n ", "").replace("\n ", "")
            get = lambda k: next((l.split(":", 1)[1] for l in ics.splitlines() if l.split(";")[0].split(":")[0] == k), "")
            found[get("UID").strip()] = (r.find("d:href", NS).text.strip(), get("SUMMARY").replace("\\,", ","),
                                         get("DTSTART"), get("RRULE"), ics)
        return found

    def put(self, cal, uid, ics):
        name = hashlib.sha1(uid.encode()).hexdigest() + ".ics"
        self.call("PUT", cal.rstrip("/") + "/" + name, ics, ctype="text/calendar; charset=utf-8", ok=(201, 204))

    def delete(self, cal, href):
        url = href if href.startswith("http") else "/".join(cal.split("/", 3)[:3]) + href
        self.call("DELETE", url, ok=(200, 204))


# ---- commands --------------------------------------------------------------------------------

def load(args):
    path = Path(args[0]) if args else DEFAULT_FILE
    if not path.is_absolute():
        path = ROOT / path
    if not path.is_file():
        sys.exit(f"{path.name} not found")
    return json.loads(path.read_text(encoding="utf-8"))


def main(args):
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except AttributeError:
        pass
    sub = args[0] if args else ""
    if sub not in ("show", "add", "list", "remove"):
        return out(__doc__)
    data = load(args[1:])
    name, prefix = data.get("calendar", "Σχολή"), data["id"] + "-"
    items = build(data)
    if sub == "show":
        out(f'Would add to the "{name}" calendar:')
        for _, summary, _ in items:
            out("  " + summary)
        return
    ic = ICloud()
    home = ic.home()
    cal = ic.find(home, name)
    if sub == "list" or sub == "remove":
        if not cal:
            return out(f'There is no "{name}" calendar.')
        mine = {u: v for u, v in ic.events(cal).items() if u.startswith(prefix)}
        if sub == "list":
            out(f'"{name}" holds {len(mine)} event(s) added by this tool:')
            for _, (_, summary, start, rule, _) in sorted(mine.items(), key=lambda kv: kv[1][2]):
                out(f"  {summary}  [{start.split(':')[-1]}{', weekly' if 'WEEKLY' in rule else ''}]")
            return
        for _, (href, summary, _, _, _) in mine.items():
            ic.delete(cal, href)
            out(f"  deleted {summary}")
        return out(f'Removed {len(mine)} event(s). The "{name}" calendar itself is still there (delete it in the '
                   "Calendar app if you don't want it).")
    if not cal:
        cal = ic.make(home, name, data.get("color", "#1E88E5"))
        out(f'Made a new calendar "{name}".')
    existing = {u: v for u, v in ic.events(cal).items() if u.startswith(prefix)}
    for uid, summary, ics in items:
        server = existing[uid][4] if uid in existing else ""
        if BOARD_MARK in server:
            if "RRULE" not in ics:
                out(f"  kept    {summary} (the board changed it from an email; Undo on Discord puts it back)")
                continue
            if weekly_changed(server):
                out(f"  kept    {summary} (the board changed the weekly program from Discord; "
                    "update the JSON to match, or Undo it on Discord)")
                continue
            kept = board_changes(server)
            if kept:
                ics = ics.replace("END:VCALENDAR", "\r\n".join(fold(l) for l in kept) + "\r\nEND:VCALENDAR")
                summary += f"  (kept {kept.count('BEGIN:VEVENT')} change(s) the board made from email)"
        ic.put(cal, uid, ics)
        out(("  updated " if uid in existing else "  added   ") + summary)
    wanted = {u for u, _, _ in items}
    for uid, (href, summary, _, _, _) in existing.items():
        if uid not in wanted:
            ic.delete(cal, href)
            out(f"  removed {summary} (no longer in the file)")
    out(f'Done: {len(items)} event(s) in "{name}". They show up on your iPhone and Mac within a minute.')


if __name__ == "__main__":
    main(sys.argv[1:])
