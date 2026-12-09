"""Tests for esp_link.py against a fake board (no hardware needed).

    python tests/sim_esp_link_test.py
"""
import base64
import contextlib
import io
import json
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

SECRETS = {"ESP_WIFI_SSID": "HomeNet", "ESP_WIFI_PASSWORD": "wifi-Secret-123",
           "GMAIL_ADDRESS": "someone@gmail.com", "GMAIL_APP_PASSWORD": "abcd efgh ijkl mnop",
           "ESP_ANTHROPIC_API_KEY": "sk-ant-api03-" + "k" * 60, "ESP_VIP_LIST": "mom@gmail.com, @uni.gr",
           "RELAY_BOARD_SECRET": "0f" * 32, "RELAY_URL": "https://relay.example.test/relay",
           "DRAFT_STYLE": "Sign as Giannis. Short and friendly.", "AI_DAILY_CAP": "0.50",
           "DISCORD_PUBLIC_KEY": "ab" * 32, "DISCORD_APP_ID": "123456789012", "DISCORD_USER_ID": "987654321098",
           # Made-up values, so the tests never read (or print) the real ones from .env.
           "ICLOUD_EMAIL": "me@icloud.test", "ICLOUD_APP_PASSWORD": "aaaa-bbbb-cccc-dddd",
           "WEATHER_LATLON": "37.98,23.73", "BRIEFING_TIME": "08:00", "BRIEFING_LEAD_MINUTES": "60",
           "BRIEFING_EARLIEST": "06:30", "PHONE_WIFI_MAC": "0A-11-22-33-44-55", "VOICEMONKEY_TOKEN": "vm" * 10,
           "ECHO_HOURS": "10:00-22:10", "WATCH_WIFI_MACS": "9A-11-22-33-44-55, 02:00:00:00:00:01"}
for k, v in SECRETS.items():
    os.environ["CALLME_OVERRIDE_" + k] = v

import esp_link  # noqa: E402


class FakeBoard:
    """Pretends to be the firmware: answers commands with JSON lines."""

    def __init__(self, reject_login=False):
        self.rx = b""
        self.pending = []
        self.saved = {}
        self.connected = False
        self.accounts = []  # the "accounts" STATUS field (more Gmail accounts)
        self.reject_login = reject_login
        self.muted = []
        self.profile, self.upload, self.expected, self.lines = b"", b"", 0, []
        self.pending.append(b"ESP-ROM:esp32s3 boot noise {not json\r\n")

    def _emit(self, obj):
        self.pending.append((json.dumps(obj, ensure_ascii=False) + "\n").encode("utf-8"))

    def write(self, data):
        self.rx += data
        while b"\n" in self.rx:
            line, self.rx = self.rx.split(b"\n", 1)
            self._handle(line.decode())

    def _handle(self, line):
        cmd, _, rest = line.partition(" ")
        if cmd == "PING":
            self._emit({"evt": "pong", "fw": "0.1.0"})
        elif cmd == "SET":
            key, _, b64 = rest.partition(" ")
            self.saved[key] = base64.b64decode(b64).decode()
            self._emit({"evt": "ok", "cmd": "set", "key": key})
            if len(self.saved) == 4 and not self.connected:
                self.connected = True
                self._emit({"evt": "wifi", "state": "connected", "ip": "192.168.1.50"})
                if self.reject_login:
                    self._emit({"evt": "error", "where": "login", "msg": "Gmail rejected the login"})
                else:
                    self._emit({"evt": "position", "reset": True, "last_uid": 500})
                    self._emit({"evt": "imap", "state": "idle", "user": "s***@gmail.com"})
        elif cmd == "DRAFT":
            uid, _, b64 = rest.partition(" ")
            self.draft_notes = base64.b64decode(b64).decode() if b64 else ""
            self._emit({"evt": "ok", "cmd": "draft", "uid": int(uid)})
            self._emit({"evt": "draft", "uid": 99, "ok": True, "auto": True, "to": "x@y.gr", "subject": "Re: other"})
            if uid == "404":
                self._emit({"evt": "draft", "uid": 404, "ok": False, "auto": False,
                            "note": "no email with that number in the inbox"})
            else:
                self._emit({"evt": "draft", "uid": int(uid), "ok": True, "auto": False, "to": "maria@uni.gr",
                            "subject": "Re: Πέμπτη;", "note": "", "tok_in": 1500, "tok_out": 200})
        elif cmd == "PROFILE":
            # Same checks as esp32/src/profile.cpp
            import hashlib
            sub, _, arg = rest.partition(" ")
            self.lines.append(len(line))
            if sub == "BEGIN":
                n = int(arg)
                if not 0 < n <= 24 * 1024:
                    return self._emit({"evt": "error", "where": "profile", "msg": "the file must be 1 to 24576 bytes"})
                self.upload, self.expected = b"", n
            elif sub == "DATA":
                self.upload += base64.b64decode(arg)
                if len(self.upload) > self.expected:
                    return self._emit({"evt": "error", "where": "profile", "msg": "more data than announced"})
            elif sub == "END":
                if len(self.upload) != self.expected or hashlib.sha256(self.upload).hexdigest() != arg:
                    return self._emit({"evt": "error", "where": "profile", "msg": "the file arrived damaged"})
                self.profile = self.upload
            elif sub == "CLEAR":
                self.profile = b""
            self._emit({"evt": "ok", "cmd": "profile", "step": sub, "bytes": len(self.profile)})
        elif cmd == "MUTED":
            self._emit({"evt": "muted", "list": self.muted})
        elif cmd in ("MUTE", "UNMUTE"):
            addr = base64.b64decode(rest).decode().lower()
            if cmd == "UNMUTE" and addr not in self.muted:
                self._emit({"evt": "error", "where": "command", "msg": "that address isn't muted"})
                return
            if cmd == "MUTE":
                self.muted.append(addr)
            else:
                self.muted.remove(addr)
            self._emit({"evt": "ok", "cmd": cmd.lower()})
        elif cmd == "STATUS":
            self._emit({"evt": "status", "fw": "0.1.0", "uptime_s": 3725, "wifi": "connected", "rssi": -55,
                        "ip": "192.168.1.50", "time_ok": True, "imap": "idle", "user": "s***@gmail.com",
                        "last_uid": 501, "missing": "", "heap": 180000, "ai": "on", "sorted": 3,
                        "tok_in": 1000, "tok_out": 100, "relay": "ok", "outbox": 2, "paused": True,
                        "muted": 1, "ai_today_usd": "0.031", "ai_cap_usd": "0.500",
                        "profile_bytes": len(self.profile), "accounts": self.accounts})

    def read(self, n=1):
        if not self.pending:
            return b""
        chunk = self.pending.pop(0)
        return chunk

    in_waiting = 0

    def flush(self):
        pass

    def close(self):
        pass


def run(fn, *args):
    buf = io.StringIO()
    with contextlib.redirect_stdout(buf):
        result = fn(*args)
    return result, buf.getvalue()


def test_provision_sends_all_settings_and_hides_secrets():
    fake = FakeBoard()
    ok, printed = run(esp_link.cmd_provision, esp_link.Board(ser=fake), 2)
    assert ok, printed
    assert fake.saved == {"wifi_ssid": "HomeNet", "wifi_pass": "wifi-Secret-123",
                          "imap_user": "someone@gmail.com", "imap_pass": "abcdefghijklmnop",
                          "api_key": SECRETS["ESP_ANTHROPIC_API_KEY"], "vip": "mom@gmail.com, @uni.gr",
                          "relay_url": SECRETS["RELAY_URL"], "relay_secret": SECRETS["RELAY_BOARD_SECRET"],
                          "style": SECRETS["DRAFT_STYLE"], "ai_cap": "0.50", "discord_pk": "ab" * 32,
                          "discord_app": "123456789012", "owner_id": "987654321098",
                          "cal_user": "me@icloud.test", "cal_pass": "aaaa-bbbb-cccc-dddd", "brief": "08:00,60,06:30",
                          "wx": "37.98,23.73", "phone_mac": "0a:11:22:33:44:55", "echo": "10:00-22:10",
                          # no extra Gmail accounts in .env: taken off the board
                          "imap_user2": "", "imap_pass2": "", "imap_user3": "", "imap_pass3": "",
                          "watch": "9a:11:22:33:44:55,02:00:00:00:00:01"}
    assert "(2 entries)" in printed and "(36 characters)" in printed and "$0.50" in printed
    for secret in ("wifi-Secret-123", "abcd efgh ijkl mnop", "abcdefghijklmnop", "someone@gmail.com",
                   SECRETS["ESP_ANTHROPIC_API_KEY"], "mom@gmail.com", SECRETS["RELAY_BOARD_SECRET"], "aaaa-bbbb-cccc-dddd"):
        assert secret not in printed, f"secret printed: {secret}"
    assert "s***@gmail.com" in printed and "waiting for mail" in printed


def test_provision_reports_rejected_login():
    ok, printed = run(esp_link.cmd_provision, esp_link.Board(ser=FakeBoard(reject_login=True)), 2)
    assert ok is False
    assert "rejected" in printed


def test_provision_refuses_when_env_incomplete():
    os.environ.pop("CALLME_OVERRIDE_GMAIL_APP_PASSWORD")
    saved = os.environ.pop("GMAIL_APP_PASSWORD", None)
    try:
        run(esp_link.cmd_provision, esp_link.Board(ser=FakeBoard()), 1)
        raise AssertionError("should have exited")
    except SystemExit as e:
        assert "GMAIL_APP_PASSWORD" in str(e)
    finally:
        os.environ["CALLME_OVERRIDE_GMAIL_APP_PASSWORD"] = SECRETS["GMAIL_APP_PASSWORD"]
        if saved is not None:
            os.environ["GMAIL_APP_PASSWORD"] = saved


def test_provision_extra_gmail_accounts():
    extra = {"GMAIL_ADDRESS_2": "second.one@gmail.com", "GMAIL_APP_PASSWORD_2": "qrst uvwx yzab cdef",
             "GMAIL_ADDRESS_3": "third@gmail.com", "GMAIL_APP_PASSWORD_3": "ghijklmnopqrstuv"}
    for k, v in extra.items():
        os.environ["CALLME_OVERRIDE_" + k] = v
    try:
        fake = FakeBoard()
        ok, printed = run(esp_link.cmd_provision, esp_link.Board(ser=fake), 2)
        assert ok, printed
        assert fake.saved["imap_user2"] == "second.one@gmail.com" and fake.saved["imap_pass2"] == "qrstuvwxyzabcdef"
        assert fake.saved["imap_user3"] == "third@gmail.com" and fake.saved["imap_pass3"] == "ghijklmnopqrstuv"
        assert "s***@gmail.com" in printed and "t***@gmail.com" in printed
        for secret in ("qrst uvwx yzab cdef", "qrstuvwxyzabcdef", "ghijklmnopqrstuv", "second.one@gmail.com",
                       "third@gmail.com"):
            assert secret not in printed, f"secret printed: {secret}"
        # Half an account, a normal password, or the main address again: refused before anything is sent.
        for k, v, why in (("GMAIL_APP_PASSWORD_3", "", "GMAIL_APP_PASSWORD_3"),
                          ("GMAIL_APP_PASSWORD_3", "MyGooglePassword1", "app password"),
                          ("GMAIL_ADDRESS_3", "Someone@gmail.com", "same address")):
            os.environ["CALLME_OVERRIDE_" + k] = v
            fake = FakeBoard()
            try:
                run(esp_link.cmd_provision, esp_link.Board(ser=fake), 1)
                raise AssertionError("should have exited")
            except SystemExit as e:
                assert why in str(e), str(e)
            assert fake.saved == {}
            os.environ["CALLME_OVERRIDE_" + k] = extra[k]
    finally:
        for k in extra:
            os.environ.pop("CALLME_OVERRIDE_" + k, None)


def test_status_extra_accounts():
    fake = FakeBoard()
    fake.accounts = [{"n": 2, "user": "s***@gmail.com", "state": "ok", "last_uid": 88, "checked_s": 130, "next_s": 170},
                     {"n": 3, "user": "t***@gmail.com", "state": "rejected", "last_uid": 0, "next_s": 1500,
                      "err": "Gmail rejected the login"}]
    _, printed = run(esp_link.cmd_status, esp_link.Board(ser=fake))
    assert "Gmail 2   checked, 2 min ago   s***@gmail.com   next check in 2 min" in printed, printed
    assert "Gmail 3   Gmail REFUSED the app password" in printed and "next check in 25 min" in printed
    text = esp_link.describe({"evt": "mail", "uid": 1000000088, "acct": 2, "addr": "a@b.gr", "subject": "Hi"})
    assert "#1000000088 (Gmail 2)" in text
    assert esp_link.describe({"evt": "imap", "state": "checked", "acct": 3, "user": "t***@gmail.com"}) ==         "checked Gmail 3 (t***@gmail.com)"


def test_status():
    _, printed = run(esp_link.cmd_status, esp_link.Board(ser=FakeBoard()))
    assert "connected (-55 dBm" in printed and "idle" in printed and "1h 2m" in printed
    assert "Discord   connected   2 message(s) waiting" in printed and "PAUSED" in printed, printed
    assert "AI today  $0.031 of the $0.500 daily cap" in printed and "cap reached" not in printed


def test_describe_mail_greek():
    text = esp_link.describe({"evt": "mail", "uid": 7, "from": "Μαρία", "addr": "m@x.gr", "subject": "Καλημέρα"})
    assert "Μαρία <m@x.gr>" in text and "Καλημέρα" in text


def test_describe_sorted_mail():
    text = esp_link.describe({"evt": "mail", "from": "Prof", "addr": "p@uni.gr", "subject": "Exam",
                              "cat": "urgent", "by": "vip+haiku", "summary": "Exam moved to today"})
    assert text.startswith("URGENT") and "-> Exam moved to today" in text and "(VIP list)" in text
    text = esp_link.describe({"evt": "inbox_item", "addr": "n@x.com", "subject": "Sale", "cat": "bulk",
                              "by": "filter", "note": "newsletter"})
    assert text.startswith("BULK") and "(newsletter)" in text


def test_bad_api_key_refused():
    os.environ["CALLME_OVERRIDE_ESP_ANTHROPIC_API_KEY"] = "my-key-123"
    try:
        run(esp_link.cmd_provision, esp_link.Board(ser=FakeBoard()), 1)
        raise AssertionError("should have exited")
    except SystemExit as e:
        assert "sk-ant-" in str(e) and "my-key-123" not in str(e)
    finally:
        os.environ["CALLME_OVERRIDE_ESP_ANTHROPIC_API_KEY"] = SECRETS["ESP_ANTHROPIC_API_KEY"]


def test_bad_relay_secret_refused():
    os.environ["CALLME_OVERRIDE_RELAY_BOARD_SECRET"] = "not-a-secret"
    try:
        run(esp_link.cmd_provision, esp_link.Board(ser=FakeBoard()), 1)
        raise AssertionError("should have exited")
    except SystemExit as e:
        assert "64 hex" in str(e) and "not-a-secret" not in str(e)
    finally:
        os.environ["CALLME_OVERRIDE_RELAY_BOARD_SECRET"] = SECRETS["RELAY_BOARD_SECRET"]


def test_mute_unmute_and_list():
    fake = FakeBoard()
    board = esp_link.Board(ser=fake)
    _, printed = run(esp_link.cmd_mute, board, "News@Shop.com")
    assert "Muted news@shop.com" in printed and fake.muted == ["news@shop.com"]
    _, printed = run(esp_link.cmd_muted, board)
    assert "news@shop.com" in printed
    _, printed = run(esp_link.cmd_mute, board, "news@shop.com", True)
    assert "Unmuted" in printed and fake.muted == []
    try:
        run(esp_link.cmd_mute, board, "news@shop.com", True)
        raise AssertionError("should have exited")
    except SystemExit as e:
        assert "isn't muted" in str(e)
    try:
        run(esp_link.cmd_mute, board, "a@b.c, d@e.f")
        raise AssertionError("should have exited")
    except SystemExit as e:
        assert "one email address" in str(e)


def test_describe_relay_events():
    assert "mute:42 -> muted" in esp_link.describe({"evt": "relay_event", "type": "button", "id": "mute:42",
                                                     "did": "muted"})
    assert "u42" in esp_link.describe({"evt": "relay_sent", "id": "u42"})


def test_bad_ai_cap_refused():
    os.environ["CALLME_OVERRIDE_AI_DAILY_CAP"] = "lots"
    try:
        run(esp_link.cmd_provision, esp_link.Board(ser=FakeBoard()), 1)
        raise AssertionError("should have exited")
    except SystemExit as e:
        assert "AI_DAILY_CAP" in str(e)
    finally:
        os.environ["CALLME_OVERRIDE_AI_DAILY_CAP"] = SECRETS["AI_DAILY_CAP"]


def test_draft_command():
    fake = FakeBoard()
    ok, printed = run(esp_link.cmd_draft, esp_link.Board(ser=fake), ["1234", "say", "Thursday", "works"])
    assert ok and fake.draft_notes == "say Thursday works", printed
    assert "draft saved (asked) for #1234: to maria@uni.gr" in printed and "Πέμπτη" in printed
    assert "#99" not in printed  # an automatic draft of another email isn't the answer
    ok, printed = run(esp_link.cmd_draft, esp_link.Board(ser=FakeBoard()), ["404"])
    assert ok is False and "no email with that number" in printed
    try:
        run(esp_link.cmd_draft, esp_link.Board(ser=FakeBoard()), ["abc"])
        raise AssertionError("should have exited")
    except SystemExit as e:
        assert "email's number" in str(e)


def test_describe_drafts_and_budget():
    text = esp_link.describe({"evt": "mail", "uid": 12, "from": "Nikos", "addr": "n@x.gr", "subject": "Meet?",
                              "cat": "needs_reply", "by": "haiku", "drafted": True})
    assert "#12" in text and "draft saved in Gmail Drafts" in text
    assert "no draft for #5: Sonnet: the model declined" in esp_link.describe(
        {"evt": "draft", "uid": 5, "ok": False, "note": "Sonnet: the model declined"})
    assert "reply sent to m@x.gr" in esp_link.describe({"evt": "sent", "ok": True, "to": "m@x.gr", "subject": "Re: x"})
    assert "reply not sent: gone" in esp_link.describe({"evt": "sent", "ok": False, "note": "gone"})
    assert "AI off until midnight" in esp_link.describe({"evt": "budget", "spent_usd": "0.501", "cap_usd": "0.500"})


def test_profile_upload_and_clear():
    import tempfile
    text = ("# About me\n## People\n- Μαρία <maria@uni.gr>: professor, formal Greek\n" * 120).encode("utf-8")
    with tempfile.TemporaryDirectory() as d:
        f = Path(d) / "me.md"
        f.write_bytes(b"\xef\xbb\xbf" + text)  # Notepad adds a BOM: it must not reach the board
        fake = FakeBoard()
        board = esp_link.Board(ser=fake)
        ok, printed = run(esp_link.cmd_profile, board, [str(f)])
        assert ok and fake.profile == text, "the board got exactly the file, without the BOM"
        assert f"{len(text)} bytes" in printed
        assert max(fake.lines) < 1024, "every line fits the board's 1024-byte line limit"
        assert len(fake.lines) > 3, "a big file goes in several pieces"
        _, printed = run(esp_link.cmd_status, board)
        assert f"About me  {len(text)} bytes" in printed
        f.write_bytes(b"x" * (24 * 1024 + 1))
        try:
            run(esp_link.cmd_profile, board, [str(f)])
            raise AssertionError("should have refused")
        except SystemExit as e:
            assert "at most 24576" in str(e)
        assert fake.profile == text, "a refused file leaves the old notes alone"
        _, printed = run(esp_link.cmd_profile, board, ["clear"])
        assert fake.profile == b"" and "deleted" in printed
        _, printed = run(esp_link.cmd_status, board)
        assert "none (python manage.py profile build" in printed
    try:
        run(esp_link.cmd_profile, esp_link.Board(ser=FakeBoard()), ["no-such-file.md"])
        raise AssertionError("should have exited")
    except SystemExit as e:
        assert "profile build" in str(e)


def test_profile_build_strips_quotes():
    import email
    import email.policy
    import profile_build
    raw = ("From: me@gmail.com\r\nTo: maria@uni.gr\r\nSubject: Re: x\r\nContent-Type: text/plain; charset=utf-8\r\n\r\n"
           "Καλησπέρα, ναι την Πέμπτη.\r\n\r\nΣτις Τρι, 3 Δεκ 2026 η Μαρία έγραψε:\r\n> secret old text\r\n").encode("utf-8")
    text = profile_build._text(email.message_from_bytes(raw, policy=email.policy.default))
    assert text == "Καλησπέρα, ναι την Πέμπτη.", text
    raw = (b"From: a@b\r\nContent-Type: text/html\r\n\r\n<p>Hi <b>there</b></p><style>p{}</style>"
           b"\r\nOn Mon, Dec 1 someone wrote:\r\nold")
    assert profile_build._text(email.message_from_bytes(raw, policy=email.policy.default)).split() == ["Hi", "there"]


def test_mask_email():
    assert esp_link.mask_email("john@gmail.com") == "j***@gmail.com"
    assert esp_link.mask_email("bad") == "***"


if __name__ == "__main__":
    tests = [v for k, v in sorted(globals().items()) if k.startswith("test_")]
    for t in tests:
        t()
        print("ok ", t.__name__)
    print(f"{len(tests)} tests passed")
