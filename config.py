"""Shared configuration, paths and secret-masking logger."""
import logging
import logging.handlers
import os
import re
import time
from datetime import datetime
from pathlib import Path

from dotenv import load_dotenv

BASE = Path(__file__).resolve().parent
load_dotenv(BASE / ".env", override=True)

# Test runs point these somewhere else (tests/sim_test.py); normal runs never set them.
STATE = Path(os.getenv("CALLME_STATE_DIR") or BASE / "state")
LOGS = BASE / "logs"
LOG_FILE = Path(os.getenv("CALLME_LOG_FILE") or BASE / "calls.log")
DRY_RUN = os.getenv("CALLME_DRY_RUN") == "1"  # fake Twilio: no real calls are placed
STATE.mkdir(parents=True, exist_ok=True)
LOGS.mkdir(exist_ok=True)


def env(name, default=None):
    v = os.getenv("CALLME_OVERRIDE_" + name) or os.getenv(name)
    return v.strip() if v and v.strip() else default


def _bool(name, default):
    return env(name, default).lower() in ("1", "true", "yes", "on")


PROVIDER = (env("PROVIDER", "twilio") or "twilio").lower()  # twilio | telnyx
TWILIO_ACCOUNT_SID = env("TWILIO_ACCOUNT_SID")
TWILIO_AUTH_TOKEN = env("TWILIO_AUTH_TOKEN")
TWILIO_FROM_NUMBER = env("TWILIO_FROM_NUMBER")
TELNYX_API_KEY = env("TELNYX_API_KEY")
TELNYX_APP_ID = env("TELNYX_APP_ID")  # TeXML application (created by telnyx_setup.py)
TELNYX_FROM_NUMBER = env("TELNYX_FROM_NUMBER")  # your Greek Telnyx number
TELNYX_PUBLIC_KEY = env("TELNYX_PUBLIC_KEY")  # Portal > Keys & Credentials > Public Key (webhook signing)
TELNYX_ACCOUNT_SID = env("TELNYX_ACCOUNT_SID")  # optional: lets the server poll call status
FROM_NUMBER = TELNYX_FROM_NUMBER if PROVIDER == "telnyx" else TWILIO_FROM_NUMBER
MY_PHONE_NUMBER = env("MY_PHONE_NUMBER")
IDLE_MINUTES = float(env("IDLE_MINUTES_BEFORE_CALL", "5"))
RETRY_MINUTES = float(env("RETRY_MINUTES", "10"))
# Voices / speech models are named differently per provider; a value meant for the other one is ignored.
_tv, _sm = env("TTS_VOICE"), env("SPEECH_MODEL")
if PROVIDER == "telnyx":
    # TELNYX_TTS_VOICE wins (e.g. Azure.en-GB-RyanNeural), so TTS_VOICE can keep a Twilio voice.
    _tv = env("TELNYX_TTS_VOICE") or (_tv if _tv and not _tv.startswith("Google.") else None)
    TTS_VOICE = _tv or "Polly.Arthur-Neural"  # British male
    SPEECH_MODEL = _sm if _sm and "/" in _sm else "deepgram/nova-3"
else:
    TTS_VOICE = _tv or "Google.en-GB-Chirp3-HD-Charon"  # natural British male
    SPEECH_MODEL = _sm if _sm and "/" not in _sm else "deepgram_nova-3"
# Greek words in what the call says (a Greek answer read back) are spoken by this voice; the English
# voice read them with an English accent. Empty = the main voice says everything.
GREEK_VOICE = env("GREEK_TTS_VOICE", "Azure.el-GR-NestorasNeural" if PROVIDER == "telnyx" else "")
SPEECH_LANGUAGE = env("SPEECH_LANGUAGE", "en-US")
if PROVIDER == "telnyx":  # Deepgram nova-3 "multi": English and Greek in the same call (Twilio has no such value)
    SPEECH_LANGUAGE = env("TELNYX_SPEECH_LANGUAGE", "multi")
LISTEN_SECONDS = int(env("LISTEN_SECONDS", "7"))  # silence before "didn't catch that"
RING_SECONDS = int(env("RING_SECONDS", "20"))  # stop ringing before voicemail picks up
PORT = int(env("PORT", "8765"))
SUMMARIZER = env("SUMMARIZER", "claude").lower()
# Answering-machine detection listens for up to 6 s after you pick up before the voice starts.
# RING_SECONDS already hangs up before voicemail, so it's off unless asked for.
MACHINE_DETECTION = _bool("MACHINE_DETECTION", "false")
# Only call if you've also been away from the keyboard/mouse for the grace period.
AWAY_CHECK = _bool("CALL_ONLY_WHEN_AWAY_FROM_PC", "true")
# e.g. "23-08": never call between 23:00 and 08:00 (local time). Empty = call any time. The morning
# part ends early once you're up: a message to Claude (from any device) or use of this PC since
# AWAKE_FROM (04:00). Never later than the end given.
QUIET_HOURS = env("QUIET_HOURS", "")
AWAKE_FROM_MIN = 4 * 60
# Safety cap against runaway call loops.
MAX_CALLS_PER_HOUR = int(env("MAX_CALLS_PER_HOUR", "8"))
# Home alerts from the board (its Wi-Fi watch): this server collects them from the relay and phones.
ALERT_CALLS = env("ALERT_CALLS", "true").lower() not in ("0", "false", "no", "off")
# Tell your voicemail from you on the PC (voicemail.py): hang up on it and call again later.
VOICEMAIL_DETECT = env("VOICEMAIL_DETECT", "true").lower() not in ("0", "false", "no", "off")
# A call you didn't answer (or that reached your voicemail) is posted on Discord through the relay.
MISSED_CALL_DISCORD = env("MISSED_CALL_DISCORD", "true").lower() not in ("0", "false", "no", "off")
# After you send a message from another device (e.g. the Claude app on your phone), don't call for
# this many minutes, unless you're back at the PC. 0 = off.
REMOTE_QUIET_MINUTES = float(env("NO_CALLS_AFTER_PHONE_APP_MINUTES", "30"))
# If another session will need you within this many seconds, wait for it and make it one call.
BATCH_SECONDS = float(env("BATCH_SECONDS", "60"))

PUBLIC_URL_FILE = STATE / "public_url"
TOKEN_FILE = STATE / "local_token"
CONSOLE_PID_FILE = STATE / "console.pid"
DISABLED_FILE = STATE / "disabled"
SNOOZE_FILE = STATE / "snooze_until"


def public_url():
    try:
        return PUBLIC_URL_FILE.read_text().strip().rstrip("/")
    except FileNotFoundError:
        return ""


def local_token():
    try:
        return TOKEN_FILE.read_text().strip()
    except FileNotFoundError:
        return ""


def missing_provider():
    if PROVIDER == "telnyx":
        names = ["TELNYX_API_KEY", "TELNYX_APP_ID", "TELNYX_FROM_NUMBER", "MY_PHONE_NUMBER"]
    else:
        names = ["TWILIO_ACCOUNT_SID", "TWILIO_AUTH_TOKEN", "TWILIO_FROM_NUMBER", "MY_PHONE_NUMBER"]
    return [n for n in names if not env(n)]


missing_twilio = missing_provider  # old name


def snoozed_until():
    try:
        t = float(SNOOZE_FILE.read_text().strip())
        return t if t > time.time() else 0.0
    except (FileNotFoundError, ValueError):
        return 0.0


def in_quiet_hours(now=None, last_active=0.0, hours=None):
    """Inside the quiet hours, unless it's the morning part (from AWAKE_FROM to the end) and you've
    been active since AWAKE_FROM today (last_active: unix time of your last message or PC use)."""
    m = re.fullmatch(r"\s*(\d{1,2})(?::(\d{2}))?\s*-\s*(\d{1,2})(?::(\d{2}))?\s*",
                     QUIET_HOURS if hours is None else hours or "")
    if not m:
        return False
    now = now or datetime.now()
    start = int(m.group(1)) * 60 + int(m.group(2) or 0)
    end = int(m.group(3)) * 60 + int(m.group(4) or 0)
    cur = now.hour * 60 + now.minute
    quiet = start <= cur < end if start <= end else (cur >= start or cur < end)
    if quiet and AWAKE_FROM_MIN <= cur < end and last_active:
        since = now.replace(hour=AWAKE_FROM_MIN // 60, minute=AWAKE_FROM_MIN % 60, second=0, microsecond=0)
        if last_active >= since.timestamp():
            return False  # you're already up
    return quiet


def calls_paused(last_active=0.0):
    """Reason calls are currently not allowed, or '' if they are. last_active: see in_quiet_hours."""
    if DISABLED_FILE.exists():
        return "turned off"
    if snoozed_until():
        return "snoozed until " + datetime.fromtimestamp(snoozed_until()).strftime("%H:%M")
    if in_quiet_hours(last_active=last_active):
        return f"quiet hours ({QUIET_HOURS})"
    return ""


def pc_idle_seconds():
    """Seconds since the last keyboard/mouse input on this PC (Windows)."""
    import ctypes

    class LASTINPUTINFO(ctypes.Structure):
        _fields_ = [("cbSize", ctypes.c_uint), ("dwTime", ctypes.c_uint)]

    lii = LASTINPUTINFO(ctypes.sizeof(LASTINPUTINFO), 0)
    if not ctypes.windll.user32.GetLastInputInfo(ctypes.byref(lii)):
        return 0.0
    return ((ctypes.windll.kernel32.GetTickCount() - lii.dwTime) & 0xFFFFFFFF) / 1000.0


def clean_env(extra=None):
    """Environment without variables inherited from a parent Claude Code session (e.g. when
    start.sh is run from inside Claude), which would otherwise turn off transcript saving."""
    e = {k: v for k, v in os.environ.items()
         if not (k.startswith(("CLAUDE_", "CLAUDECODE")) or k == "ANTHROPIC_BASE_URL")}
    e.update(extra or {})
    return e


# ---------- masking ----------
_PHONE = re.compile(r"(?<![\w.])\+?\d[\d \-]{6,}\d(?![\w.])")
_SID = re.compile(r"\b(AC|SK|PN)[0-9a-fA-F]{32}\b")


def mask(text):
    s = str(text)
    for secret in (TWILIO_AUTH_TOKEN, TELNYX_API_KEY):
        if secret:
            s = s.replace(secret, "****")
    s = re.sub(r"KEY[0-9A-F]{20,}_[\w-]+", "KEY****", s)
    s = _SID.sub(lambda m: m.group(0)[:4] + "****" + m.group(0)[-4:], s)

    def _m(m):
        digits = re.sub(r"\D", "", m.group(0))
        if len(digits) < 8:
            return m.group(0)
        plus = "+" if m.group(0).startswith("+") else ""
        return plus + digits[:4] + "****" + digits[-3:]

    return _PHONE.sub(_m, s)


class _MaskFilter(logging.Filter):
    def filter(self, record):
        record.msg = mask(record.getMessage())
        record.args = ()
        return True


def get_logger(name="callme"):
    logger = logging.getLogger(name)
    if logger.handlers:
        return logger
    logger.setLevel(logging.INFO)
    fmt = logging.Formatter("%(asctime)s %(levelname)s %(message)s")
    fh = logging.handlers.RotatingFileHandler(LOG_FILE, maxBytes=1_000_000, backupCount=3, encoding="utf-8")
    for h in (fh, logging.StreamHandler()):
        h.setFormatter(fmt)
        h.addFilter(_MaskFilter())
        logger.addHandler(h)
    return logger
