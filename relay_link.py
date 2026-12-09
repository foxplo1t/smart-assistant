"""The Discord relay on the hosting (code in relay/, setup in relay/README.md).

  python manage.py relay config   write relay/build/config.php from .env, for uploading by hand
  python manage.py relay upload   copy the relay code and config.php to the hosting over SFTP, add the cron line
  python manage.py relay check    ask the live relay whether it's reachable and the board secret matches

.env names (values are never printed):
  DISCORD_BOT_TOKEN, DISCORD_PUBLIC_KEY, DISCORD_APP_ID, DISCORD_USER_ID
  DISCORD_CHANNEL_ID  optional: post in this server channel (the bot must be in the server) instead of DMs
  RELAY_URL           optional, default https://relay.intzirtzis.xyz/relay
  RELAY_BOARD_SECRET  generated into .env by `config`/`upload` if missing; the board gets it later
  RELAY_SFTP_USER     the panel's SFTP user ("<panel user>.<server id>")
  RELAY_SFTP_HOST, RELAY_SFTP_PORT, RELAY_SFTP_KEY   optional, defaults below
"""
import hashlib
import hmac
import json
import re
import secrets
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

import config

BUILD = config.BASE / "relay" / "build"
DEFAULT_URL = "https://relay.intzirtzis.xyz/relay"
SFTP_HOST, SFTP_PORT = "bu-de01.galeniusnodes.com", "2022"
SFTP_KEY = Path.home() / ".ssh" / "galenius_relay_ed25519"
CRON_LINE = "* * * * * php /home/container/relay-app/cron.php >> /home/container/logs/relay-cron.log 2>&1"
# local file -> path on the hosting (relative to /home/container)
CODE_FILES = [("relay/public/send.php", "www/relay/send.php"), ("relay/public/discord.php", "www/relay/discord.php"),
              ("relay/public/poll.php", "www/relay/poll.php"), ("relay/public/say.php", "www/relay/say.php"),
              ("relay/public/call.php", "www/relay/call.php"), ("relay/public/pc.php", "www/relay/pc.php"),
              ("relay/app/lib.php", "relay-app/lib.php"),
              ("relay/app/cron.php", "relay-app/cron.php")]
# uploaded only when present: your own wake-up sound (not in the repo; any MP3 at 48 kbit/s mono 24 kHz)
OPTIONAL_FILES = [("relay/public/alarm.mp3", "www/relay/alarm.mp3")]
FIELDS = [  # config.php key, .env name, pattern
    ("bot_token", "DISCORD_BOT_TOKEN", r"[A-Za-z0-9._\-]{50,100}"),
    ("discord_public_key", "DISCORD_PUBLIC_KEY", r"[0-9a-f]{64}"),
    ("application_id", "DISCORD_APP_ID", r"\d{5,25}"),
    ("owner_user_id", "DISCORD_USER_ID", r"\d{5,25}"),
]
OPTIONAL_FIELDS = [  # the Echo (say.php): Voice Monkey plays, Azure makes the Greek speech
    ("voicemonkey_token", "VOICEMONKEY_TOKEN", r"[A-Za-z0-9._\-]{16,200}"),
    ("voicemonkey_device", "VOICEMONKEY_DEVICE", r"[A-Za-z0-9._\-]{1,100}"),
    ("voicemonkey_music", "VOICEMONKEY_MUSIC_TRIGGER", r"[A-Za-z0-9._\-]{1,100}"),
    ("azure_key", "AZURE_SPEECH_KEY", r"[A-Za-z0-9]{20,120}"),
    ("azure_region", "AZURE_SPEECH_REGION", r"[a-z0-9]{3,30}"),
    ("voice_el", "ECHO_VOICE_EL", r"[A-Za-z]{2}-[A-Z]{2}-[A-Za-z0-9]{2,60}"),
    ("voice_en", "ECHO_VOICE_EN", r"[A-Za-z]{2}-[A-Z]{2}-[A-Za-z0-9]{2,60}"),
    ("alarm_chime", "ECHO_ALARM_CHIME", r"(soundbank|https)://[A-Za-z0-9._/\-]{5,200}"),
]


def out(*a):
    print(*a, flush=True)


def sign(secret, endpoint, body, ts=None):
    """Headers for a board request: HMAC-SHA256 over "<time>\\n<nonce>\\n<endpoint>\\n<body>"."""
    ts = str(int(time.time()) if ts is None else ts)
    nonce = secrets.token_hex(16)
    sig = hmac.new(secret.encode(), f"{ts}\n{nonce}\n{endpoint}\n".encode() + body, hashlib.sha256).hexdigest()
    # Cloudflare's Browser Integrity Check refuses Python's default User-Agent (error 1010).
    return {"X-Board-Time": ts, "X-Board-Nonce": nonce, "X-Board-Sig": sig, "Content-Type": "application/json",
            "User-Agent": "mail-board-pc/1.0 (relay_link.py)"}


def post(url, endpoint, secret, payload, timeout=40):
    """Signed POST to <url>/<endpoint>.php. Returns (status, json-or-None)."""
    body = json.dumps(payload).encode()
    req = urllib.request.Request(f"{url.rstrip('/')}/{endpoint}.php", data=body, headers=sign(secret, endpoint, body))
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, json.loads(r.read() or b"null")
    except urllib.error.HTTPError as e:
        try:
            return e.code, json.loads(e.read() or b"null")
        except ValueError:
            return e.code, None


def php_str(v):
    return "'" + v.replace("\\", "\\\\").replace("'", "\\'") + "'"


def board_secret(create=False):
    s = config.env("RELAY_BOARD_SECRET")
    if s or not create:
        return s
    from dotenv import set_key
    s = secrets.token_hex(32)
    set_key(str(config.BASE / ".env"), "RELAY_BOARD_SECRET", s)
    out("  generated RELAY_BOARD_SECRET and saved it in .env")
    return s


def config_php():
    """The text of config.php, built from .env (exits if a value is missing or malformed)."""
    values, problems = {}, []
    for key, env_name, pattern in FIELDS:
        v = (config.env(env_name) or "").strip()
        if key == "discord_public_key":
            v = v.lower()
        if not v:
            problems.append(f"{env_name} is missing")
        elif not re.fullmatch(pattern, v):
            problems.append(f"{env_name} doesn't look right")
        values[key] = v
    if problems:
        sys.exit("Fix these in .env first (values are never printed):\n  " + "\n  ".join(problems))
    values["board_secret"] = board_secret(create=True)
    lines = ["<?php", "// Generated by `python manage.py relay config`. Contains secrets: never commit or share.",
             "return ["]
    lines += [f"    '{k}' => {php_str(values[k])}," for k in ("board_secret", "bot_token", "discord_public_key",
                                                           "application_id", "owner_user_id")]
    channel = (config.env("DISCORD_CHANNEL_ID") or "").strip()
    if channel:
        if not re.fullmatch(r"\d{5,25}", channel):
            sys.exit("DISCORD_CHANNEL_ID should be the channel's number (Developer Mode > right-click > Copy Channel ID)")
        lines.append(f"    'channel_id' => {php_str(channel)},")
    for key, env_name, pattern in OPTIONAL_FIELDS:
        v = (config.env(env_name) or "").strip()
        if key == "azure_region":
            v = v.lower()
        if not v:
            continue
        if not re.fullmatch(pattern, v):
            sys.exit(f"{env_name} in .env doesn't look right (it isn't printed).")
        lines.append(f"    '{key}' => {php_str(v)},")
    lines += ["];", ""]
    return "\n".join(lines)


def cmd_config():
    text = config_php()
    BUILD.mkdir(parents=True, exist_ok=True)
    path = BUILD / "config.php"
    path.write_text(text, encoding="utf-8")
    out(f"Wrote {path.relative_to(config.BASE)}  (contains secrets)")
    out("Upload it to /home/container/relay-app/config.php on Website II, then delete the local copy.")


def sftp(batch, user, check=True):
    """Run OpenSSH sftp with a batch of commands. Returns its output."""
    key = Path(config.env("RELAY_SFTP_KEY") or SFTP_KEY)
    if not key.exists():
        sys.exit(f"No SSH key at {key}. Create one and add its .pub in the panel under Account -> SSH Keys.")
    host, port = config.env("RELAY_SFTP_HOST") or SFTP_HOST, config.env("RELAY_SFTP_PORT") or SFTP_PORT
    r = subprocess.run(["sftp", "-b", "-", "-i", str(key), "-P", str(port), "-o", "BatchMode=yes",
                        "-o", "IdentitiesOnly=yes", "-o", "StrictHostKeyChecking=accept-new", f"{user}@{host}"],
                       input=batch, capture_output=True, text=True, timeout=180)
    if check and r.returncode != 0:
        sys.exit("SFTP failed:\n" + (r.stderr or r.stdout).strip()[-1500:])
    return r


def q(path):
    return '"' + str(path).replace("\\", "/") + '"'


def cmd_upload():
    user = config.env("RELAY_SFTP_USER")
    if not user:
        sys.exit("Add RELAY_SFTP_USER to .env (the panel's SFTP user, like name.b1b2a5d2).")
    for local, _ in CODE_FILES:
        if not (config.BASE / local).exists():
            sys.exit(f"Missing {local}")
    files = CODE_FILES + [f for f in OPTIONAL_FILES if (config.BASE / f[0]).exists()]
    text = config_php()  # checks .env before anything is sent
    tmp = Path(tempfile.mkdtemp(prefix="relay-"))
    try:
        cfg = tmp / "config.php"
        cfg.write_text(text, encoding="utf-8")
        crontab = tmp / "crontab"
        got = sftp(f"get crontab {q(crontab)}\n", user, check=False)
        cron_text = crontab.read_text(encoding="utf-8") if got.returncode == 0 and crontab.exists() else ""
        add_cron = CRON_LINE not in cron_text
        if add_cron:
            cron_text = cron_text.rstrip("\n") + ("\n" if cron_text.strip() else "") + CRON_LINE + "\n"
            crontab.write_text(cron_text, encoding="utf-8", newline="\n")
        batch = ["-mkdir www/relay", "-mkdir relay-app"]
        batch += [f"put {q(config.BASE / local)} {remote}" for local, remote in files]
        batch += [f"put {q(cfg)} relay-app/config.php", "-chmod 600 relay-app/config.php"]
        if add_cron:
            batch.append(f"put {q(crontab)} crontab")
        sftp("\n".join(batch) + "\n", user)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)  # the secrets never stay on disk here
    for _, remote in files:
        out(f"  uploaded {remote}")
    out("  uploaded relay-app/config.php (secrets; built in a temp folder, already deleted)")
    out("  added the relay line to crontab: restart the server once so cron picks it up" if add_cron
        else "  crontab already has the relay line")
    stale = BUILD / "config.php"
    if stale.exists():
        stale.unlink()
        out("  deleted the old local relay/build/config.php")


def cmd_check():
    url = config.env("RELAY_URL") or DEFAULT_URL
    secret = board_secret()
    if not secret:
        sys.exit("No RELAY_BOARD_SECRET in .env yet. Run: python manage.py relay config")
    out(f"Checking {url} ...")
    try:
        status, j = post(url, "poll", secret, {"probe": True}, timeout=20)
    except (urllib.error.URLError, OSError) as e:
        sys.exit(f"Can't reach the relay: {getattr(e, 'reason', e)}")
    if status == 401 and j and "clock" in str(j.get("error")):
        sys.exit("The relay says this PC's clock is more than 5 minutes off.")
    if status == 401:
        sys.exit("The relay rejected the secret. Upload the config again: python manage.py relay upload")
    if status != 200 or not (j or {}).get("probe"):
        sys.exit(f"Unexpected answer (HTTP {status}): {j}")
    out(f"  relay {j.get('version')} reachable, board secret matches")
    if not j.get("sodium"):
        out("  WARNING: PHP's sodium extension is missing on the hosting; Discord button presses will fail")
    seen = j.get("board_last_seen") or 0
    out("  board: never connected yet" if not seen else f"  board: last seen {int(j['now'] - seen)} s ago")
    out(f"  waiting for the board: {j.get('queued')} event(s)")


def main(args):
    sub = args[0] if args else ""
    if sub == "config":
        return cmd_config()
    if sub == "check":
        return cmd_check()
    if sub == "upload":
        return cmd_upload()
    out(__doc__)


if __name__ == "__main__":
    main(sys.argv[1:])
