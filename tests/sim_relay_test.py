"""Runs the PHP relay (relay/) locally against a fake board and a fake Discord.

    python tests/sim_relay_test.py

Needs PHP 8.1+ with the sodium extension (PHP env var, PATH, or winget's PHP.PHP.NTS.8.3),
and PyNaCl for Discord-style Ed25519 signatures.
"""
import glob
import hashlib
import json
import os
import shutil
import socket
import re
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from nacl.signing import SigningKey

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
import relay_link  # noqa: E402

SECRET = "b" * 64
APP_ID, OWNER, STRANGER = "111111111111", "222222222222", "333333333333"
CHANNEL = "444444444444"
GRAVATAR_USER = "known@uni.gr"  # the fake Gravatar has a picture only for this address
DISCORD_KEY = SigningKey.generate()


def find_php():
    cands = [os.environ.get("PHP"), shutil.which("php")]
    cands += glob.glob(os.path.expandvars(r"%LOCALAPPDATA%\Microsoft\WinGet\Packages\PHP.PHP*\php.exe"))
    for c in cands:
        if c and os.path.exists(c):
            return c
    sys.exit("PHP not found (set PHP=path\\to\\php.exe)")


PHP = find_php()
PHP_ARGS = [PHP, "-n", "-d", f"extension_dir={Path(PHP).parent / 'ext'}", "-d", "extension=sodium",
            "-d", "display_errors=stderr", "-d", "log_errors=0", "-d", "error_reporting=-1"]


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


# ---- fake Discord ------------------------------------------------------------

class FakeDiscord:
    def __init__(self):
        self.requests, self.fail, self.next_id = [], False, 5000
        fake = self

        class H(BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def _handle(self):
                n = int(self.headers.get("Content-Length") or 0)
                raw = self.rfile.read(n)
                if self.path == "/tts":  # Azure speech: SSML in, MP3 out
                    fake.requests.append({"method": "POST", "path": self.path, "ssml": raw.decode("utf-8"),
                                          "key": self.headers.get("Ocp-Apim-Subscription-Key"), "json": None,
                                          "auth": None})
                    data = b"ID3" + bytes(500)
                    self.send_response(500 if fake.fail else 200)
                    self.send_header("Content-Type", "audio/mpeg")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                    return
                body = json.loads(raw or b"null")
                if self.path in ("/vm", "/vmtrigger"):  # Voice Monkey: announce, trigger
                    fake.requests.append({"method": "POST", "path": self.path, "json": body, "auth": None})
                    return self._send(200, {"success": True, "data": "OK"})
                if self.command == "HEAD" and self.path.startswith("/avatar/"):
                    fake.requests.append({"method": "HEAD", "path": self.path, "json": None, "auth": None})
                    known = hashlib.sha256(GRAVATAR_USER.encode()).hexdigest()
                    self.send_response(200 if self.path.split("/")[2].split("?")[0] == known else 404)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                fake.requests.append({"method": self.command, "path": self.path, "json": body,
                                      "auth": self.headers.get("Authorization")})
                if fake.fail:
                    return self._send(500, {"message": "boom"})
                if self.path == "/api/v10/users/@me/channels":
                    return self._send(200, {"id": "900"})
                if self.path in ("/api/v10/channels/900/messages", f"/api/v10/channels/{CHANNEL}/messages"):
                    fake.next_id += 1
                    return self._send(200, {"id": str(fake.next_id)})
                if self.command == "PATCH" and "/messages/" in self.path:
                    known = int(self.path.rsplit("/", 1)[1]) <= fake.next_id
                    return self._send(200 if known else 404, {"id": self.path.rsplit("/", 1)[1]})
                if self.path == f"/api/v10/applications/{APP_ID}/commands":
                    return self._send(200, body)
                self._send(404, {"message": "unknown"})

            do_POST = do_PUT = do_HEAD = do_PATCH = _handle

            def _send(self, code, obj):
                data = json.dumps(obj).encode()
                self.send_response(code)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), H)
        self.url = f"http://127.0.0.1:{self.server.server_address[1]}/api/v10"
        self.gravatar = f"http://127.0.0.1:{self.server.server_address[1]}/avatar"
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def messages(self):
        return [r for r in self.requests if r["path"].endswith("/messages")]


# ---- the relay, laid out as on the hosting -------------------------------------

class Relay:
    def __init__(self, discord):
        self.dir = Path(tempfile.mkdtemp(prefix="relay-test-"))
        www, app = self.dir / "www" / "relay", self.dir / "relay-app"
        www.mkdir(parents=True)
        app.mkdir()
        for f in (ROOT / "relay" / "public").glob("*.php"):
            shutil.copy(f, www)
        for f in ("lib.php", "cron.php"):
            shutil.copy(ROOT / "relay" / "app" / f, app)
        (app / "config.php").write_text(
            "<?php return " + json.dumps({
                "board_secret": SECRET, "bot_token": "test-token",
                "discord_public_key": DISCORD_KEY.verify_key.encode().hex(),
                "application_id": APP_ID, "owner_user_id": OWNER,
                "discord_api": discord.url, "poll_wait": 5, "offline_after": 600, "gravatar": discord.gravatar,
            }).replace("{", "[").replace("}", "]").replace('":', '" =>') + ";")
        self.app = app
        self.logs = []
        self.servers = [self._serve() for _ in range(2)]  # two, so a long poll and a button press can overlap
        self.url = self.servers[0]

    def _serve(self):
        port = free_port()
        log = open(self.dir / f"php-{port}.log", "w")
        p = subprocess.Popen(PHP_ARGS + ["-S", f"127.0.0.1:{port}", "-t", str(self.dir / "www")],
                             stdout=log, stderr=log)
        self.logs.append((p, log))
        url = f"http://127.0.0.1:{port}/relay"
        for _ in range(50):
            try:
                socket.create_connection(("127.0.0.1", port), 0.2).close()
                return url
            except OSError:
                time.sleep(0.1)
        raise RuntimeError("php -S did not start")

    def state(self):
        return json.loads((self.app / "data" / "state.json").read_text())

    def set_state(self, **kw):
        s = self.state()
        s.update(kw)
        (self.app / "data" / "state.json").write_text(json.dumps(s))

    def cron(self):
        r = subprocess.run(PHP_ARGS + [str(self.app / "cron.php")], capture_output=True, text=True, timeout=30)
        assert r.returncode == 0, r.stderr
        return r.stdout

    def stop(self):
        for p, log in self.logs:
            p.kill()
            log.close()
        shutil.rmtree(self.dir, ignore_errors=True)


def http(url, body=b"", headers=None, method="POST"):
    req = urllib.request.Request(url, data=body if method == "POST" else None, headers=headers or {}, method=method)
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return r.status, json.loads(r.read() or b"null")
    except urllib.error.HTTPError as e:
        raw = e.read()
        try:
            return e.code, json.loads(raw or b"null")
        except ValueError:
            return e.code, raw.decode(errors="replace")


def board(relay, endpoint, payload, ts=None, secret=SECRET, url=None):
    body = json.dumps(payload).encode()
    return http(f"{url or relay.url}/{endpoint}.php", body, relay_link.sign(secret, endpoint, body, ts))


_iid = [10 ** 15]


def interaction(relay, payload, ts=None, key=DISCORD_KEY, url=None):
    payload = {"application_id": APP_ID, **payload}
    if "id" not in payload:
        _iid[0] += 1
        payload["id"] = str(_iid[0])
    body = json.dumps(payload).encode()
    ts = str(int(time.time()) if ts is None else ts)
    sig = key.sign(ts.encode() + body).signature.hex()
    return http(f"{url or relay.url}/discord.php", body,
                {"X-Signature-Ed25519": sig, "X-Signature-Timestamp": ts, "Content-Type": "application/json"})


def press(relay, custom_id, user=OWNER, **kw):
    return interaction(relay, {"type": 3, "user": {"id": user}, "data": {"custom_id": custom_id},
                               "message": {"id": "777", "components": [{"type": 1, "components": [
                                   {"type": 2, "custom_id": custom_id, "label": "Edit the draft"}]}]}}, **kw)


# ---- tests -------------------------------------------------------------------------

def test_edit_keeps_the_rest_and_drops_buttons(r, d):
    st, j = board(r, "send", {"id": "dfeed0001", "title": "Reply draft", "color": "green",
                              "lines": ["Saved in Gmail Drafts."], "quote": "Hi Maria,\nThursday works.",
                              "sender": {"name": "Maria", "email": "maria@uni.gr"},
                              "fields": [{"name": "Subject", "value": "Re: Meeting"}],
                              "buttons": [{"id": "send:feed0001", "label": "Send", "style": "primary"}]})
    assert st == 200, j
    msg_id = j["msg"]
    st, j = board(r, "send", {"id": "dfeed0001", "edit": True, "title": "Reply sent", "color": "green",
                              "lines": ["Sent at 10:00."], "buttons": []})
    assert st == 200 and j.get("edited"), j
    req = d.requests[-1]
    assert req["method"] == "PATCH" and req["path"].endswith(f"/messages/{msg_id}"), req
    e = req["json"]["embeds"][0]
    assert e["title"] == "Reply sent" and "Sent at 10" in e["description"], e
    assert "> Hi Maria," in e["description"], e  # the draft text stays
    assert e["fields"][0]["name"] == "Subject" and "Meeting" in e["fields"][0]["value"], e
    assert e["author"]["name"].startswith("Maria"), e
    assert req["json"]["components"] == [], req["json"]
    assert "content" not in req["json"]  # no new mention on an edit
    # drop the quote
    st, j = board(r, "send", {"id": "dfeed0001", "edit": True, "title": "Reply draft (replaced)",
                              "lines": ["Replaced."], "quote": "", "color": "grey"})
    assert st == 200 and j.get("edited"), j
    assert ">" not in d.requests[-1]["json"]["embeds"][0]["description"]


def test_edit_of_unknown_message_is_skipped(r, d):
    n = len(d.requests)
    st, j = board(r, "send", {"id": "dnever0001", "edit": True, "title": "x", "lines": ["y"]})
    assert st == 200 and j.get("gone"), j
    assert len(d.requests) == n  # nothing sent to Discord
    # messages without buttons aren't kept for editing
    board(r, "send", {"id": "plain1", "title": "Hello", "lines": ["no buttons"]})
    st, j = board(r, "send", {"id": "plain1", "edit": True, "title": "x", "lines": ["y"]})
    assert j.get("gone"), j


def test_tidy_command(r, d):
    drain(r)
    st, j = interaction(r, {"type": 2, "user": {"id": OWNER}, "data": {"name": "tidy"}})
    assert st == 200 and "Tidying" in j["data"]["content"], j
    ev = drain(r)
    assert ev and ev[-1]["type"] == "command" and ev[-1]["name"] == "tidy", ev


def test_send_escapes_email_text_and_adds_buttons(r, d):
    st, j = board(r, "send", {"id": "m1", "title": "Urgent email", "color": "red",
                              "lines": ["From: Eve <eve@x.com>", "**Pay now** [click](http://evil.example) <@123> @everyone"],
                              "buttons": [{"id": "draft:42", "label": "Draft reply", "style": "primary"},
                                          {"id": "mute:42", "label": "Mute sender"}]})
    assert st == 200 and j["ok"], j
    msg = d.messages()[-1]["json"]
    e = msg["embeds"][0]
    text = e["description"]
    assert e["title"] == "Urgent email" and e["color"] == 0xED4245, e
    assert "\\*\\*Pay now\\*\\*" in text and "\\[click\\]\\(http\\://evil.example\\)" in text, text
    assert "\\<\\@123\\>" in text and "\\@everyone" in text, text
    # the owner is mentioned outside the embed, and only the owner can be pinged
    assert msg["content"] == f"<@{OWNER}>" and msg["allowed_mentions"] == {"users": [OWNER]}, msg
    assert "flags" not in msg  # flag 4 would hide the embed
    assert [b["custom_id"] for b in msg["components"][0]["components"]] == ["draft:42", "mute:42"]
    assert d.messages()[-1]["auth"] == "Bot test-token"


def test_department_post_card(r, d):
    link = "https://www.ict.ihu.gr/%ce%b5%cf%85%ce%ba%ce%b1%ce%b9%cf%81%ce%af%ce%b5%cf%82/"
    st, j = board(r, "send", {"id": "n9-ab", "title": "Ευκαιρίες Καριέρας", "lines": ["Short preview."],
                              "color": "teal", "silent": True, "url": link, "time": "2026-12-11T06:48:00Z",
                              "source": {"name": "New on ict.ihu.gr", "url": "https://www.ict.ihu.gr/"},
                              "buttons": [{"url": link, "label": "Open the post"}]})
    assert st == 200 and j["ok"], j
    msg = d.messages()[-1]["json"]
    e = msg["embeds"][0]
    assert e["url"] == link and e["timestamp"] == "2026-12-11T06:48:00Z" and e["color"] == 0x1ABC9C, e
    assert e["author"] == {"name": "New on ict.ihu.gr", "url": "https://www.ict.ihu.gr/"}, e
    assert link not in e["description"], e
    assert msg["components"][0]["components"] == [{"type": 2, "style": 5, "label": "Open the post", "url": link}]
    # Only https addresses: anything else is left off, and a bad link button is refused.
    st, j = board(r, "send", {"id": "n10-ab", "title": "T", "lines": ["x"], "url": "javascript:alert(1)",
                              "time": "2099-01-01T00:00:00Z"})
    e = d.messages()[-1]["json"]["embeds"][0]
    assert st == 200 and "url" not in e and e["timestamp"] != "2099-01-01T00:00:00Z", e
    st, j = board(r, "send", {"id": "n11-ab", "title": "T", "lines": ["x"],
                              "buttons": [{"url": "http://plain.example/", "label": "Open"}]})
    assert st == 400, j


def test_silent_message_pings_nobody(r, d):
    st, j = board(r, "send", {"id": "s1", "title": "Email summary, 18:00", "lines": ["3 emails"], "silent": True})
    assert st == 200 and j["ok"], j
    msg = d.messages()[-1]["json"]
    assert "content" not in msg and msg["allowed_mentions"] == {"parse": []} and msg["flags"] == 4096, msg


def test_sender_picture_fields_and_channel(r, d):
    cfg = r.app / "config.php"
    original = cfg.read_text()
    try:
        cfg.write_text(original.replace('"owner_user_id"', f'"channel_id" => "{CHANNEL}", "owner_user_id"'))
        st, _ = board(r, "send", {"id": "u77", "title": "Urgent email", "lines": ["Exam moved to today"],
                                  "sender": {"name": "Prof *X*", "email": "Known@Uni.gr"},
                                  "fields": [{"name": "Subject", "value": "Exam_1 moved"}, {"name": "", "value": "x"}]})
        assert st == 200
        m = d.messages()[-1]
        assert m["path"].endswith(f"/channels/{CHANNEL}/messages"), m["path"]
        e = m["json"]["embeds"][0]
        assert e["author"]["name"] == "Prof *X* · known@uni.gr", e["author"]  # author text isn't markdown
        known = hashlib.sha256(b"known@uni.gr").hexdigest()
        assert e["author"]["icon_url"] == f"{d.gravatar}/{known}?s=128", e["author"]
        assert e["fields"] == [{"name": "Subject", "value": "Exam\\_1 moved", "inline": False}], e["fields"]
        assert e["color"] == 0xED4245 and e["timestamp"].endswith("Z")
        # no Gravatar: the domain's logo; the lookup is remembered
        heads = len([q for q in d.requests if q["method"] == "HEAD"])
        for i in (1, 2):
            board(r, "send", {"id": f"k8{i}", "title": "Draft saved", "sender": {"email": "maria@company.gr"}})
        e = d.messages()[-1]["json"]["embeds"][0]
        assert e["author"] == {"name": "maria@company.gr",
                               "icon_url": "https://www.google.com/s2/favicons?sz=128&domain=company.gr"}, e
        assert len([q for q in d.requests if q["method"] == "HEAD"]) == heads + 1
        assert e["color"] == 0x99AAB5
        # a bad address gets no author line at all
        board(r, "send", {"id": "k83", "title": "x", "sender": {"email": "a b@x.gr\r\nBcc: y"}})
        assert "author" not in d.messages()[-1]["json"]["embeds"][0]
    finally:
        cfg.write_text(original)


def test_draft_text_as_quote(r, d):
    st, _ = board(r, "send", {"id": "dq1", "title": "Reply draft", "lines": ["Saved in Gmail Drafts."],
                              "quote": "Hi Maria,\r\n\r\nThursday *works*. <@1>\n\n\nBest", "color": "green",
                              "buttons": [{"id": "send:ab12cd34", "label": "Send", "style": "primary"}]})
    assert st == 200
    e = d.messages()[-1]["json"]["embeds"][0]
    assert e["description"] == ("Saved in Gmail Drafts.\n> Hi Maria,\n> \u200b\n> Thursday \\*works\\*. \\<\\@1\\>\n"
                                "> \u200b\n> \u200b\n> Best"), repr(e["description"])
    assert e["color"] == 0x57F287


def test_new_owner_gets_a_new_dm_channel(r, d):
    assert board(r, "send", {"id": "o1", "title": "to the first owner"})[0] == 200
    cfg = r.app / "config.php"
    original = cfg.read_text()
    try:
        cfg.write_text(original.replace(f'"{OWNER}"', '"555555555555555555"'))
        assert board(r, "send", {"id": "o2", "title": "to the new owner"})[0] == 200
        opened = [x["json"]["recipient_id"] for x in d.requests if x["path"].endswith("/users/@me/channels")]
        assert opened[-1] == "555555555555555555", opened
        assert r.state()["dm_owner"] == "555555555555555555"
    finally:
        cfg.write_text(original)
        r.set_state(dm_channel=None, dm_owner=None)


def test_send_same_id_twice_posts_once(r, d):
    before = len(d.messages())
    assert board(r, "send", {"id": "m2", "title": "Summary", "lines": ["a"]})[0] == 200
    st, j = board(r, "send", {"id": "m2", "title": "Summary", "lines": ["a"]})
    assert st == 200 and j.get("duplicate"), j
    assert len(d.messages()) == before + 1


def test_board_auth(r, d):
    assert board(r, "send", {"id": "x", "title": "t"}, secret="c" * 64)[0] == 401
    assert board(r, "send", {"id": "x", "title": "t"}, ts=int(time.time()) - 1000)[1]["error"] == "clock out of sync"
    body = json.dumps({"ack": 0, "wait": 0}).encode()
    h = relay_link.sign(SECRET, "poll", body)
    assert http(f"{r.url}/poll.php", body, h)[0] == 200
    st, j = http(f"{r.url}/poll.php", body, h)
    assert st == 401 and j["error"] == "request already used", j
    # same body twice in the same second is fine (fresh nonce each time)
    assert board(r, "poll", {"ack": 0, "wait": 0})[0] == 200
    assert board(r, "poll", {"ack": 0, "wait": 0})[0] == 200
    # changing the nonce breaks the signature
    h = relay_link.sign(SECRET, "poll", body)
    h["X-Board-Nonce"] = "0" * 32
    assert http(f"{r.url}/poll.php", body, h)[0] == 401
    # a signature for one endpoint doesn't work on another
    body = json.dumps({"id": "y", "title": "t"}).encode()
    assert http(f"{r.url}/send.php", body, relay_link.sign(SECRET, "poll", body))[0] == 401
    assert http(f"{r.url}/send.php", method="GET")[0] == 405


def test_bad_buttons_rejected(r, d):
    assert board(r, "send", {"id": "b1", "title": "t", "buttons": [{"id": "bad id!", "label": "x"}]})[0] == 400
    assert board(r, "send", {"id": "b2", "title": "t", "buttons": [{"id": f"a:{i}", "label": "x"} for i in range(6)]})[0] == 400


def test_discord_ping_and_signature(r, d):
    assert interaction(r, {"type": 1}) == (200, {"type": 1})
    assert interaction(r, {"type": 1}, key=SigningKey.generate())[0] == 401
    assert interaction(r, {"type": 1}, ts=int(time.time()) - 1000)[0] == 401
    st, _ = http(f"{r.url}/discord.php", b'{"type":1}', {"X-Signature-Ed25519": "00" * 64, "X-Signature-Timestamp": "1"})
    assert st == 401


def drain(r):
    """Acknowledge everything queued so far (polls hand out a few at a time)."""
    events, ack = [], 0
    while True:
        st, j = board(r, "poll", {"ack": ack, "wait": 0})
        if not j["events"]:
            return events
        events += j["events"]
        ack = max(e["seq"] for e in j["events"])


def test_press_carries_discords_signed_original(r, d):
    # The board checks Discord's signature itself, so the relay must pass on the
    # exact body, the signature and the timestamp.
    import base64
    drain(r)
    st, j = press(r, "sendyes:ab12cd34")
    assert st == 200, j
    ev = board(r, "poll", {"ack": 0, "wait": 0})[1]["events"]
    assert len(ev) == 1, ev
    raw = base64.b64decode(ev[0]["raw"])
    DISCORD_KEY.verify_key.verify(ev[0]["ts"].encode() + raw, bytes.fromhex(ev[0]["sig"]))
    assert json.loads(raw)["data"]["custom_id"] == "sendyes:ab12cd34"
    drain(r)


def test_poll_hands_out_at_most_three(r, d):
    drain(r)
    for i in range(5):
        assert press(r, f"draft:{i + 1}")[0] == 200
    st, j = board(r, "poll", {"ack": 0, "wait": 0})
    assert len(j["events"]) == 3, j
    rest = board(r, "poll", {"ack": j["events"][-1]["seq"], "wait": 0})[1]["events"]
    assert [e["id"] for e in rest] == ["draft:4", "draft:5"], rest
    drain(r)


def test_button_press_reaches_board_and_ack_clears_it(r, d):
    drain(r)
    st, j = press(r, "draft:42")
    assert st == 200 and j["type"] == 4 and j["data"]["flags"] == 64, j
    st, j = board(r, "poll", {"ack": 0, "wait": 0})
    ev = j["events"]
    assert len(ev) == 1 and ev[0]["type"] == "button" and ev[0]["id"] == "draft:42" and ev[0]["msg"] == "777", ev
    assert board(r, "poll", {"ack": ev[0]["seq"], "wait": 0})[1]["events"] == []


def test_stale_ack_after_relay_reset_is_ignored(r, d):
    # The board remembers ack 999 from before the relay's state was wiped: new
    # presses (with small seq numbers) must still reach it.
    drain(r)
    press(r, "mute:77")
    st, j = board(r, "poll", {"ack": 999999, "wait": 0})
    assert st == 200 and [e["id"] for e in j["events"]] == ["mute:77"], j
    assert board(r, "poll", {"ack": j["events"][0]["seq"], "wait": 0})[1]["events"] == []


def test_stranger_cannot_press(r, d):
    drain(r)
    st, j = press(r, "draft:42", user=STRANGER)
    assert st == 200 and "owner" in j["data"]["content"], j
    st, j = interaction(r, {"type": 3, "member": {"user": {"id": STRANGER}}, "data": {"custom_id": "mute:1"}})
    assert "owner" in j["data"]["content"]
    assert drain(r) == []


def test_wrong_application_rejected(r, d):
    assert interaction(r, {"type": 3, "application_id": "999999", "user": {"id": OWNER},
                           "data": {"custom_id": "mute:1"}})[0] == 401


def test_same_interaction_only_once(r, d):
    drain(r)
    payload = {"id": "4242424242", "type": 3, "user": {"id": OWNER}, "data": {"custom_id": "mute:9"}}
    assert "Got it" in interaction(r, payload)[1]["data"]["content"]
    assert "Already" in interaction(r, payload)[1]["data"]["content"]
    assert len(drain(r)) == 1


def test_text_box(r, d):
    drain(r)
    st, j = press(r, "ask:edit:42")
    assert j["type"] == 9 and j["data"]["custom_id"] == "ask:edit:42" and j["data"]["title"] == "Edit the draft", j
    st, j = interaction(r, {"type": 5, "user": {"id": OWNER}, "data": {"custom_id": "ask:edit:42", "components": [
        {"type": 1, "components": [{"type": 4, "custom_id": "text", "value": "Make it shorter\r\nplease"}]}]}})
    assert st == 200 and j["data"]["flags"] == 64
    ev = drain(r)
    assert len(ev) == 1 and ev[0]["type"] == "text" and ev[0]["text"] == "Make it shorter\nplease", ev

    # Another box still needs text.
    st, j = interaction(r, {"type": 5, "user": {"id": OWNER}, "data": {"custom_id": "ask:edit:42", "components": [
        {"type": 1, "components": [{"type": 4, "custom_id": "text", "value": "  "}]}]}})
    assert "Nothing to send" in j["data"]["content"] and drain(r) == [], j


def test_draft_box_is_optional(r, d):
    drain(r)
    st, j = press(r, "ask:draft:42")
    field = j["data"]["components"][0]["components"][0]
    assert j["type"] == 9 and field["required"] is False and "optional" in field["label"].lower(), j
    assert "min_length" not in field and field.get("placeholder"), field
    # Left empty: the board still gets the press and writes the draft from the email alone.
    st, j = interaction(r, {"type": 5, "user": {"id": OWNER}, "data": {"custom_id": "ask:draft:42", "components": [
        {"type": 1, "components": [{"type": 4, "custom_id": "text", "value": ""}]}]}})
    assert st == 200 and j["data"]["flags"] == 64, j
    ev = drain(r)
    assert len(ev) == 1 and ev[0]["type"] == "text" and ev[0]["id"] == "ask:draft:42" and ev[0]["text"] == "", ev


def test_slash_commands(r, d):
    drain(r)
    st, j = interaction(r, {"type": 2, "user": {"id": OWNER}, "data": {"name": "pause"}})
    assert "Pausing" in j["data"]["content"], j
    st, j = interaction(r, {"type": 2, "user": {"id": OWNER}, "data": {"name": "status"}})
    assert "online" in j["data"]["content"], j
    ev = drain(r)
    assert [e.get("name") for e in ev] == ["pause"], ev


def test_long_poll_wakes_on_press(r, d):
    drain(r)
    result = {}

    def poll():
        t = time.time()
        result["resp"] = board(r, "poll", {"ack": 0, "wait": 5})
        result["took"] = time.time() - t

    th = threading.Thread(target=poll)
    th.start()
    time.sleep(1.0)
    press(r, "mute:77", url=r.servers[1])  # the other PHP server: like a second FPM worker
    th.join(10)
    st, j = result["resp"]
    assert st == 200 and [e["id"] for e in j["events"]] == ["mute:77"], j
    assert 0.9 < result["took"] < 3.5, result["took"]
    drain(r)


def test_long_poll_times_out_empty(r, d):
    drain(r)
    t = time.time()
    st, j = board(r, "poll", {"ack": 0, "wait": 1})
    assert st == 200 and j["events"] == [] and 0.9 < time.time() - t < 3, j


def test_probe_does_not_count_as_board(r, d):
    r.set_state(last_seen=123)
    st, j = board(r, "poll", {"probe": True})
    assert st == 200 and j["probe"] and j["sodium"] is True and j["board_last_seen"] == 123, j
    assert r.state()["last_seen"] == 123


def test_cron_registers_commands_and_watches_board(r, d):
    d.requests.clear()
    r.set_state(last_seen=int(time.time()) - 700, warned=False, commands_version=0)
    out = r.cron()
    puts = [q for q in d.requests if q["method"] == "PUT"]
    assert len(puts) == 1 and [c["name"] for c in puts[0]["json"]] == ["pause", "resume", "status", "tidy", "update", "briefing"], puts
    m = d.messages()[-1]["json"]
    assert "offline" in m["embeds"][0]["title"] and m["content"] == f"<@{OWNER}>" and r.state()["warned"] is True, out
    n = len(d.messages())
    r.cron()  # no repeat warning, no re-registration
    assert len(d.messages()) == n and len([q for q in d.requests if q["method"] == "PUT"]) == 1
    board(r, "poll", {"ack": 0, "wait": 0})  # board is back
    r.cron()
    assert "back online" in d.messages()[-1]["json"]["embeds"][0]["title"] and r.state()["warned"] is False


def test_cron_quiet_before_first_contact(r, d):
    r.set_state(last_seen=0, warned=False)
    n = len(d.messages())
    r.cron()
    assert len(d.messages()) == n


def test_discord_down_then_retry(r, d):
    d.fail = True
    try:
        st, j = board(r, "send", {"id": "m9", "title": "Urgent email"})
        assert st == 502, (st, j)
    finally:
        d.fail = False
    assert "m9" not in r.state()["sent"]
    st, j = board(r, "send", {"id": "m9", "title": "Urgent email"})
    assert st == 200 and not j.get("duplicate"), j


def test_long_text_cut_to_discord_limit(r, d):
    st, _ = board(r, "send", {"id": "long1", "title": "Summary", "lines": ["Καλημέρα σας " * 30] * 25})
    assert st == 200
    text = d.messages()[-1]["json"]["embeds"][0]["description"]
    assert len(text) <= 4096 and text.endswith("…"), len(text)


def test_say_needs_the_echo_keys(r, d):
    st, j = board(r, "say", {"id": "s1", "made": int(time.time()), "parts": [{"lang": "el", "text": "Καλημέρα"}]})
    assert st == 200 and j["ok"] is False and "voicemonkey_token" in j["error"], j


def test_say_makes_greek_audio_and_plays_it(r, d):
    cfg = r.app / "config.php"
    original = cfg.read_text()
    base = d.url.rsplit("/api/v10", 1)[0]
    try:
        cfg.write_text(original.replace('"owner_user_id"', f'"voicemonkey_token" => "vm-test-token", '
                                        f'"voicemonkey_device" => "bedroom-echo", "azure_key" => "az-test-key", '
                                        f'"azure_region" => "westeurope", "azure_url" => "{base}/tts", '
                                        f'"voicemonkey_url" => "{base}/vm", "owner_user_id"'))
        st, j = board(r, "say", {"id": "s2", "made": int(time.time()), "alarm": True, "parts": [
            {"lang": "el", "text": "Επείγον μήνυμα από"}, {"lang": "en", "text": "John <b>& co</b>"},
            {"lang": "xx", "text": "  "}]})
        assert st == 200 and j["ok"] is True, j
        tts = [x for x in d.requests if x["path"] == "/tts"][-1]
        assert tts["key"] == "az-test-key"
        assert '<voice name="el-GR-AthinaNeural">Επείγον μήνυμα από' in tts["ssml"], tts["ssml"]
        assert '<voice name="en-US-JennyNeural">John &lt;b&gt;&amp; co&lt;/b&gt;' in tts["ssml"], tts["ssml"]
        assert tts["ssml"].count("<voice ") == 2  # the empty part is left out
        vm = [x for x in d.requests if x["path"] == "/vm"][-1]["json"]
        assert vm["token"] == "vm-test-token" and vm["device"] == "bedroom-echo" and vm["no_bg"] is True, vm
        assert vm["chime"].startswith("soundbank://"), vm  # the alarm sound
        name = vm["audio"].rsplit("/", 1)[1]
        assert vm["audio"].startswith("https://127.0.0.1:") and "/relay/audio/" in vm["audio"], vm["audio"]
        assert re.fullmatch(r"[0-9a-f]{32}\.mp3", name), name
        assert (r.dir / "www" / "relay" / "audio" / name).read_bytes().startswith(b"ID3")
        # Too old: not said any more. Not an alarm: no chime.
        st, j = board(r, "say", {"id": "s3", "made": int(time.time()) - 900, "parts": [{"lang": "el", "text": "x"}]})
        assert st == 200 and j["ok"] is False and "too old" in j["error"], j
        st, j = board(r, "say", {"id": "s4", "made": int(time.time()), "parts": [{"lang": "el", "text": "Γεια"}]})
        assert j["ok"] is True and "chime" not in [x for x in d.requests if x["path"] == "/vm"][-1]["json"]
        st, j = board(r, "say", {"id": "s5", "made": int(time.time()), "parts": []})
        assert j["ok"] is False and j["error"] == "nothing to say", j
        d.fail = True
        st, j = board(r, "say", {"id": "s6", "made": int(time.time()), "parts": [{"lang": "el", "text": "Γεια"}]})
        assert st == 200 and j["ok"] is False and "Azure" in j["error"], j
    finally:
        d.fail = False
        cfg.write_text(original)


def test_alert_call_waits_for_the_pc(r, d):
    # The PC hasn't checked in: the alert is kept, and the board hears there's no call yet.
    st, j = board(r, "call", {"made": int(time.time()), "text": "A watched phone joined <your> Wi-Fi."})
    assert st == 200 and j["ok"] is False and j["queued"] is True and "PC is off" in j["error"], j
    # The relay itself never phones anyone.
    assert not [x for x in d.requests if "telnyx" in x["path"]]
    # The PC collects it (once), and from then on counts as on.
    st, j = board(r, "pc", {"probe": True})
    assert st == 200 and [a["text"] for a in j["alerts"]] == ["A watched phone joined <your> Wi-Fi."], j
    st, j = board(r, "pc", {"probe": True})
    assert j["alerts"] == [], j
    st, j = board(r, "call", {"made": int(time.time()), "text": "again"})
    assert j["ok"] is True, j
    # Too old or empty: not kept. The PC collecting doesn't count as the board checking in.
    st, j = board(r, "call", {"made": int(time.time()) - 900, "text": "x"})
    assert j["ok"] is False and "too old" in j["error"], j
    st, j = board(r, "call", {"made": int(time.time()), "text": "  "})
    assert j["ok"] is False and j["error"] == "nothing to say", j
    st, j = board(r, "pc", {"probe": True})
    assert [a["text"] for a in j["alerts"]] == ["again"], j
    # Only someone with the shared secret can collect.
    st, j = board(r, "pc", {"probe": True}, secret="wrong")
    assert st == 401, (st, j)


def test_wake_alarm_sound_then_music(r, d):
    cfg = r.app / "config.php"
    original = cfg.read_text()
    base = d.url.rsplit("/api/v10", 1)[0]
    www = r.dir / "www" / "relay"
    shutil.copy(ROOT / "relay" / "public" / "alarm.mp3", www)
    alarm = (www / "alarm.mp3").read_bytes()
    try:
        # No music trigger yet: the music request says so.
        cfg.write_text(original.replace('"owner_user_id"', f'"voicemonkey_token" => "vm-test-token", '
                                        f'"voicemonkey_device" => "bedroom-echo", "azure_key" => "az-test-key", '
                                        f'"azure_region" => "westeurope", "azure_url" => "{base}/tts", '
                                        f'"voicemonkey_url" => "{base}/vm", "voicemonkey_trigger_url" => "{base}/vmtrigger", '
                                        f'"owner_user_id"'))
        st, j = board(r, "say", {"id": "m0", "made": int(time.time()), "music": True})
        assert st == 200 and j["ok"] is False and "VOICEMONKEY_MUSIC_TRIGGER" in j["error"], j
        st, j = board(r, "say", {"id": "m1", "made": int(time.time()), "alarm": True, "first": True,
                                 "parts": [{"lang": "el", "text": "Καλημέρα"}]})
        assert j["ok"] is True and "music_after" not in j, j
        cfg.write_text(cfg.read_text().replace('"owner_user_id"', '"voicemonkey_music" => "jazz-trigger", "owner_user_id"'))
        st, j = board(r, "say", {"id": "m2", "made": int(time.time()), "alarm": True, "first": True,
                                 "parts": [{"lang": "el", "text": "Καλημέρα"}]})
        assert j["ok"] is True, j
        vm = [x for x in d.requests if x["path"] == "/vm"][-1]["json"]
        assert "chime" not in vm, vm  # the long alarm sound instead of the air horn
        mp3 = (www / "audio" / vm["audio"].rsplit("/", 1)[1]).read_bytes()
        assert mp3.startswith(alarm) and mp3[len(alarm):].startswith(b"ID3"), "alarm sound, then the speech"
        assert j["seconds"] >= 30 and j["music_after"] == j["seconds"] + 4, j
        # A later play of the same alarm doesn't start the music again.
        st, j = board(r, "say", {"id": "m3", "made": int(time.time()), "alarm": True,
                                 "parts": [{"lang": "el", "text": "Καλημέρα"}]})
        assert j["ok"] is True and "music_after" not in j, j
        # The music: the Voice Monkey trigger.
        st, j = board(r, "say", {"id": "m4", "made": int(time.time()), "music": True})
        assert st == 200 and j["ok"] is True and j["music"] is True, j
        trig = [x for x in d.requests if x["path"] == "/vmtrigger"][-1]["json"]
        assert trig == {"token": "vm-test-token", "device": "jazz-trigger"}, trig
        # Not an alarm: no alarm sound.
        st, j = board(r, "say", {"id": "m5", "made": int(time.time()), "parts": [{"lang": "el", "text": "Γεια"}]})
        vm = [x for x in d.requests if x["path"] == "/vm"][-1]["json"]
        assert (www / "audio" / vm["audio"].rsplit("/", 1)[1]).read_bytes().startswith(b"ID3")
    finally:
        cfg.write_text(original)
        (www / "alarm.mp3").unlink()


def test_invalid_utf8_and_control_chars(r, d):
    body = b'{"id":"u1","title":"Hi\\u0007 there","lines":["bad \xff\xfe bytes"]}'
    st, j = http(f"{r.url}/send.php", body, relay_link.sign(SECRET, "send", body))
    assert st == 400  # not valid JSON: PHP's json_decode refuses invalid UTF-8
    st, _ = board(r, "send", {"id": "u2", "title": "Hi\u0007 there‮", "lines": ["a\x00b"]})
    assert st == 200
    e = d.messages()[-1]["json"]["embeds"][0]
    text = e["title"] + e["description"]
    assert "\u0007" not in text and "\x00" not in text and "‮" not in text and "Hi there" in text, repr(text)


if __name__ == "__main__":
    discord = FakeDiscord()
    relay = Relay(discord)
    failed = 0
    try:
        tests = [(k, v) for k, v in globals().items() if k.startswith("test_")]
        for name, t in tests:
            try:
                t(relay, discord)
                print("ok  ", name)
            except Exception as e:  # noqa: BLE001
                failed += 1
                print("FAIL", name, "-", type(e).__name__, e)
        for p, log in relay.logs:
            log.flush()
            noisy = [ln for ln in Path(log.name).read_text(errors="replace").splitlines()
                     if any(w in ln for w in ("Fatal", "Warning", "Deprecated", "Notice"))]
            if noisy:
                failed += 1
                print("FAIL php logged problems:\n  " + "\n  ".join(noisy[:10]))
        print(f"{len(tests) - min(failed, len(tests))}/{len(tests)} passed" + (" (plus PHP log problems)" if failed else ""))
    finally:
        relay.stop()
    sys.exit(1 if failed else 0)
