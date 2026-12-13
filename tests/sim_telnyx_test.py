"""Simulated call flow in Telnyx mode (no real calls): TeXML scripts, Ed25519 webhook signatures,
CallSid learned from the first webhook, JSON bodies, empty-gather redirects.

Run:  .venv/Scripts/python.exe tests/sim_telnyx_test.py
"""
import base64
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

from nacl.signing import SigningKey

BASE = Path(__file__).resolve().parents[1]
PORT = 8798
PUBLIC = "https://sim-telnyx.example.test"
LOCAL = "simtoken456"
KEY = SigningKey.generate()
results = []


def check(name, cond, extra=""):
    results.append((name, bool(cond)))
    print(("PASS " if cond else "FAIL ") + name + (f"  [{str(extra)[:300]}]" if extra and not cond else ""))


def http(method, path, data=None, headers=None):
    req = urllib.request.Request(f"http://127.0.0.1:{PORT}{path}", data=data, headers=headers or {}, method=method)
    try:
        with urllib.request.urlopen(req, timeout=60) as r:
            return r.status, r.read().decode()
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode()


def local(path, body=None, method="POST"):
    data = None if body is None else json.dumps(body).encode()
    code, raw = http(method, path, data, {"X-Local-Token": LOCAL, "Content-Type": "application/json"})
    return json.loads(raw) if raw.startswith("{") else raw


def bg(path, body):
    box = {}
    t = threading.Thread(target=lambda: box.update(res=local(path, body)), daemon=True)
    t.start()
    return t, box


def telnyx(path, params, sign=True, bad=False, as_json=False):
    body = json.dumps(params).encode() if as_json else urllib.parse.urlencode(params).encode()
    h = {"Content-Type": "application/json" if as_json else "application/x-www-form-urlencoded",
         "User-Agent": "Telnyx"}
    if sign:
        ts = str(int(time.time()))
        sig = KEY.sign(ts.encode() + b"|" + body).signature
        if bad:
            sig = bytes(64)
        h.update({"telnyx-timestamp": ts, "telnyx-signature-ed25519": base64.b64encode(sig).decode()})
    return http("POST", path, body, h)


def wait_call(n=1):
    for _ in range(100):
        c = local("/internal/debug/call", method="GET").get("call")
        if c and len(c["jobs"]) >= n:
            return c
        time.sleep(0.2)


def q(j):
    return f"?jid={j['id']}&k={j['secret']}"


def main():
    state = Path(tempfile.mkdtemp(prefix="callme-telnyx-"))
    (state / "public_url").write_text(PUBLIC)
    (state / "local_token").write_text(LOCAL)
    pub = base64.b64encode(bytes(KEY.verify_key)).decode()
    env = dict(os.environ, CALLME_STATE_DIR=str(state), CALLME_LOG_FILE=str(state / "sim.log"), CALLME_DRY_RUN="1",
               CALLME_OVERRIDE_PORT=str(PORT), CALLME_OVERRIDE_PROVIDER="telnyx", CALLME_OVERRIDE_TELNYX_TTS_VOICE="Polly.Arthur-Neural",
               CALLME_OVERRIDE_TELNYX_PUBLIC_KEY=pub, CALLME_OVERRIDE_TELNYX_APP_ID="app123",
               CALLME_OVERRIDE_TELNYX_FROM_NUMBER="+302100000000", CALLME_OVERRIDE_TELNYX_API_KEY="KEYTEST_x",
               CALLME_OVERRIDE_IDLE_MINUTES_BEFORE_CALL="0.01", CALLME_OVERRIDE_CALL_ONLY_WHEN_AWAY_FROM_PC="false",
               CALLME_OVERRIDE_SUMMARIZER="heuristic", CALLME_OVERRIDE_BATCH_SECONDS="2",
               CALLME_OVERRIDE_QUIET_HOURS="none", CALLME_OVERRIDE_MAX_CALLS_PER_HOUR="50")
    srv = subprocess.Popen([sys.executable, "-m", "uvicorn", "server:app", "--port", str(PORT), "--log-level",
                            "warning"], cwd=BASE, env=env)
    try:
        for _ in range(50):
            try:
                if http("GET", "/health")[0] == 200:
                    break
            except OSError:
                time.sleep(0.2)

        print("-- Telnyx: question by phone --")
        t, r = bg("/internal/stop", {"session_id": "T1", "cwd": "C:/w/greek",
                                     "last_assistant_message": "Ready to deploy. Should I deploy now or tomorrow?"})
        call = wait_call()
        j = call["jobs"][0]
        check("call placed; CallSid not known yet (Telnyx)", call["sid"].startswith("pending-"), call)
        code, xml = telnyx("/twilio/voice" + q(j), {"CallSid": "v3:real-call-1", "From": "+302100000000"})
        check("signed first webhook accepted", code == 200, (code, xml))
        check("English + Greek recognition (Deepgram multi)", 'language="multi"' in xml, xml)
        check("TeXML uses Deepgram nova-3 + British Polly voice",
              'transcriptionEngine="Deepgram"' in xml and 'model="deepgram/nova-3"' in xml
              and 'voice="Polly.Arthur-Neural"' in xml, xml)
        check("Redirect after Gather (no-speech fallback)", "<Redirect" in xml, xml)
        check("butler greeting", "sir" in xml and "Claude here" in xml, xml)
        call = wait_call()
        check("real CallSid pinned from first webhook", call["sid"] == "v3:real-call-1", call)
        code, _ = telnyx("/twilio/gather" + q(j), {"CallSid": "v3:real-call-1", "SpeechResult": "x"}, bad=True)
        check("bad Ed25519 signature -> 403", code == 403)
        code, _ = telnyx("/twilio/gather" + q(j), {"CallSid": "v3:other", "SpeechResult": "x"}, sign=False)
        check("unsigned with wrong CallSid -> 403", code == 403)
        code, xml = telnyx("/twilio/gather" + q(j), {"CallSid": "v3:real-call-1"})
        check("empty redirect treated as silence", "didn't catch that" in xml, xml)
        code, xml = telnyx("/twilio/gather" + q(j), {"CallSid": "v3:real-call-1", "SpeechResult": "Deploy now",
                                                     "Confidence": "0.93"}, as_json=True)
        check("JSON gather body understood + read back", "I have: Deploy now" in xml, xml)
        code, xml = telnyx("/twilio/gather" + q(j), {"CallSid": "v3:real-call-1", "SpeechResult": "yes"})
        t.join(5)
        check("answer delivered to the Stop hook", r.get("res", {}).get("answer") == "Deploy now", r)
        check("goodbye", "Goodbye" in xml and "<Hangup" in xml, xml)
        telnyx("/twilio/status" + q(j), {"CallSid": "v3:real-call-1", "CallStatus": "completed"})
        time.sleep(0.5)

        print("-- Telnyx: voicemail --")
        t, r = bg("/internal/stop", {"session_id": "T2", "cwd": "C:/w/vm", "last_assistant_message": "Q?"})
        call = wait_call()
        j = call["jobs"][0]
        code, xml = telnyx("/twilio/voice" + q(j), {"CallSid": "v3:vm", "AnsweredBy": "machine_start"})
        check("voicemail: hang up without speaking", "<Hangup" in xml and "<Say" not in xml, xml)
        telnyx("/twilio/status" + q(j), {"CallSid": "v3:vm", "CallStatus": "completed"})
        local("/internal/typed", {"session_id": "T2"})
        t.join(5)
    finally:
        srv.terminate()
        shutil.rmtree(state, ignore_errors=True)
    failed = [n for n, ok in results if not ok]
    print(f"\n{len(results) - len(failed)}/{len(results)} passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
