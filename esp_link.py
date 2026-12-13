"""Talk to the email-assistant board (ESP32) over USB.

  python manage.py esp ports        list serial ports and mark the likely board
  python manage.py esp flash        build the firmware and upload it to the board
  python manage.py esp provision    copy the Wi-Fi and Gmail settings from .env onto the board
  python manage.py esp status       what the board is doing
  python manage.py esp watch        show new emails and how they were sorted (Ctrl+C to stop)
  python manage.py esp inbox        the last 30 sorted emails, and the AI cost so far
  python manage.py esp muted        list muted senders (muted from Discord or here)
  python manage.py esp mute ADDR    mute a sender: their emails skip the AI, only counted in summaries
  python manage.py esp unmute ADDR  undo that
  python manage.py esp draft UID [NOTES...]
                                    have Sonnet write a reply draft for email #UID (numbers are
                                    shown by `inbox`) and save it in Gmail Drafts; NOTES say what to answer
  python manage.py esp tidy         remove duplicate reply drafts the board wrote (keeps the newest per
                                    conversation; your own drafts are never touched). Also /tidy in Discord.
  python manage.py esp profile [FILE]
                                    upload your about-me notes (default ABOUT_ME.md, made by
                                    `manage.py profile build`); Sonnet reads them for every draft
  python manage.py esp profile clear
                                    delete them from the board
  python manage.py esp vault burn --yes
                                    ONCE, PERMANENT: burn a random key into the chip (eFuse, unreadable
                                    by software) that the board uses to encrypt everything it saves
  python manage.py esp vault reseal wipe the board's saved data (it may hold unencrypted copies), then
                                    provision again, re-upload ABOUT_ME.md and re-mute: all saved sealed
  python manage.py esp vault check  dump the board's storage and look for your secrets in it
  python manage.py esp release      build, sign and publish the firmware (version in esp32/platformio.ini);
                                    the board installs it over Wi-Fi and rolls back if it misbehaves
  python manage.py esp travel [FILE]
                                    send how you get places (default travel.json, kept out of git; see
                                    travel.example.json): the wake-up then counts getting ready and the
                                    trip, and trips get an evening note and a "time to go" reminder
  python manage.py esp travel off   back to the plain rule (an hour before the first event)
  python manage.py esp brief        send today's morning briefing to Discord now (also /briefing in Discord)
  python manage.py esp calendar     read the iCloud calendar again and show the schedule the drafts get
  python manage.py esp calendar --write
                                    also put it in ABOUT_ME.md as the "## My schedule" section
  python manage.py esp school       calendar changes the board found in university email (Apply/Skip on Discord)
  python manage.py esp school test "SUBJECT" "TEXT"
                                    check a made-up university email (from test@ihu.gr), as if it came in
  python manage.py esp school personal "SUBJECT" "TEXT"
                                    check a made-up personal email (a booking, an appointment) for Σπίτι/Εργασία
  python manage.py esp school apply|skip|undo ID
                                    the same as the Discord buttons
  python manage.py esp say "TEXT"   say it on the Echo now, in the Greek voice (to try the Echo set-up)
  python manage.py esp alarm        the morning briefing now, with the Echo's wake-up alarm if you're home
  python manage.py esp alarm stop   stop it (the same as "I'm up" on Discord)
  python manage.py esp news         posts the board saw lately on www.ict.ihu.gr, and the exams it found
  python manage.py esp news poll    read the department site now
  python manage.py esp news check POST_ID
                                    run the calendar check on that post now (with its timetable PDF)
  python manage.py esp exams        your exam subjects and the exams found for them
  python manage.py esp exams set "Subject" "Subject" ...
                                    the subjects whose exams go in your calendar (names as on
                                    www.ict.ihu.gr/exam_period); each exam comes with Apply / Skip

Settings read from .env by `provision` (values are never printed):
  ESP_WIFI_SSID, ESP_WIFI_PASSWORD, GMAIL_ADDRESS, GMAIL_APP_PASSWORD
  optional: GMAIL_ADDRESS_2 + GMAIL_APP_PASSWORD_2, GMAIL_ADDRESS_3 + GMAIL_APP_PASSWORD_3 (more Gmail
              accounts: sorted, alerted and drafted like the main one, checked every 5 minutes),
            ESP_ANTHROPIC_API_KEY (sorting with Haiku), ESP_VIP_LIST (always urgent:
            "mom@gmail.com, @uni.gr, Nikos" = an address, a whole domain, a name),
            RELAY_BOARD_SECRET (Discord alerts; made by `manage.py relay config`),
            RELAY_URL (only if the relay isn't at the default address),
            DRAFT_STYLE (how you write, for the drafts: "Sign as Giannis. Short and friendly."),
            AI_DAILY_CAP (daily AI budget in dollars; 0.50 if not set),
            ICLOUD_EMAIL + ICLOUD_APP_PASSWORD (read your Apple calendar: an app-specific password
              from account.apple.com > Sign-In and Security > App-Specific Passwords),
            WEATHER_CITY ("Athens") or WEATHER_LATLON ("37.98,23.73") for the briefing's weather,
            BRIEFING_TIME (default 08:00, or "off"), BRIEFING_LEAD_MINUTES (60: brief this long before
              the day's first event when that's earlier), BRIEFING_EARLIEST (06:30). A calendar event
              called "Wake up" sets the briefing time exactly.
Optional: ESP_PORT=COM5 if more than one candidate port is plugged in.
"""
import base64
import hashlib
import json
import os
import re
import shutil
import tempfile
import subprocess
import sys
import time
from pathlib import Path

import config

ESP_DIR = Path(__file__).resolve().parent / "esp32"
USB_IDS = {0x303A: "Espressif USB", 0x10C4: "CP210x USB-UART", 0x1A86: "CH34x USB-UART", 0x0403: "FTDI USB-UART"}
# board setting -> .env name
SETTINGS = [("wifi_ssid", "ESP_WIFI_SSID"), ("wifi_pass", "ESP_WIFI_PASSWORD"),
            ("imap_user", "GMAIL_ADDRESS"), ("imap_pass", "GMAIL_APP_PASSWORD")]
# More Gmail accounts (esp32/src/accounts.h): board settings and .env names, in order.
EXTRA_ACCOUNTS = [("imap_user2", "imap_pass2", "GMAIL_ADDRESS_2", "GMAIL_APP_PASSWORD_2"),
                  ("imap_user3", "imap_pass3", "GMAIL_ADDRESS_3", "GMAIL_APP_PASSWORD_3")]
OPTIONAL = [(u, ue) for u, _, ue, _ in EXTRA_ACCOUNTS] + [(p, pe) for _, p, _, pe in EXTRA_ACCOUNTS] + [
            ("api_key", "ESP_ANTHROPIC_API_KEY"), ("vip", "ESP_VIP_LIST"),
            ("relay_url", "RELAY_URL"), ("relay_secret", "RELAY_BOARD_SECRET"),
            ("style", "DRAFT_STYLE"), ("ai_cap", "AI_DAILY_CAP"),
            # Public values: the board checks every Discord button press with them.
            ("discord_pk", "DISCORD_PUBLIC_KEY"), ("discord_app", "DISCORD_APP_ID"), ("owner_id", "DISCORD_USER_ID"),
            ("cal_user", "ICLOUD_EMAIL"), ("cal_pass", "ICLOUD_APP_PASSWORD"),
            # Home detection: the phone's Wi-Fi address on the home network (not a secret).
            ("phone_mac", "PHONE_WIFI_MAC"),
            # Wi-Fi watch (esp32/src/guard.h): addresses to alert about every time they join.
            ("watch", "WATCH_WIFI_MACS")]
# Built from several .env values by `provision` (briefing_setting, weather_setting).
DERIVED = ("brief", "wx", "echo", "travel")
HIDDEN = ("wifi_pass", "imap_pass", "imap_pass2", "imap_pass3", "api_key", "relay_secret", "cal_pass")
SCHEDULE_HEADING = "## My schedule"
LABELS = {"urgent": "URGENT", "needs_reply": "REPLY", "task": "TASK", "fyi": "FYI", "noise": "NOISE",
          "bulk": "BULK", "unsorted": "UNSORTED"}
DRAFT_WAIT = 150  # seconds to wait for Sonnet and Gmail
PROFILE_MAX = 24 * 1024  # bytes the board keeps (esp32/src/profile.h)
TOOLS = Path.home() / ".platformio" / "packages" / "tool-esptool"
ADDR2LINE = Path.home() / ".platformio" / "packages" / "toolchain-riscv32-esp" / "bin" / "riscv32-esp-elf-addr2line.exe"
ELF = Path(__file__).resolve().parent / "esp32" / ".pio" / "build" / "esp32c6" / "firmware.elf"
# Where the board saves things (the framework's default_16MB.csv): settings and lists in NVS,
# the about-me notes in the file system ("spiffs" partition, LittleFS).
NVS_REGION, FILES_REGION = (0x9000, 0x5000), (0xC90000, 0x360000)
PROFILE_CHUNK = 600      # raw bytes per DATA line (800 base64 characters; the board reads up to 1024)


def out(*a):
    print(*a, flush=True)


def mask_email(addr):
    name, at, domain = (addr or "").partition("@")
    return f"{name[:1]}***@{domain}" if at and name else "***"


# ---- serial port -----------------------------------------------------------

def candidate_ports():
    from serial.tools import list_ports
    return [p for p in list_ports.comports() if p.vid in USB_IDS]


def find_port(explicit=None):
    port = explicit or config.env("ESP_PORT")
    if port:
        return port
    cands = candidate_ports()
    if len(cands) == 1:
        return cands[0].device
    if not cands:
        sys.exit("Board not found. Plug it in with a data USB cable, then run: python manage.py esp ports")
    if len(cands) == 2 and len({p.vid == 0x303A for p in cands}) == 2:
        # Boards like the ESP32-C6 DevKit show up twice: a UART bridge plus the chip's own USB.
        # Either works when it opens; on this PC the chip's own port (COM5) reports
        # "device not functioning", so take whichever one actually opens, UART first.
        import serial
        for p in sorted(cands, key=lambda p: p.vid == 0x303A):
            try:
                s = serial.Serial()
                s.port, s.dtr, s.rts = p.device, False, False
                s.open()
                s.close()
                return p.device
            except (serial.SerialException, OSError):
                continue
    names = ", ".join(f"{p.device} ({USB_IDS[p.vid]})" for p in cands)
    sys.exit(f"Several possible boards: {names}. Put ESP_PORT=COMx in .env to pick one.")


class Board:
    """Line protocol with the firmware: text commands out, one JSON object per line back."""

    def __init__(self, port=None, ser=None):
        if ser is None:
            import serial
            ser = serial.Serial()
            ser.port, ser.baudrate, ser.timeout = port, 115200, 0.2
            ser.dtr = ser.rts = False  # opening the port must not reset the board
            ser.open()
        self.ser = ser
        self.buf = b""
        self.backlog = []  # events that arrived while request() waited for something else

    def close(self):
        self.ser.close()

    def send(self, line):
        self.ser.write((line + "\n").encode("ascii"))
        self.ser.flush()

    def events(self, timeout=None):
        """Yield JSON events from the board; stops after `timeout` seconds (None = forever)."""
        while self.backlog:
            yield self.backlog.pop(0)
        end = None if timeout is None else time.time() + timeout
        while end is None or time.time() < end:
            chunk = self.ser.read(max(1, getattr(self.ser, "in_waiting", 0) or 1))
            if chunk:
                self.buf += chunk
            while b"\n" in self.buf:
                raw, self.buf = self.buf.split(b"\n", 1)
                raw = raw.strip()
                if raw.startswith(b"{"):
                    try:
                        yield json.loads(raw.decode("utf-8", "replace"))
                    except json.JSONDecodeError:
                        pass  # chip boot noise that happened to start with "{"

    def request(self, line, want, timeout=5):
        """Send a command and return the first event whose evt is in `want`, or the error
        about this command. Errors from elsewhere (Wi-Fi, Gmail) arriving meanwhile are skipped."""
        self.send(line)
        mine = {"set": "set"}.get(line.split(" ", 1)[0].lower(), "command")
        skipped = []
        try:
            for ev in self.events(timeout):
                if ev.get("evt") in want or (ev.get("evt") == "error" and ev.get("where") == mine):
                    return ev
                skipped.append(ev)
            return None
        finally:
            self.backlog = skipped + self.backlog


# ---- commands --------------------------------------------------------------

def cmd_ports():
    from serial.tools import list_ports
    ports = list(list_ports.comports())
    if not ports:
        out("No serial ports found.")
    for p in ports:
        tag = f"  <- likely the board ({USB_IDS[p.vid]})" if p.vid in USB_IDS else ""
        out(f"{p.device:8} {p.description}{tag}")


def cmd_flash(port):
    args = [sys.executable, "-m", "platformio", "run", "-d", str(ESP_DIR), "-t", "upload", "--upload-port", port]
    out(f"Building and uploading to {port} ...")
    sys.exit(subprocess.run(args).returncode)


def briefing_setting():
    """The board's "brief" setting from BRIEFING_TIME / BRIEFING_LEAD_MINUTES / BRIEFING_EARLIEST."""
    when = (config.env("BRIEFING_TIME") or "08:00").strip().lower()
    if when in ("off", "no", "none", "0"):
        return "off"
    lead = (config.env("BRIEFING_LEAD_MINUTES") or "60").strip()
    earliest = (config.env("BRIEFING_EARLIEST") or "06:30").strip()
    for name, v in (("BRIEFING_TIME", when), ("BRIEFING_EARLIEST", earliest)):
        m = re.fullmatch(r"(\d{1,2}):(\d{2})", v)
        if not m or int(m.group(1)) > 23 or int(m.group(2)) > 59:
            sys.exit(f"{name} should be a time like 07:30 (24-hour).")
    if not lead.isdigit() or int(lead) > 240:
        sys.exit("BRIEFING_LEAD_MINUTES should be minutes, 0 to 240.")
    return f"{int(when[:-3]):02d}:{when[-2:]},{int(lead)},{int(earliest[:-3]):02d}:{earliest[-2:]}"


def weather_setting():
    """ "lat,lon" from WEATHER_LATLON, or WEATHER_CITY looked up with Open-Meteo's geocoder. "" if neither."""
    latlon = (config.env("WEATHER_LATLON") or "").replace(" ", "")
    if latlon:
        m = re.fullmatch(r"(-?\d{1,2}(?:\.\d+)?),(-?\d{1,3}(?:\.\d+)?)", latlon)
        if not m or abs(float(m.group(1))) > 90 or abs(float(m.group(2))) > 180:
            sys.exit("WEATHER_LATLON should be latitude,longitude, e.g. 37.98,23.73")
        return f"{float(m.group(1)):.2f},{float(m.group(2)):.2f}"
    city = (config.env("WEATHER_CITY") or "").strip()
    if not city:
        return ""
    import urllib.parse
    import urllib.request
    url = "https://geocoding-api.open-meteo.com/v1/search?" + urllib.parse.urlencode(
        {"name": city.split(",")[0].strip(), "count": 5, "language": "en", "format": "json"})
    try:
        with urllib.request.urlopen(url, timeout=15) as r:
            found = json.load(r).get("results") or []
    except Exception as e:
        sys.exit(f"Couldn't look up WEATHER_CITY ({e}). Set WEATHER_LATLON=lat,lon instead.")
    country = city.split(",")[1].strip().lower() if "," in city else ""
    if country:
        found = [f for f in found if country in (f.get("country", "").lower(), f.get("country_code", "").lower())]
    if not found:
        sys.exit(f"WEATHER_CITY \"{city}\" wasn't found. Try \"Athens, GR\" or set WEATHER_LATLON=lat,lon.")
    f = found[0]
    out(f"  weather for {f.get('name')}, {f.get('country', '')} ({f['latitude']:.2f}, {f['longitude']:.2f})")
    return f"{f['latitude']:.2f},{f['longitude']:.2f}"


def cmd_provision(board, wait=60):
    values, missing = {}, []
    for key, env_name in SETTINGS:
        v = config.env(env_name)
        if v:
            values[key] = v
        else:
            missing.append(env_name)
    if missing:
        sys.exit("Add these to .env first (they are never printed): " + ", ".join(missing))
    # Google shows app passwords as "abcd efgh ijkl mnop": 16 letters, spaces optional.
    values["imap_pass"] = values["imap_pass"].replace(" ", "")
    if not (len(values["imap_pass"]) == 16 and values["imap_pass"].isalpha()):
        sys.exit("GMAIL_APP_PASSWORD isn't an app password (those are 16 letters). Your normal Google password "
                 "won't work: create one at https://myaccount.google.com/apppasswords (needs 2-Step Verification).")
    for key, env_name in OPTIONAL:
        v = (config.env(env_name) or "").strip()
        if v:
            values[key] = v
    seen = {values["imap_user"].strip().lower()}
    for user_key, pass_key, user_env, pass_env in EXTRA_ACCOUNTS:
        if bool(values.get(user_key)) != bool(values.get(pass_key)):
            sys.exit(f"Set both {user_env} and {pass_env} (or neither) in .env.")
        if not values.get(user_key):
            continue
        values[pass_key] = values[pass_key].replace(" ", "")
        if not (len(values[pass_key]) == 16 and values[pass_key].isalpha()):
            sys.exit(f"{pass_env} isn't an app password (those are 16 letters). Sign in to that Google account and "
                     "create one at https://myaccount.google.com/apppasswords (needs 2-Step Verification).")
        if "@" not in values[user_key]:
            sys.exit(f"{user_env} should be the Gmail address of that account.")
        if values[user_key].strip().lower() in seen:
            sys.exit(f"{user_env} is the same address as another account in .env.")
        seen.add(values[user_key].strip().lower())
    key = values.get("api_key")
    if key and not (key.startswith("sk-ant-") and 40 <= len(key) <= 200 and " " not in key):
        sys.exit("ESP_ANTHROPIC_API_KEY doesn't look like an Anthropic API key (they start with sk-ant-).")
    if len(values.get("vip", "")) > 700:
        sys.exit("ESP_VIP_LIST is too long for the board (max 700 characters).")
    if len(values.get("style", "")) > 1500:
        sys.exit("DRAFT_STYLE is too long for the board (max 1500 characters).")
    if "ai_cap" in values:
        try:
            cap = float(values["ai_cap"].lstrip("$"))
        except ValueError:
            cap = -1
        if not 0 < cap <= 100:
            sys.exit("AI_DAILY_CAP should be dollars per day, e.g. 0.50")
    secret = values.get("relay_secret")
    if secret:
        if not (len(secret) == 64 and all(c in "0123456789abcdef" for c in secret.lower())):
            sys.exit("RELAY_BOARD_SECRET should be 64 hex characters. Make it with: python manage.py relay config")
        import relay_link
        values.setdefault("relay_url", relay_link.DEFAULT_URL)
    else:
        values.pop("relay_url", None)
    if values.get("relay_url") and not values["relay_url"].startswith("https://"):
        sys.exit("RELAY_URL must start with https://")
    pk = values.get("discord_pk")
    if pk and not (len(pk) == 64 and all(c in "0123456789abcdef" for c in pk.lower())):
        sys.exit("DISCORD_PUBLIC_KEY should be 64 hex characters (Discord Developer Portal > General Information).")
    for key, env_name in (("discord_app", "DISCORD_APP_ID"), ("owner_id", "DISCORD_USER_ID")):
        if values.get(key) and not (values[key].isdigit() and 5 <= len(values[key]) <= 25):
            sys.exit(f"{env_name} should be a Discord id (digits only).")
    if secret and not all(values.get(k) for k in ("discord_pk", "discord_app", "owner_id")):
        out("Note: without DISCORD_PUBLIC_KEY, DISCORD_APP_ID and DISCORD_USER_ID the board ignores all Discord buttons.")
    if bool(values.get("cal_user")) != bool(values.get("cal_pass")):
        sys.exit("Set both ICLOUD_EMAIL and ICLOUD_APP_PASSWORD (or neither) in .env.")
    if values.get("cal_pass"):
        values["cal_pass"] = values["cal_pass"].replace(" ", "").lower()
        if not re.fullmatch(r"[a-z]{4}-?[a-z]{4}-?[a-z]{4}-?[a-z]{4}", values["cal_pass"]):
            sys.exit("ICLOUD_APP_PASSWORD isn't an app-specific password (those look like abcd-efgh-ijkl-mnop). "
                     "Your Apple Account password won't work: make one at https://account.apple.com > "
                     "Sign-In and Security > App-Specific Passwords.")
        if "@" not in values["cal_user"]:
            sys.exit("ICLOUD_EMAIL should be the email address of your Apple Account.")
    if values.get("phone_mac"):
        mac = values["phone_mac"].strip().lower().replace("-", ":")
        if not re.fullmatch(r"([0-9a-f]{2}:){5}[0-9a-f]{2}", mac):
            sys.exit("PHONE_WIFI_MAC should look like 02:1a:2b:3c:4d:5e (iPhone: Settings > Wi-Fi > (i) > Wi-Fi Address).")
        values["phone_mac"] = mac
    if values.get("watch"):
        macs = [m.strip().lower().replace("-", ":") for m in re.split(r"[,;\s]+", values["watch"]) if m.strip()]
        bad = [m for m in macs if not re.fullmatch(r"([0-9a-f]{2}:){5}[0-9a-f]{2}", m)]
        if bad:
            sys.exit("WATCH_WIFI_MACS should be Wi-Fi addresses like 9a:11:22:33:44:55, separated by commas.")
        if len(macs) > 8:
            sys.exit("WATCH_WIFI_MACS: at most 8 addresses.")
        values["watch"] = ",".join(dict.fromkeys(macs))
    if (config.env("VOICEMONKEY_TOKEN") or "").strip():  # the Echo speaks through the relay (say.php)
        hours = (config.env("ECHO_HOURS") or "10:00-22:10").strip()
        if not re.fullmatch(r"\d{1,2}:\d{2}\s*-\s*\d{1,2}:\d{2}", hours):
            sys.exit("ECHO_HOURS should look like 10:00-22:10")
        values["echo"] = hours
    values["brief"] = briefing_setting()
    if TRAVEL_FILE.is_file():
        values["travel"] = travel_setting(TRAVEL_FILE)[0]
    wx = weather_setting()
    if wx:
        values["wx"] = wx

    ev = board.request("PING", {"pong"})
    if not ev or ev.get("evt") != "pong":
        sys.exit("The board didn't answer. Is the firmware flashed? (python manage.py esp flash)")
    out(f"Board firmware {ev.get('fw')}")

    for key in [k for k, _ in SETTINGS + OPTIONAL] + list(DERIVED):
        if key not in values:
            continue
        b64 = base64.b64encode(values[key].encode("utf-8")).decode("ascii")
        ev = board.request(f"SET {key} {b64}", {"ok"})
        if not ev or ev.get("evt") != "ok":
            if key in ("watch",) and (ev or {}).get("msg") == "unknown setting":
                sys.exit("This firmware has no Wi-Fi watch yet. Update it first: python manage.py esp release")
            if key.startswith("imap_") and (ev or {}).get("msg") == "unknown setting":
                sys.exit("This firmware has no extra Gmail accounts yet. Update it first: python manage.py esp release")
            sys.exit(f"Saving {key} failed: {(ev or {}).get('msg', 'no answer')}")
        if key in ("imap_user", "imap_user2", "imap_user3", "cal_user"):
            shown = mask_email(values[key])
        elif key in ("brief", "wx", "echo", "phone_mac", "watch"):
            shown = values[key]
        elif key == "style":
            shown = f"({len(values[key])} characters)"
        elif key == "travel":
            shown = "(from travel.json)"
        elif key == "ai_cap":
            shown = "$" + values[key].lstrip("$")
        elif key == "vip":
            shown = f"({len([x for x in values[key].replace(chr(10), ',').split(',') if x.strip()])} entries)"
        else:
            shown = "(hidden)" if key in HIDDEN else (values[key] if key == "relay_url" else "(set)")
        out(f"  saved {key:10} {shown}")
    # An extra account taken out of .env is taken off the board too.
    for user_key, pass_key, _, _ in EXTRA_ACCOUNTS:
        if user_key not in values:
            for key in (user_key, pass_key):
                ev = board.request(f"SET {key} ", {"ok"})
                if not ev or ev.get("evt") != "ok":
                    break  # older firmware without extra accounts: nothing to clear
    if "api_key" not in values:
        out("  no ESP_ANTHROPIC_API_KEY in .env: new mail is reported, but not sorted by Haiku")
    if "relay_secret" not in values:
        out("  no RELAY_BOARD_SECRET in .env: no Discord alerts yet (python manage.py relay config)")
    if "cal_user" not in values:
        out("  no ICLOUD_EMAIL / ICLOUD_APP_PASSWORD in .env: the morning briefing has no calendar")
    if "wx" not in values:
        out("  no WEATHER_CITY in .env: the morning briefing has no weather")
    if "echo" not in values:
        out("  no VOICEMONKEY_TOKEN in .env: the Echo stays quiet")

    out("Settings saved. The board is connecting to Wi-Fi and Gmail ...")
    for ev in board.events(wait):
        kind = ev.get("evt")
        if kind == "wifi":
            out("  Wi-Fi connected")
        elif kind == "position":
            out("  Gmail position set: only mail arriving from now on is reported")
        elif kind == "imap" and ev.get("state") == "idle":
            out(f"  Connected to Gmail as {ev.get('user')} and waiting for mail. Done.")
            return True
        elif kind == "error":
            out(f"  Problem ({ev.get('where')}): {ev.get('msg')}")
            if ev.get("where") in ("login", "wifi"):
                return False
    out("  No confirmation yet - check with: python manage.py esp status")
    return False


def cmd_status(board):
    ev = board.request("STATUS", {"status"})
    if not ev or ev.get("evt") != "status":
        sys.exit("The board didn't answer. Is the firmware flashed? (python manage.py esp flash)")
    up = int(ev.get("uptime_s", 0))
    out(f"Firmware  {ev.get('fw')}   up {up // 3600}h {up % 3600 // 60}m")
    wifi = ev.get("wifi")
    if ev.get("rssi") is not None:
        wifi += f" ({ev['rssi']} dBm, {ev.get('ip')})"
    elif ev.get("wifi_down_s") is not None:
        down = int(ev["wifi_down_s"])
        wifi += (f" (down {down // 60} min, last reason {ev.get('wifi_reason')}; it starts the connection again"
                 " every minute and restarts after 15 minutes)")
    out(f"Wi-Fi     {wifi}")
    out(f"Time      {'ok' if ev.get('time_ok') else 'not set yet'}")
    out(f"Gmail     {ev.get('imap')}   {ev.get('user', '')}   last message #{ev.get('last_uid')}")
    for a in ev.get("accounts") or []:
        state = {"ok": "checked", "waiting": "not checked yet", "error": "LAST CHECK FAILED",
                 "rejected": "Gmail REFUSED the app password (make a new one, then esp provision)"}.get(a.get("state"),
                                                                                                    a.get("state"))
        when = f", {a['checked_s'] // 60} min ago" if a.get("checked_s") is not None else ""
        line = f"Gmail {a.get('n')}   {state}{when}   {a.get('user', '')}   next check in {a.get('next_s', 0) // 60} min"
        out(line + (f"   ({a['err']})" if a.get("err") else ""))
    if ev.get("missing"):
        out(f"Missing   {ev['missing']}  -> run: python manage.py esp provision")
    ai = {"on": "on", "no_key": "off (no API key)", "key_rejected": "off (API key rejected)"}.get(ev.get("ai"), "?")
    if ev.get("ai") is not None:
        out(f"Sorting   {ai}   {ev.get('sorted', 0)} sorted since start, {cost_text(ev)}")
    if ev.get("ai_cap_usd") is not None:
        out(f"AI today  ${ev.get('ai_today_usd')} of the ${ev.get('ai_cap_usd')} daily cap"
            + ("   (cap reached: AI off until midnight)" if float(ev["ai_today_usd"]) >= float(ev["ai_cap_usd"]) else ""))
    if ev.get("relay") is not None:
        relay = {"off": "off (no relay settings: python manage.py relay config, then esp provision)",
                 "waiting": "waiting for Wi-Fi and the time", "ok": "connected",
                 "unreachable": "can't reach the relay (retrying)",
                 "rejected": "the relay rejected the board's signature (run relay config, then esp provision)"}
        line = relay.get(ev["relay"], ev["relay"])
        if ev.get("outbox"):
            line += f"   {ev['outbox']} message(s) waiting to be sent"
        out(f"Discord   {line}")
        extra = []
        if ev.get("paused"):
            extra.append("AI work PAUSED (/resume in Discord)")
        if ev.get("muted"):
            extra.append(f"{ev['muted']} muted sender(s)")
        if extra:
            out(f"          {'; '.join(extra)}")
    if ev.get("press_check") is not None:
        out("Buttons   " + {"ok": "every press is checked against Discord's signature",
                            "no_key": "OFF: no Discord public key on the board (python manage.py esp provision)",
                            "broken": "OFF: the signature self-test failed",
                            "untested": "starting"}.get(ev["press_check"], ev["press_check"]))
    if ev.get("profile_bytes") is not None:
        n = int(ev["profile_bytes"])
        out("About me  " + (f"{n} bytes of notes, used for every draft" if n else
                            "none (python manage.py profile build, then esp profile)"))
    if isinstance(ev.get("calendar"), dict):
        c = ev["calendar"]
        state = {"off": "off (ICLOUD_EMAIL and ICLOUD_APP_PASSWORD in .env, then esp provision)",
                 "ok": f"{c.get('events')} event(s) in the next 15 days from {c.get('calendars')} calendar(s)",
                 "auth": "iCloud REFUSED the app-specific password (make a new one, then esp provision)",
                 "error": "couldn't read it"}.get(c.get("state"), c.get("state"))
        if c.get("age_min") is not None and c.get("state") == "ok":
            state += f", read {c['age_min']} min ago"
        out(f"Calendar  {state}" + (f"   ({c['err']})" if c.get("err") else ""))
    if isinstance(ev.get("school"), dict):
        k = ev["school"]
        line = (f"{k.get('checked', 0)} university email(s) checked since start, {k.get('proposed', 0)} change(s) "
                f"proposed, {k.get('applied', 0)} applied")
        out(f"Uni mail  {line}" + (f"   (last problem: {k['err']})" if k.get("err") else ""))
    if isinstance(ev.get("news"), dict):
        n = ev["news"]
        if not n.get("following"):
            line = "not read yet (starts a few minutes after the board does)"
        else:
            line = f"{n.get('posts', 0)} new or edited post(s) since start, {n.get('exams', 0)} upcoming exam(s) of yours"
        probs = "; ".join(x for x in (n.get("err"), n.get("exam_err")) if x)
        out(f"Dept site {line}" + (f"   ({probs})" if probs else ""))
    if isinstance(ev.get("home"), dict):
        h = ev["home"]
        st = h.get("state")
        line = {"off": "not checked (no PHONE_WIFI_MAC)", "home": "you're home (your phone is on the Wi-Fi)",
                "away": "away (your phone isn't on the Wi-Fi)", "unknown": "looking for your phone ..."}.get(st, st)
        if h.get("seen_min") is not None and st != "off":
            line += f", last seen {h['seen_min']} min ago" + (f" at {h['ip']}" if h.get("ip") else "")
        out(f"Home      {line}")
    if isinstance(ev.get("guard"), dict):
        g = ev["guard"]
        st = g.get("state")
        if st == "learning":
            line = (f"on; first day, sweeping for the usual devices ({g.get('learn_h', '?')} h left), "
                    f"{g.get('known', 0)} known so far")
        elif st == "on":
            line = f"on: alerts about unknown devices; {g.get('known', 0)} known"
        else:
            line = "starting (waits for Wi-Fi and the time)"
        line += f", {g.get('watched', 0)} watched"
        if g.get("here"):
            line += f", {g['here']} of them here now"
        line += f"; {g.get('heard', 0)} join(s) heard since start"
        out(f"Watch     {line}")
    if isinstance(ev.get("echo"), dict):
        e = ev["echo"]
        if not e.get("on"):
            line = "off (no VOICEMONKEY_TOKEN / ECHO_HOURS)"
        else:
            line = (f"speaks {e.get('hours')} when you're home; {e.get('said', 0)} said, "
                    f"{e.get('skipped', 0)} skipped since start" + ("; ALARM RINGING" if e.get("alarm") else ""))
        probs = "; ".join(x for x in (e.get("err"), ("last skipped: " + e["last_skip"]) if e.get("last_skip") else "") if x)
        out(f"Echo      {line}" + (f"   ({probs})" if probs else ""))
    if isinstance(ev.get("briefing"), dict):
        b = ev["briefing"]
        out("Briefing  " + ("off (BRIEFING_TIME=off)" if b.get("off") else f"next {b.get('next')}")
            + (" (no alarm: the day doesn't need you up)" if b.get("alarm") is False else "")
            + (f"   last sent {b['last'][6:]}/{b['last'][4:6]}" if b.get("last") else ""))
    if isinstance(ev.get("ota"), dict):
        o = ev["ota"]
        out("Updates   " + ("ON PROBATION (just installed): " if o.get("pending") else "")
            + (o.get("note") or "") + ("" if o.get("signed") else "  (off: no signing key in this firmware)"))
    if ev.get("vault") is not None:
        out("Storage   " + {"on": "encrypted with the chip's hidden key (eFuse)",
                            "no_key": "NOT encrypted: no key burned (python manage.py esp vault burn --yes)",
                            "broken": "PROBLEM: a key is burned but the board can't use it"}.get(ev["vault"], ev["vault"]))
    line = f"Memory    {ev.get('heap')} bytes free"
    if ev.get("heap_block"):
        line += f", largest block {ev['heap_block']} bytes"
    if ev.get("restart_wanted"):
        line += " (a clean restart is waiting for a quiet moment)"
    out(line)
    if ev.get("planned_restart"):
        out(f"          this boot was a planned restart: {ev['planned_restart']}")
    if ev.get("reset") is not None:
        why = {"crash": "a CRASH", "watchdog": "a WATCHDOG reset", "brownout": "a power dip (brownout)",
               "power_on": "power on / flashing", "restart": "a restart command", "reset_button": "the reset button"}
        line = f"Restart   last one was {why.get(ev['reset'], ev['reset'])}; boot #{ev.get('boots')}"
        sf = ev.get("stack_free") or {}
        if sf:
            line += f"; stack spare: main {sf.get('loop')} B, relay {sf.get('relay')} B"
        out(line)
    c = ev.get("crash")
    if isinstance(c, dict):
        if c.get("note"):
            out("Crash     " + c["note"])
        # Addresses only mean something in the firmware that crashed (not one rolled back since).
        where = code_location(ev.get("fw"), c.get("pc"), c.get("ra")) if c.get("same_fw") else None
        if where:
            out("          in the code: " + where)
        elif c.get("pc"):
            out(f"          at {c.get('pc')} (called from {c.get('ra')})"
                + ("" if c.get("same_fw") else " in a different firmware than the one running now"))


def code_location(fw, *addrs):
    """'function (file:line) <- caller' for crash addresses, when the firmware built on this PC
    is the one the board runs (else the addresses would point at the wrong code)."""
    addrs = [a for a in addrs if a and a != "0x00000000"]
    if not addrs or not fw or not ADDR2LINE.exists() or not ELF.exists():
        return None
    try:
        ini = (Path(__file__).resolve().parent / "esp32" / "platformio.ini").read_text(encoding="utf-8")
        if f'-DFW_VERSION=\\"{fw}\\"' not in ini or fw.encode() not in ELF.read_bytes():
            return None
        r = subprocess.run([str(ADDR2LINE), "-pfiaC", "-e", str(ELF)] + addrs, capture_output=True, text=True, timeout=30)
    except (OSError, subprocess.SubprocessError):
        return None
    spots = []
    for row in r.stdout.splitlines():
        # "0x42001234: fn(args) at C:/.../src/mail.cpp:123"
        m = re.match(r"0x[0-9a-f]+: (.+?) at (.+)$", row.strip())
        if m and "??" not in m.group(1):
            spots.append(f"{m.group(1).split('(')[0]} ({Path(m.group(2)).name})")
    return " <- ".join(spots) or None


def cost_text(ev):
    tin, tout = int(ev.get("tok_in") or 0), int(ev.get("tok_out") or 0)
    text = f"{tin + tout} tokens"
    if ev.get("ai_today_usd") is not None:
        text += f" (${ev['ai_today_usd']} today)"
    return text


def describe(ev):
    kind = ev.get("evt")
    if kind in ("mail", "inbox_item"):
        sender = ev.get("from") or ev.get("addr")
        if ev.get("from"):
            sender += f" <{ev.get('addr')}>"
        label = LABELS.get(ev.get("cat"), "NEW MAIL") if "cat" in ev else "NEW MAIL"
        num = f"#{ev['uid']}" if ev.get("uid") else ""
        if ev.get("acct"):
            num += f" (Gmail {ev['acct']})"
        text = f"{label:9} {sender}   {num}\n          {ev.get('subject') or '(no subject)'}"
        if ev.get("summary"):
            text += f"\n          -> {ev['summary']}"
        why = "VIP list" if str(ev.get("by", "")).startswith("vip") else ev.get("note")
        if why:
            text += f"\n          ({why})"
        if ev.get("drafted"):
            text += "\n          reply draft saved in Gmail Drafts"
        return text
    if kind == "draft":
        who = "auto" if ev.get("auto") else "asked"
        if ev.get("ok"):
            extra = (", replaced the older draft" if ev.get("replaced") else "") + \
                (", with the earlier messages" if ev.get("history") else "") + \
                (", with past emails with them" if ev.get("past") else "") + \
                (", HAS BLANKS to fill in (no Send button)" if ev.get("blanks") else "") + \
                (", new contact: no about-me notes or past emails" if ev.get("known") is False else "")
            return f"draft saved ({who}) for #{ev.get('uid')}: to {ev.get('to')}, \"{ev.get('subject')}\"{extra}"
        return f"no draft for #{ev.get('uid')}: {ev.get('note')}"
    if kind == "noreply":
        return (f"not replying to #{ev.get('uid')} ({ev.get('to')}): the draft was "
                + ("removed from Gmail Drafts" if ev.get("deleted") else "NOT removed; delete it in Gmail"))
    if kind == "expired":
        return f"{ev.get('count')} unsent board draft(s) older than 3 days removed from Gmail Drafts"
    if kind == "tidy":
        if ev.get("ok"):
            return f"drafts tidied: removed {ev.get('removed')} duplicate(s), kept {ev.get('kept')}"
        return f"drafts not tidied: {ev.get('note')}"
    if kind == "sent":
        if ev.get("ok"):
            return f"reply sent to {ev.get('to')}: \"{ev.get('subject')}\""
        return f"reply not sent: {ev.get('note')}"
    if kind == "budget":
        return f"daily AI budget reached: ${ev.get('spent_usd')} of ${ev.get('cap_usd')}; AI off until midnight"
    if kind == "imap" and ev.get("state") == "idle":
        return f"waiting for mail ({ev.get('user')})"
    if kind == "imap" and ev.get("state") == "checked":
        return f"checked Gmail {ev.get('acct')} ({ev.get('user')})"
    if kind == "wifi":
        return "Wi-Fi connected"
    if kind == "guard" and "census" in ev:
        return f"Wi-Fi watch: network sweep, {ev.get('known')} known device(s)"
    if kind == "guard":
        who = ev.get("name") or "(no name)"
        did = {"unknown": "UNKNOWN, alert sent", "watched": "WATCHED, alert sent",
               "ignore": "known"}.get(ev.get("did"), ev.get("did"))
        return f"Wi-Fi join: {who} {ev.get('mac')} -> {did}"
    if kind == "error":
        return f"problem ({ev.get('where')}): {ev.get('msg')}"
    if kind == "log":
        return ev.get("msg")
    if kind == "need_setup":
        return f"needs settings: {ev.get('missing')} -> python manage.py esp provision"
    if kind == "boot":
        why = ev.get("reset")
        return f"board started (firmware {ev.get('fw')})" + (f" after a {why.upper()}" if why in ("crash", "watchdog", "brownout") else "")
    if kind == "briefing":
        return f"morning briefing sent to Discord ({ev.get('lines')} lines)"
    if kind == "relay_sent":
        return f"sent to Discord ({ev.get('id')})"
    if kind == "relay_event":
        return f"Discord: {ev.get('type')} {ev.get('id')} -> {ev.get('did')}"
    if kind == "relay" and ev.get("state") == "ok":
        return "Discord relay reachable again"
    return None


def cmd_watch(board):
    out("Watching the board. Send yourself an email to test. Ctrl+C to stop.")
    try:
        for ev in board.events():
            text = describe(ev)
            if text:
                out(f"[{time.strftime('%H:%M:%S')}] {text}")
    except KeyboardInterrupt:
        pass


def cmd_inbox(board):
    board.send("INBOX")
    items = []
    for ev in board.events(6):
        if ev.get("evt") == "inbox_item":
            items.append(ev)
        elif ev.get("evt") == "inbox_end":
            break
    if not items:
        out("No emails sorted since the board started.")
    for ev in items:
        out(describe(ev))
    st = board.request("STATUS", {"status"})
    if st and st.get("evt") == "status":
        counts = {}
        for ev in items:
            counts[ev.get("cat")] = counts.get(ev.get("cat"), 0) + 1
        out("")
        out("  ".join(f"{LABELS.get(k, k)}: {n}" for k, n in sorted(counts.items(), key=lambda x: -x[1])))
        out(f"AI use since the board started: {cost_text(st)}")


def cmd_muted(board):
    ev = board.request("MUTED", {"muted"})
    if not ev or ev.get("evt") != "muted":
        sys.exit("The board didn't answer. Is the firmware 0.3.0 or newer? (python manage.py esp flash)")
    if not ev.get("list"):
        out("No muted senders.")
    for addr in ev.get("list", []):
        out(f"  {addr}")


def cmd_mute(board, addr, undo=False):
    addr = (addr or "").strip()
    if "@" not in addr or "," in addr or len(addr) > 200:
        sys.exit("Give one email address, e.g.: python manage.py esp " + ("unmute" if undo else "mute") +
                 " news@shop.com")
    b64 = base64.b64encode(addr.encode("utf-8")).decode("ascii")
    ev = board.request(f"{'UNMUTE' if undo else 'MUTE'} {b64}", {"ok"})
    if not ev or ev.get("evt") != "ok":
        sys.exit(f"Not changed: {(ev or {}).get('msg', 'no answer')}")
    out(f"{'Unmuted' if undo else 'Muted'} {addr.lower()}")


def cmd_draft(board, args):
    if not args or not args[0].isdigit() or int(args[0]) == 0:
        sys.exit("Give the email's number, e.g.: python manage.py esp draft 1234 say Thursday works\n"
                 "(the numbers are shown by: python manage.py esp inbox)")
    uid, notes = int(args[0]), " ".join(args[1:]).strip()
    if len(notes) > 2000:
        sys.exit("The notes are too long (max 2000 characters).")
    cmd = f"DRAFT {uid}" + (" " + base64.b64encode(notes.encode("utf-8")).decode("ascii") if notes else "")
    ev = board.request(cmd, {"ok"})
    if not ev or ev.get("evt") != "ok":
        sys.exit(f"Not started: {(ev or {}).get('msg', 'no answer (firmware 0.4.0 or newer?)')}")
    out(f"Asked for a draft of #{uid}. Sonnet is writing it ...")
    for ev in board.events(DRAFT_WAIT):
        if ev.get("evt") == "draft" and ev.get("uid") == uid and not ev.get("auto"):
            out(describe(ev))
            return ev.get("ok")
        if ev.get("evt") == "error":
            out(describe(ev))
    out("No answer yet. The board does it between waits for new mail; check with: python manage.py esp watch")
    return False


def cmd_tidy(board):
    ev = board.request("TIDY", {"ok"})
    if not ev or ev.get("evt") != "ok":
        sys.exit(f"Not started: {(ev or {}).get('msg', 'no answer (firmware 0.5.0 or newer?)')}")
    out("Tidying Gmail Drafts ...")
    for ev in board.events(120):
        if ev.get("evt") == "tidy":
            out(describe(ev))
            return ev.get("ok")
        if ev.get("evt") == "error":
            out(describe(ev))
    out("No answer yet. The board does it between waits for new mail; check with: python manage.py esp watch")
    return False


def profile_step(board, line, timeout=5):
    """Send one PROFILE command; return the board's ok event or exit with its error."""
    board.send(line)
    skipped = []
    try:
        for ev in board.events(timeout):
            if ev.get("evt") == "ok" and ev.get("cmd") == "profile":
                return ev
            if ev.get("evt") == "error" and ev.get("where") in ("profile", "command"):
                sys.exit(f"Not saved: {ev.get('msg')}")
            skipped.append(ev)
    finally:
        board.backlog = skipped + board.backlog
    sys.exit("The board didn't answer. Is the firmware 0.5.1 or newer? (python manage.py esp flash)")


def cmd_profile(board, args):
    arg = args[0] if args else "ABOUT_ME.md"
    if arg == "clear":
        profile_step(board, "PROFILE CLEAR")
        return out("About-me notes deleted from the board.")
    path = Path(arg)
    if not path.is_absolute():
        path = Path(__file__).resolve().parent / path
    if not path.is_file():
        sys.exit(f"{path.name} not found. Make it with: python manage.py profile build")
    data = path.read_bytes()
    if data.startswith(b"\xef\xbb\xbf"):
        data = data[3:]  # Notepad's UTF-8 marker
    try:
        data.decode("utf-8")
    except UnicodeDecodeError:
        sys.exit(f"{path.name} isn't UTF-8 text.")
    # The board adds the calendar's schedule itself, always current: don't upload an old copy.
    data = without_schedule(data.decode("utf-8")).encode("utf-8")
    if not data.strip():
        sys.exit(f"{path.name} is empty. To delete the notes use: python manage.py esp profile clear")
    if len(data) > PROFILE_MAX:
        sys.exit(f"{path.name} is {len(data)} bytes; the board keeps at most {PROFILE_MAX}. Shorten it.")
    profile_step(board, f"PROFILE BEGIN {len(data)}")
    for i in range(0, len(data), PROFILE_CHUNK):
        b64 = base64.b64encode(data[i:i + PROFILE_CHUNK]).decode("ascii")
        profile_step(board, f"PROFILE DATA {b64}")
    ev = profile_step(board, f"PROFILE END {hashlib.sha256(data).hexdigest()}", timeout=10)
    out(f"Uploaded {path.name}: {ev.get('bytes')} bytes. Sonnet reads it for every reply draft from now on.")
    return True


def without_schedule(text):
    """The notes without their "## My schedule" section (up to the next # or ## heading)."""
    lines, outl, skipping = text.splitlines(keepends=True), [], False
    for line in lines:
        if line.startswith(("# ", "## ")):
            skipping = line.strip().startswith(SCHEDULE_HEADING)
        if not skipping:
            outl.append(line)
    return "".join(outl).rstrip() + "\n" if outl else ""


def with_schedule(text, schedule):
    """The notes with their "## My schedule" section replaced by `schedule` (added at the end if missing)."""
    base = without_schedule(text).rstrip()
    return (base + "\n\n" if base else "") + schedule.rstrip() + "\n"


TRAVEL_FILE = Path(__file__).resolve().parent / "travel.json"
TRAVEL_MAX = 2900  # bytes: the SET line (base64) must fit the board's 4096-byte console line


def travel_setting(path):
    """travel.json as one compact line, checked enough to catch typos before the board sees it."""
    try:
        data = json.loads(Path(path).read_text(encoding="utf-8"))
    except (OSError, ValueError) as e:
        sys.exit(f"Couldn't read {path}: {e}")
    if not isinstance(data, dict):
        sys.exit(f"{path} should hold one JSON object.")
    data = {k: v for k, v in data.items() if not k.startswith("_")}
    for t in data.get("trips", []):
        if not t.get("name") or not t.get("match") or not t.get("weekday"):
            sys.exit(f"{path}: every trip needs \"name\", \"match\" and a \"weekday\" timetable.")
        for day in ("weekday", "saturday", "sunday"):
            for hm in str(t.get(day, "")).replace(",", " ").split():
                if not re.fullmatch(r"\d{1,2}:\d{2}", hm):
                    sys.exit(f"{path}: \"{hm}\" in {day} is not a time like 07:30.")
    text = json.dumps(data, ensure_ascii=False, separators=(",", ":"))
    if len(text.encode("utf-8")) > TRAVEL_MAX:
        sys.exit(f"{path} is too long for the board ({len(text.encode('utf-8'))} bytes, at most {TRAVEL_MAX}): "
                 "shorten the match lists.")
    return text, data


def cmd_travel(board, args):
    if args and args[0] == "off":
        value, data = "off", None
    else:
        path = Path(args[0]) if args else TRAVEL_FILE
        if not path.is_absolute():
            path = TRAVEL_FILE.parent / path
        if not path.is_file():
            sys.exit(f"No {path.name}. Copy travel.example.json to travel.json and change it to your own trips.")
        value, data = travel_setting(path)
    b64 = base64.b64encode(value.encode("utf-8")).decode("ascii")
    ev = board.request(f"SET travel {b64}", {"ok"})
    if not ev or ev.get("evt") != "ok":
        if (ev or {}).get("msg") == "unknown setting":
            sys.exit("This firmware has no travel planning yet. Update it first: python manage.py esp release")
        sys.exit(f"Saving the travel setting failed: {(ev or {}).get('msg', 'no answer')}")
    if data is None:
        out("Travel planning is off: the wake-up is an hour before the first event again.")
    else:
        trips = ", ".join(t["name"] for t in data.get("trips", [])) or "none"
        out(f"Saved: ready {data.get('ready', 60)} min, in town {data.get('local', 10)} min, trips: {trips}.")
    st = board.request("STATUS", {"status"})
    b = (st or {}).get("briefing") or {}
    if b.get("next"):
        out(f"Next wake-up: {b['next']}" + (" (no alarm: nothing needs you up before 12:00)" if b.get("alarm") is False else ""))


def cmd_brief(board):
    ev = board.request("BRIEF", {"ok"})
    if not ev or ev.get("evt") != "ok":
        sys.exit(f"Not started: {(ev or {}).get('msg', 'no answer (firmware 0.7.5 or newer?)')}")
    out("Putting the briefing together (calendar, weather, email) ...")
    for ev in board.events(120):
        if ev.get("evt") == "briefing":
            out(describe(ev))
            return True
        if ev.get("evt") == "error":
            out(describe(ev))
    out("No answer yet; check Discord, or: python manage.py esp watch")
    return False


def cmd_school(board, args):
    sub = args[0] if args else ""
    if sub in ("test", "personal"):
        if len(args) < 3:
            sys.exit(f'python manage.py esp school {sub} "SUBJECT" "TEXT"')
        raw = (args[1] + "\n" + " ".join(args[2:])).encode("utf-8")
        cmd = "SCHOOL TEST " if sub == "test" else "SCHOOL PERSONAL "
        ev = board.request(cmd + base64.b64encode(raw).decode(), {"ok", "error"})
        if not ev or ev.get("evt") != "ok":
            sys.exit(f"Not started: {(ev or {}).get('msg', 'no answer (firmware 0.9.3 or newer?)')}")
        out("Checking it with Sonnet against the "
            + ("Σχολή calendar" if sub == "test" else "Σπίτι and Εργασία calendars") + " ...")
        for ev in board.events(150):
            if ev.get("evt") == "school" and ev.get("did") == "checked":
                n = ev.get("changes", 0)
                out(f"{n} change(s) found among {ev.get('events')} upcoming event(s)"
                    + ("; they're on Discord with Apply / Skip buttons." if n else "."))
                return cmd_school(board, []) if n else True
            if ev.get("evt") == "school" and ev.get("did") == "skipped":
                sys.exit(f"Skipped: {ev.get('why')}")
            if ev.get("evt") == "error" and ev.get("where") == "school":
                sys.exit(f"Problem: {ev.get('msg')}")
        sys.exit("No answer yet; check Discord, or: python manage.py esp watch")
    if sub in ("apply", "skip", "undo"):
        if len(args) < 2 or not args[1].isdigit():
            sys.exit(f"python manage.py esp school {sub} ID   (IDs are shown by: python manage.py esp school)")
        ev = board.request(f"SCHOOL {sub.upper()} {args[1]}", {"ok", "error"})
        if not ev or ev.get("evt") != "ok":
            sys.exit(f"Not done: {(ev or {}).get('msg', 'no answer')}")
        if sub == "skip":
            return out("Skipped.")
        want = "applied" if sub == "apply" else "undone"
        for ev in board.events(60):
            if ev.get("evt") == "school" and ev.get("did") == want:
                return out("Done: the calendar is " + ("changed." if sub == "apply" else "back as it was."))
            if ev.get("evt") == "error" and ev.get("where") == "school":
                sys.exit(f"Problem: {ev.get('msg')}")
        sys.exit("No answer yet; check Discord.")
    ev = board.request("SCHOOL", {"school"})
    items = (ev or {}).get("items")
    if items is None:
        sys.exit("The board didn't answer (firmware 0.8.0 or newer?)")
    if not items:
        return out("No calendar changes from university email yet.")
    state = {"p": "waiting", "a": "applied", "s": "skipped"}
    for it in items:
        out(f"  #{it['id']:>3}  {state.get(it['state'], it['state']):8} {it['text']}")
        if it.get("subject"):
            out(f"        from: {it['subject']}")
    return True


def _when(t):
    return time.strftime("%a %d %b %Y %H:%M", time.localtime(t))


def cmd_say(board, args):
    text = " ".join(args).strip()
    if not text:
        sys.exit('python manage.py esp say "Γεια σου, δοκιμή"')
    ev = board.request("ECHO SAY " + base64.b64encode(text.encode("utf-8")).decode(), {"ok", "error"})
    if not ev or ev.get("evt") != "ok":
        sys.exit(f"Not said: {(ev or {}).get('msg', 'no answer (firmware 0.9.3 or newer?)')}")
    out("Sent to the Echo (through the relay: Azure makes the Greek audio, Voice Monkey plays it) ...")
    for ev in board.events(60):
        if ev.get("evt") == "error" and ev.get("where") == "echo":
            sys.exit(f"Problem: {ev.get('msg')}")
        if ev.get("evt") == "relay_sent":
            break
    st = board.request("STATUS", {"status"}) or {}
    err = (st.get("echo") or {}).get("err")
    out(f"Problem: {err}" if err else "Done. Did the Echo say it?")


def cmd_alarm(board, args):
    if args and args[0] == "stop":
        ev = board.request("ECHO STOP", {"ok", "error"})
        return out("Alarm stopped." if (ev or {}).get("stopped") else "No alarm was ringing.")
    ev = board.request("ECHO ALARM", {"ok", "error"})
    if not ev or ev.get("evt") != "ok":
        sys.exit(f"Not started: {(ev or {}).get('msg', 'no answer (firmware 0.9.3 or newer?)')}")
    out("Writing the briefing; the Echo rings if you're home (press I'm up on Discord, or: esp alarm stop).")
    for ev in board.events(120):
        if ev.get("evt") == "echo" and ev.get("did") == "alarm":
            return out("The alarm is playing.")
        if ev.get("evt") == "briefing":  # sent without the alarm (it comes first when it plays)
            return out("The briefing is on Discord, but no alarm: the board doesn't see you home "
                       "(python manage.py esp status shows Home).")
        if ev.get("evt") == "error" and ev.get("where") in ("echo", "briefing"):
            sys.exit(f"Problem: {ev.get('msg')}")
    out("No alarm: are you home? (python manage.py esp status shows Home)")


def cmd_news(board, args):
    sub = args[0] if args else ""
    if sub == "poll":
        ev = board.request("NEWS POLL", {"ok", "error"})
        if not ev or ev.get("evt") != "ok":
            sys.exit(f"Not started: {(ev or {}).get('msg', 'no answer (firmware 0.9.0 or newer?)')}")
        return out("The board reads the department site now; new posts and exams show up on Discord.")
    if sub == "check":
        if len(args) < 2 or not args[1].isdigit():
            sys.exit("python manage.py esp news check POST_ID   (the number in the post's ?p= link, or from the site's API)")
        ev = board.request(f"NEWS CHECK {args[1]}", {"ok", "error"})
        if not ev or ev.get("evt") != "ok":
            sys.exit(f"Not started: {(ev or {}).get('msg', 'no answer (firmware 0.9.0 or newer?)')}")
        out("Reading the post, then checking it with Sonnet against the Σχολή calendar (a PDF takes a minute or two) ...")
        for ev in board.events(300):
            if ev.get("evt") == "news" and ev.get("did") == "post":
                out(f"Read it ({ev.get('pdfs', 0)} timetable PDF(s) attached).")
            if ev.get("evt") == "school" and ev.get("did") == "checked":
                n = ev.get("changes", 0)
                out(f"{n} change(s) found among {ev.get('events')} upcoming event(s)"
                    + ("; they're on Discord with Apply / Skip buttons." if n else "."))
                return cmd_school(board, []) if n else True
            if ev.get("evt") == "school" and ev.get("did") == "skipped":
                sys.exit(f"Skipped: {ev.get('why')}")
            if ev.get("evt") == "error" and ev.get("where") in ("school", "news"):
                sys.exit(f"Problem: {ev.get('msg')}")
        sys.exit("No answer yet; check Discord, or: python manage.py esp watch")
    ev = board.request("NEWS", {"news"})
    if ev is None or "lately" not in ev:
        sys.exit("The board didn't answer (firmware 0.9.0 or newer?)")
    lately = ev.get("lately") or []
    out("Department site (www.ict.ihu.gr), since the board started:" if lately else
        "No new or edited posts on the department site since the board started.")
    for it in lately:
        out(f"  {_when(it['at'])}  {it['text']}")
    return cmd_exams(board, [], ev)


def cmd_exams(board, args, ev=None):
    if args and args[0] == "set":
        subjects = [a.strip() for a in args[1:] if a.strip()]
        if not subjects or any(";" in a for a in subjects):
            sys.exit('python manage.py esp exams set "Subject" "Subject" ...   (names as on www.ict.ihu.gr/exam_period)')
        raw = ";".join(subjects).encode("utf-8")
        ev = board.request("NEWS EXAMS " + base64.b64encode(raw).decode(), {"ok", "error"})
        if not ev or ev.get("evt") != "ok":
            sys.exit(f"Not saved: {(ev or {}).get('msg', 'no answer (firmware 0.9.0 or newer?)')}")
        out(f"Saved {ev.get('subjects')} subject(s). The board reads the exam page now; each upcoming exam of yours "
            "comes to Discord with Apply / Skip.")
        return True
    if ev is None:
        ev = board.request("NEWS", {"news"})
        if ev is None or "subjects" not in ev:
            sys.exit("The board didn't answer (firmware 0.9.0 or newer?)")
    subs = ev.get("subjects") or []
    if not subs:
        return out('Exam subjects: none yet. Set them with: python manage.py esp exams set "Subject" "Subject" ...')
    out("Exam subjects: " + "; ".join(subs))
    exams = ev.get("exams") or []
    if not exams:
        return out("Exams found: none upcoming on www.ict.ihu.gr/exam_period yet (the board checks every 6 hours).")
    out("Exams proposed on Discord:")
    for e in sorted(exams, key=lambda e: e["start"]):
        out(f"  {_when(e['start'])}-{time.strftime('%H:%M', time.localtime(e['end']))}  {e['subject']}  ({e['room']})"
            + (f"  [#{e['rec']}]" if e.get("rec") else ""))
    return True


def cmd_calendar(board, args):
    before = ((board.request("STATUS", {"status"}) or {}).get("calendar") or {}).get("read_at")
    ev = board.request("CAL REFRESH", {"ok"})
    if not ev or ev.get("evt") != "ok":
        sys.exit(f"Not started: {(ev or {}).get('msg', 'no answer (firmware 0.7.5 or newer?)')}")
    out("Reading the iCloud calendar ...")
    state = None
    deadline = time.time() + 90
    while time.time() < deadline:
        time.sleep(4)
        st = board.request("STATUS", {"status"}) or {}
        c = st.get("calendar") or {}
        state = c.get("state")
        if state == "off":
            sys.exit("The calendar isn't set up: add ICLOUD_EMAIL and ICLOUD_APP_PASSWORD to .env, "
                     "then run: python manage.py esp provision")
        if state in ("auth", "error"):
            sys.exit(f"Couldn't read it: {c.get('err') or state}")
        if state == "ok" and (c.get("read_at", 0) > before if before is not None and "read_at" in c
                              else c.get("age_min") == 0):
            break
    ev = board.request("CAL", {"calendar"})
    note = (ev or {}).get("note", "")
    if not note:
        sys.exit("The board has no schedule yet; try again in a minute.")
    out(note)
    if "--write" in args:
        me = Path(__file__).resolve().parent / "ABOUT_ME.md"
        old = me.read_text(encoding="utf-8") if me.exists() else ""
        me.write_text(with_schedule(old, note), encoding="utf-8")
        out(f"Written to {me.name} (the board keeps its own copy current; esp profile leaves this section out).")
    return True


def run_tool(name, *args, check=True):
    """esptool / espefuse from PlatformIO's package (or the Python module)."""
    exe = TOOLS / f"{name}.exe"
    cmd = [str(exe)] if exe.exists() else [sys.executable, "-m", name]
    r = subprocess.run(cmd + [str(a) for a in args], capture_output=True, text=True, timeout=900)
    if check and r.returncode:
        sys.exit(f"{name} failed:\n" + (r.stderr or r.stdout).strip()[-1500:])
    return r


def board_status(port, wait=45):
    """STATUS from a board that may still be starting up."""
    end = time.time() + wait
    while time.time() < end:
        try:
            board = Board(port)
        except Exception:  # noqa: BLE001 - port busy while the board resets
            time.sleep(2)
            continue
        try:
            ev = board.request("STATUS", {"status"}, timeout=5)
            if ev and ev.get("evt") == "status":
                return ev
        finally:
            board.close()
        time.sleep(2)
    return None


def efuse_summary(port):
    r = run_tool("espefuse", "--port", port, "--chip", "esp32c6", "summary", "--format", "json")
    text = r.stdout
    return json.loads(text[text.index("{"):])


def vault_burn(port, args):
    st = board_status(port)
    if not st or "vault" not in st:
        sys.exit("Flash firmware 0.6.0 or newer first (python manage.py esp flash).")
    if st["vault"] == "on":
        return out("The board already has its key; its saved data is sealed with it.")
    if "--yes" not in args:
        sys.exit("This burns a random 256-bit key into one of the chip's eFuse key blocks, for good: it can't\n"
                 "be read back by any software or undone. Nothing else is locked; USB flashing keeps working.\n"
                 "Run again with --yes to do it.")
    ef = efuse_summary(port)
    purposes = {n: ef[f"KEY_PURPOSE_{n}"]["value"] for n in range(6)}
    if "HMAC_UP" in purposes.values():
        sys.exit(f"A key is already burned (board reports '{st['vault']}'). Nothing done.")
    free = [n for n in range(6) if purposes[n] == "USER" and ef[f"BLOCK_KEY{n}"]["writeable"]
            and set(ef[f"BLOCK_KEY{n}"]["value"].split()) == {"00"}]
    if not free:
        sys.exit("No empty eFuse key block left. Nothing done.")
    n = free[0]
    tmp = Path(tempfile.mkdtemp(prefix="vault-"))
    keyfile = tmp / "k.bin"
    try:
        keyfile.write_bytes(os.urandom(32))  # never shown, deleted right after
        out(f"Burning the key into BLOCK_KEY{n} (purpose HMAC_UP, read- and write-protected) ...")
        run_tool("espefuse", "--port", port, "--chip", "esp32c6", "--do-not-confirm", "burn-key",
                 f"BLOCK_KEY{n}", keyfile, "HMAC_UP")
    finally:
        if keyfile.exists():
            keyfile.write_bytes(b"\0" * 32)
            keyfile.unlink()
        shutil.rmtree(tmp, ignore_errors=True)
    ef = efuse_summary(port)
    blk = ef[f"BLOCK_KEY{n}"]
    out(f"  purpose now {ef[f'KEY_PURPOSE_{n}']['value']}; key readable by software: {blk['readable']}")
    run_tool("esptool", "--port", port, "--chip", "esp32c6", "--after", "hard-reset", "chip-id", check=False)
    st = board_status(port)
    state = (st or {}).get("vault")
    out("  board: " + {"on": "using the key. Next: python manage.py esp vault reseal",
                       "broken": "PROBLEM: the key is there but the board can't use it"}.get(state, f"{state}"))
    return state == "on"


def vault_check(port):
    """Dump the board's storage and look for the secrets in it, in plain text."""
    names = {"ESP_WIFI_PASSWORD": config.env("ESP_WIFI_PASSWORD"),
             "GMAIL_APP_PASSWORD": (config.env("GMAIL_APP_PASSWORD") or "").replace(" ", ""),
             "ESP_ANTHROPIC_API_KEY": config.env("ESP_ANTHROPIC_API_KEY"),
             "RELAY_BOARD_SECRET": config.env("RELAY_BOARD_SECRET"),
             "ICLOUD_APP_PASSWORD": (config.env("ICLOUD_APP_PASSWORD") or "").replace(" ", "").lower(),
             "GMAIL_ADDRESS": config.env("GMAIL_ADDRESS")}
    me = Path(__file__).resolve().parent / "ABOUT_ME.md"
    if me.exists():
        lines = [l.strip() for l in me.read_text(encoding="utf-8").splitlines() if len(l.strip()) > 40]
        for i, l in enumerate(lines[:3]):
            names[f"ABOUT_ME.md line {i + 1}"] = l[:40]
    tmp = Path(tempfile.mkdtemp(prefix="dump-"))
    found = []
    try:
        out("Reading the board's settings and file storage (about 2 minutes) ...")
        dumps = []
        for i, (start, size) in enumerate((NVS_REGION, FILES_REGION)):
            f = tmp / f"r{i}.bin"
            run_tool("esptool", "--port", port, "--chip", "esp32c6", "-b", "460800", "--after", "no-reset",
                     "read-flash", hex(start), hex(size), f)
            dumps.append(f.read_bytes())
            f.unlink()
        run_tool("esptool", "--port", port, "--chip", "esp32c6", "--after", "hard-reset", "chip-id", check=False)
        for label, value in names.items():
            if not value:
                continue
            v = value.encode("utf-8")
            hit = any(v in d for d in dumps)
            found.append(hit)
            out(f"  {label:24} {'FOUND IN PLAIN TEXT' if hit else 'not found (sealed)'}")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    out("All sealed." if found and not any(found) else "Something is still stored unencrypted.")
    return found and not any(found)


def vault_reseal(port):
    st = board_status(port)
    if not st or st.get("vault") != "on":
        sys.exit(f"The board isn't using a key yet ({(st or {}).get('vault')}). Run: python manage.py esp vault burn")
    board = Board(port)
    try:
        ev = board.request("MUTED", {"muted"})
        muted = (ev or {}).get("list", [])
    finally:
        board.close()
    out(f"Wiping the board's saved settings and files ({len(muted)} muted sender(s) will be restored) ...")
    for start, size in (NVS_REGION, FILES_REGION):
        run_tool("esptool", "--port", port, "--chip", "esp32c6", "--after", "no-reset", "erase-region",
                 hex(start), hex(size))
    run_tool("esptool", "--port", port, "--chip", "esp32c6", "--after", "hard-reset", "chip-id", check=False)
    if not board_status(port):
        sys.exit("The board didn't come back after the wipe. Check: python manage.py esp status")
    board = Board(port)
    try:
        cmd_provision(board)
        for addr in muted:
            cmd_mute(board, addr)
        me = Path(__file__).resolve().parent / "ABOUT_ME.md"
        if me.exists():
            cmd_profile(board, [str(me)])
    finally:
        board.close()
    return vault_check(port)


def cmd_vault(port, args):
    sub = args[0] if args else ""
    if sub == "burn":
        return vault_burn(port, args[1:])
    if sub == "reseal":
        return vault_reseal(port)
    if sub == "check":
        return vault_check(port)
    sys.exit("python manage.py esp vault burn --yes | reseal | check")


def main(args):
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")  # Greek subjects on Windows
    except AttributeError:
        pass
    sub = args[0] if args else ""
    if sub == "ports":
        return cmd_ports()
    if sub == "release":
        import release
        return release.main(args[1:])
    if sub not in ("flash", "provision", "status", "watch", "inbox", "muted", "mute", "unmute", "draft", "tidy",
                   "profile", "vault", "brief", "calendar", "school", "news", "exams", "say", "alarm", "travel"):
        return out(__doc__)
    port = find_port()
    if sub == "flash":
        return cmd_flash(port)
    if sub == "vault":
        return cmd_vault(port, args[1:])
    board = Board(port)
    try:
        if sub == "draft":
            return cmd_draft(board, args[1:])
        if sub == "profile":
            return cmd_profile(board, args[1:])
        if sub == "calendar":
            return cmd_calendar(board, args[1:])
        if sub == "school":
            return cmd_school(board, args[1:])
        if sub == "news":
            return cmd_news(board, args[1:])
        if sub == "exams":
            return cmd_exams(board, args[1:])
        if sub == "say":
            return cmd_say(board, args[1:])
        if sub == "alarm":
            return cmd_alarm(board, args[1:])
        if sub == "travel":
            return cmd_travel(board, args[1:])
        if sub in ("mute", "unmute"):
            return cmd_mute(board, args[1] if len(args) > 1 else "", undo=sub == "unmute")
        {"provision": cmd_provision, "status": cmd_status, "watch": cmd_watch, "inbox": cmd_inbox,
         "muted": cmd_muted, "tidy": cmd_tidy, "brief": cmd_brief}[sub](board)
    finally:
        board.close()


if __name__ == "__main__":
    main(sys.argv[1:])
