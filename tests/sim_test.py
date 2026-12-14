"""End-to-end simulation of the call flow. No real phone calls.

Starts a second server in DRY-RUN mode (fake Twilio, own port, own state dir and log), then plays
Twilio's part by posting signed / trial-style unsigned webhooks, and checks what the hooks get back.

Run:  .venv/Scripts/python.exe tests/sim_test.py
"""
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

BASE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(BASE))
from twilio.request_validator import RequestValidator  # noqa: E402
from dotenv import dotenv_values  # noqa: E402

PORT = 8799
PUBLIC = "https://sim.example.test"
ENVV = dotenv_values(BASE / ".env")
TOKEN_TW = ENVV.get("TWILIO_AUTH_TOKEN") or "test-token"
ACCT = ENVV.get("TWILIO_ACCOUNT_SID") or "AC" + "0" * 32
LOCAL = "simtoken123"
results = []


def check(name, cond, extra=""):
    results.append((name, bool(cond)))
    print(("PASS " if cond else "FAIL ") + name + (f"  [{extra}]" if extra and not cond else ""))


# ---------------- http helpers ----------------
def http(method, path, body=None, headers=None, form=None):
    data, h = None, dict(headers or {})
    if body is not None:
        data, h["Content-Type"] = json.dumps(body).encode(), "application/json"
    if form is not None:
        data, h["Content-Type"] = urllib.parse.urlencode(form).encode(), "application/x-www-form-urlencoded"
    req = urllib.request.Request(f"http://127.0.0.1:{PORT}{path}", data=data, headers=h, method=method)
    try:
        with urllib.request.urlopen(req, timeout=60) as r:
            raw = r.read().decode()
            return r.status, raw
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode()


def local(path, body=None, method="POST"):
    code, raw = http(method, path, body, {"X-Local-Token": LOCAL})
    return json.loads(raw) if raw and raw.startswith(("{", "[")) else raw


def in_background(path, body):
    box = {}
    t = threading.Thread(target=lambda: box.update(res=local(path, body)), daemon=True)
    t.start()
    return t, box


def twilio(path_and_query, params, signed=True, sig=None):
    params = dict(params, AccountSid=ACCT)
    headers = {}
    if signed:
        headers["X-Twilio-Signature"] = sig or RequestValidator(TOKEN_TW).compute_signature(
            PUBLIC + path_and_query, params)
    return http("POST", path_and_query, headers=headers, form=params)


def wait_call(n_jobs=1, timeout=20):
    end = time.time() + timeout
    while time.time() < end:
        c = local("/internal/debug/call", method="GET").get("call")
        if c and len(c["jobs"]) >= n_jobs:
            return c
        time.sleep(0.2)
    return None


def q(job):
    return f"?jid={job['id']}&k={job['secret']}"


def answer_call(call):
    """Trial-style: first voice fetch is unsigned; authenticated by secret + CallSid."""
    j = call["jobs"][0]
    return twilio("/twilio/voice" + q(j), {"CallSid": call["sid"], "CallStatus": "in-progress"}, signed=False)


def say(call, job, text):
    return twilio("/twilio/gather" + q(job), {"CallSid": call["sid"], "SpeechResult": text, "Confidence": "0.9"})


def end_call(call, status="completed"):
    j = call["jobs"][0]
    return twilio("/twilio/status" + q(j), {"CallSid": call["sid"], "CallStatus": status, "CallDuration": "30"})


def no_call_now():
    time.sleep(0.5)
    return local("/internal/debug/call", method="GET").get("call") is None


# ---------------- scenarios ----------------
def scenario_conversation_and_batching():
    print("\n-- question, voice commands, a second question joining the call --")
    ta, a = in_background("/internal/stop", {"session_id": "A", "cwd": "C:/w/alpha",
                                             "last_assistant_message": "I fixed the header. Should the button be red or blue?"})
    call = wait_call()
    check("call placed after grace period", call)
    code, xml = answer_call(call)
    check("unsigned trial voice fetch accepted with secret+CallSid", code == 200 and "alpha" in xml, xml[:200])
    check("question is read out", "red or blue" in xml)
    tb, b = in_background("/internal/stop", {"session_id": "B", "cwd": "C:/w/beta",
                                             "last_assistant_message": "Deploy finished. Anything else?"})
    call = wait_call(n_jobs=2)
    check("second question joined the call in progress", call and len(call["jobs"]) == 2)
    ja, jb = call["jobs"][0], call["jobs"][1]
    _, xml = say(call, ja, "repeat")
    check("'repeat' re-reads the question", "red or blue" in xml)
    _, xml = say(call, ja, "details")
    check("'details' reads the full message", "fixed the header" in xml)
    _, xml = say(call, ja, "Blue blue.")
    check("doubled recognition 'Blue blue.' read back as 'Blue.'", "I have: Blue." in xml, xml[:300])
    _, xml = say(call, ja, "No.")
    check("'no' at read-back lets you answer again", "Your answer, sir?" in xml)
    _, xml = say(call, ja, "Make it red")
    _, xml = say(call, ja, "Yes.")
    check("confirming moves on to the next question", "Next." in xml and "beta" in xml, xml[:300])
    ta.join(5)
    check("Stop hook A receives the answer", a.get("res", {}).get("answer") == "Make it red", a)
    _, xml = say(call, jb, "skip")
    check("'skip' ends the call when nothing is left", "Goodbye" in xml and "<Hangup" in xml)
    tb.join(5)
    check("Stop hook B gets no answer (skipped)", "answer" not in b.get("res", {}) and b.get("res"), b)
    end_call(call)
    time.sleep(0.5)


def scenario_merge_sessions_due_close_together():
    print("\n-- two sessions due a moment apart -> one call --")
    ta, a = in_background("/internal/stop", {"session_id": "M1", "cwd": "C:/w/one", "last_assistant_message": "Ship it?"})
    time.sleep(0.4)
    tb, b = in_background("/internal/stop", {"session_id": "M2", "cwd": "C:/w/two", "last_assistant_message": "Rename it?"})
    call = wait_call()
    check("one call placed for both sessions", call and len(call["jobs"]) == 2, call)
    _, xml = answer_call(call)
    check("greeting says there are 2 things", "two matters for you" in xml, xml[:200])
    j1, j2 = call["jobs"]
    say(call, j1, "Yes ship it")
    _, xml = say(call, j1, "yes")
    check("goes straight on to the second session", "Next." in xml and "two" in xml)
    say(call, j2, "Call it beta")
    _, xml = say(call, j2, "yes")
    check("hangs up after the last one", "<Hangup" in xml)
    ta.join(5), tb.join(5)
    check("both sessions get their own answer", a.get("res", {}).get("answer") == "Yes ship it"
          and b.get("res", {}).get("answer") == "Call it beta", (a, b))
    end_call(call)
    time.sleep(0.5)


def scenario_join_ringing_call():
    print("\n-- a session due while the phone is ringing joins that call --")
    ta, a = in_background("/internal/stop", {"session_id": "R1", "cwd": "C:/w/r1", "last_assistant_message": "A?"})
    call = wait_call()
    check("call is ringing with one item", call and len(call["jobs"]) == 1 and not call["answered"])
    tb, b = in_background("/internal/stop", {"session_id": "R2", "cwd": "C:/w/r2", "last_assistant_message": "B?"})
    call = wait_call(n_jobs=2)
    check("second session joined the ringing call", call and len(call["jobs"]) == 2)
    _, xml = answer_call(call)
    check("greeting counts both", "two matters for you" in xml, xml[:200])
    say(call, call["jobs"][0], "skip")
    say(call, call["jobs"][1], "skip")
    end_call(call)
    ta.join(5), tb.join(5)
    time.sleep(0.5)


def scenario_other_device():
    print("\n-- using Claude from another device (phone app) --")
    # Our own phone-answer wake-up must NOT count as phone-app use.
    t, r = in_background("/internal/stop", {"session_id": "W", "cwd": "C:/w/w", "last_assistant_message": "Q?"})
    call = wait_call()
    answer_call(call)
    say(call, call["jobs"][0], "go ahead")
    say(call, call["jobs"][0], "yes")
    t.join(5)
    end_call(call)
    time.sleep(0.5)
    local("/internal/typed", {"session_id": "W", "pc_idle_seconds": 999})
    st = local("/internal/status", method="GET")
    check("the wake-up after a phone answer doesn't count as phone-app use", not st["paused"], st)
    # A real message sent while the PC is idle = you're on another device.
    local("/internal/typed", {"session_id": "P", "pc_idle_seconds": 999})
    st = local("/internal/status", method="GET")
    check("message while PC idle -> calls held", "another device" in st["paused"], st)
    pr = local("/internal/permission", {"session_id": "P", "cwd": "C:/w/p", "tool_name": "Bash",
                                        "tool_input": {"command": "ls"}})
    check("permission prompt not phoned while on another device", "another device" in str(pr), pr)
    t, r = in_background("/internal/stop", {"session_id": "P", "cwd": "C:/w/p", "last_assistant_message": "Q?"})
    check("Claude finishing doesn't call while on another device", no_call_now() and (time.sleep(1.5) or no_call_now()))
    # Typing at the PC again clears it.
    local("/internal/typed", {"session_id": "P2", "pc_idle_seconds": 1})
    st = local("/internal/status", method="GET")
    check("typing at the PC resumes calls", not st["paused"], st)
    local("/internal/typed", {"session_id": "P"})
    t.join(5)


def scenario_typed_cancels():
    print("\n-- typing cancels --")
    t, r = in_background("/internal/stop", {"session_id": "C", "cwd": "C:/w/gamma", "last_assistant_message": "Q?"})
    time.sleep(0.3)
    local("/internal/typed", {"session_id": "C"})
    t.join(5)
    check("typing in the session cancels the pending call", "typed" in str(r.get("res")), r)
    check("no call was placed", no_call_now())


def scenario_nothing_to_ask():
    print("\n-- nothing to ask --")
    t, r = in_background("/internal/stop", {"session_id": "N", "cwd": "C:/w/nu",
                                            "last_assistant_message": "Done. The tests pass and it's pushed."})
    t.join(10)
    check("a message that asks nothing ends without a call", "nothing to ask" in str(r.get("res")), r)
    check("no call was placed (nothing to ask)", no_call_now())
    t, r = in_background("/internal/stop", {"session_id": "N2", "cwd": "C:/w/nu", "question": "",
                                            "last_assistant_message": "Should I push?"})
    t.join(10)
    check("the hook's own 'nothing to ask' is respected", "nothing to ask" in str(r.get("res")), r)


def scenario_permission():
    print("\n-- destructive permission --")
    t, r = in_background("/internal/permission", {"session_id": "D", "cwd": "C:/w/delta", "tool_name": "Bash",
                                                  "tool_input": {"command": "rm -rf build", "description": "Clean"}})
    call = wait_call()
    _, xml = answer_call(call)
    check("permission call explains the command", "rm dash r f build" in xml and "confirm approve" in xml, xml[:300])
    j = call["jobs"][0]
    _, xml = say(call, j, "Yes")
    check("plain 'yes' is not enough for destructive commands", "Yes isn't enough" in xml)
    _, xml = say(call, j, "Confirm, approve.")
    t.join(5)
    check("'confirm approve' allows it", r.get("res", {}).get("decision") == "allow", r)
    end_call(call)
    time.sleep(0.5)

    t, r = in_background("/internal/permission", {"session_id": "D2", "cwd": "C:/w/delta", "tool_name": "Bash",
                                                  "tool_input": {"command": "npm test"}})
    call = wait_call()
    answer_call(call)
    say(call, call["jobs"][0], "No")
    t.join(5)
    check("'no' denies a permission", r.get("res", {}).get("decision") == "deny", r)
    end_call(call)
    time.sleep(0.5)


def scenario_ask():
    print("\n-- AskUserQuestion by phone --")
    tool_input = {"questions": [
        {"question": "Which database?", "header": "DB", "multiSelect": False,
         "options": [{"label": "Postgres", "description": ""}, {"label": "SQLite", "description": ""}]},
        {"question": "Which extras?", "header": "Extras", "multiSelect": True,
         "options": [{"label": "Auth", "description": ""}, {"label": "Billing", "description": ""},
                     {"label": "Search", "description": ""}]}]}
    t, r = in_background("/internal/ask", {"session_id": "E", "cwd": "C:/w/eps", "tool_name": "AskUserQuestion",
                                           "tool_input": tool_input})
    call = wait_call()
    _, xml = answer_call(call)
    check("options are read out", "Option 1: Postgres" in xml and "Question 1 of 2" in xml, xml[:300])
    j = call["jobs"][0]
    _, xml = say(call, j, "the second one")
    check("'the second one' maps to SQLite", "I have: SQLite" in xml, xml[:300])
    _, xml = say(call, j, "yes")
    check("moves to question 2", "Question 2 of 2" in xml)
    _, xml = say(call, j, "auth and search")
    check("multi-select picks two options", "Auth, Search" in xml, xml[:300])
    say(call, j, "yes")
    t.join(5)
    res = r.get("res", {})
    ans = (res.get("updatedInput") or {}).get("answers", {})
    check("answers returned as updatedInput", res.get("decision") == "allow"
          and ans == {"Which database?": "SQLite", "Which extras?": "Auth, Search"}, res)
    end_call(call)
    time.sleep(0.5)


def scenario_no_answer_retry():
    print("\n-- no answer: retry once, then give up --")
    t, r = in_background("/internal/stop", {"session_id": "F", "cwd": "C:/w/phi", "last_assistant_message": "Q?"})
    call = wait_call()
    end_call(call, "no-answer")
    time.sleep(0.5)
    call2 = wait_call()
    check("retried after no answer", call2 and call2["sid"] != call["sid"])
    end_call(call2, "no-answer")
    t.join(8)
    check("gives up after the retry", "gave up" in str(r.get("res")), r)
    time.sleep(0.5)
    sent = [m for m in fake_relay["sent"] if m["id"].startswith("missed-")]
    check("each missed call is posted on Discord", len(sent) == 2, sent)
    if len(sent) == 2:
        first, last = sent
        check("first: when it called, and when it calls again",
              "you didn't answer" in first["lines"][0] and "once more at" in first["lines"][1], first)
        check("it says what was waiting, and where",
              first["fields"][0]["name"] == "Waiting for your reply · phi" and first["fields"][0]["value"] == "Q?", first)
        check("second: it has stopped calling", "stopped calling" in last["lines"][1] and last["id"] != first["id"], last)


def scenario_voicemail():
    print("\n-- your voicemail answers: hang up, call again later --")
    t, r = in_background("/internal/stop", {"session_id": "V", "cwd": "C:/w/vee", "last_assistant_message": "Q?"})
    call = wait_call()
    answer_call(call)
    _, xml = say(call, call["jobs"][0], "Ο συνδρομητής που καλέσατε δεν είναι διαθέσιμος. Αφήστε το μήνυμά σας.")
    check("the voicemail greeting ends the call, silently", "<Hangup" in xml and "<Say" not in xml, xml)
    c = local("/internal/debug/call", method="GET").get("call")
    check("the call is marked as voicemail", c and c.get("voicemail"), c)
    end_call(call)
    time.sleep(0.5)
    call2 = wait_call()
    check("called again later, like a missed call", call2 and call2["sid"] != call["sid"], call2)
    vm = [m for m in fake_relay["sent"] if m["id"].startswith("missed-") and "voicemail" in m["lines"][0]]
    check("Discord says your voicemail answered", len(vm) == 1, fake_relay["sent"][-1:])
    answer_call(call2)
    say(call2, call2["jobs"][0], "Blue.")
    _, xml = say(call2, call2["jobs"][0], "Yes.")
    end_call(call2)
    t.join(8)
    check("your answer on the second call gets through", "Blue" in str(r.get("res")), r)


def scenario_silent_call():
    print("\n-- answered, but no reply in two tries: on Discord too --")
    t, r = in_background("/internal/stop", {"session_id": "S", "cwd": "C:/w/sigma", "last_assistant_message": "Ship it?"})
    call = wait_call()
    answer_call(call)
    _, xml = say(call, call["jobs"][0], "")
    check("first silence: asks again", "<Gather" in xml, xml)
    _, xml = say(call, call["jobs"][0], "")
    check("second silence: leaves it", "<Gather" not in xml and "<Hangup" in xml, xml)
    end_call(call)
    t.join(8)
    time.sleep(0.5)
    sent = [m for m in fake_relay["sent"] if m["id"] == f"missed-{call['jobs'][0]['id']}-2"]
    check("a call with no reply heard is posted on Discord",
          sent and "couldn't hear a reply" in sent[0]["lines"][0] and "stopped calling" in sent[0]["lines"][1], sent)


def scenario_snooze():
    print("\n-- snooze by voice --")
    t, r = in_background("/internal/stop", {"session_id": "G", "cwd": "C:/w/g", "last_assistant_message": "Q?"})
    call = wait_call()
    answer_call(call)
    _, xml = say(call, call["jobs"][0], "Stop calling me")
    check("'stop calling' snoozes for an hour", "next hour" in xml and "<Hangup" in xml)
    end_call(call)
    t.join(5)
    pr = local("/internal/permission", {"session_id": "G2", "cwd": "C:/w/g", "tool_name": "Bash",
                                        "tool_input": {"command": "ls"}})
    check("while snoozed, permission requests return at once (dialog shows)", "snoozed" in str(pr), pr)


def scenario_security():
    print("\n-- security --")
    t, r = in_background("/internal/stop", {"session_id": "H", "cwd": "C:/w/h", "last_assistant_message": "Q?"})
    call = wait_call()
    j = call["jobs"][0]
    code, _ = twilio(f"/twilio/voice?jid={j['id']}&k=wrongsecret", {"CallSid": call["sid"]}, signed=False)
    check("unsigned request with wrong secret -> 403", code == 403)
    code, _ = twilio("/twilio/voice" + q(j), {"CallSid": "CA" + "1" * 32}, signed=False)
    check("unsigned request with wrong CallSid -> 403", code == 403)
    code, _ = twilio("/twilio/gather" + q(j), {"CallSid": call["sid"], "SpeechResult": "rm"}, sig="AAAA")
    check("bad signature -> 403", code == 403)
    code, _ = http("POST", "/internal/typed", {"session_id": "x"})
    check("internal endpoint without token -> 403", code == 403)
    code, _ = http("POST", "/internal/typed", {"session_id": "x"}, {"X-Local-Token": LOCAL, "CF-Ray": "abc"})
    check("internal endpoint via tunnel (cf-ray) -> 403", code == 403)
    local("/internal/typed", {"session_id": "H"})
    end_call(call)
    t.join(5)


ALERT_PORT = 8798
fake_relay = {"alerts": [], "polls": 0, "sent": []}


def start_fake_relay():
    """The relay's pc.php, as the PC's call server sees it: alerts the board left there."""
    from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

    class H(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def do_POST(self):
            raw = self.rfile.read(int(self.headers.get("Content-Length") or 0))
            signed = len(self.headers.get("X-Board-Sig", "")) == 64
            if self.path == "/relay/send.php" and signed:
                fake_relay["sent"].append(json.loads(raw))
                body = b'{"ok": true, "msg": "1"}'
                self.send_response(200)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            ok = self.path == "/relay/pc.php" and signed
            fake_relay["polls"] += ok
            body = json.dumps({"ok": True, "alerts": fake_relay["alerts"]} if ok else {"error": "no"}).encode()
            self.send_response(200 if ok else 401)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    srv = ThreadingHTTPServer(("127.0.0.1", ALERT_PORT), H)
    threading.Thread(target=srv.serve_forever, daemon=True).start()


def scenario_home_alert():
    print("\n-- home alert from the board: a short call, said twice --")
    alert = {"id": "a1", "made": int(time.time()), "text": "A watched phone has just joined your Wi-Fi."}
    fake_relay["alerts"] = [alert]
    call = wait_call(timeout=10)
    check("the PC phones about the board's alert", call and call["jobs"][0].get("kind") == "alert", call)
    fake_relay["alerts"] = [alert]  # still listed on the next poll: not phoned twice
    _, xml = answer_call(call)
    check("the alert is said twice, then the call ends",
          xml.count("A watched phone has just joined your Wi-Fi.") == 2 and "<Hangup" in xml and "<Gather" not in xml, xml)
    end_call(call)
    time.sleep(1.5)
    check("the same alert isn't phoned again", no_call_now())
    fake_relay["alerts"] = [dict(alert, id="old", made=int(time.time()) - 900)]
    time.sleep(1.5)
    check("an alert older than 10 minutes isn't phoned", no_call_now())
    fake_relay["alerts"] = []
    check("it checks the relay with a signed request", fake_relay["polls"] >= 3, fake_relay["polls"])


def main():
    start_fake_relay()
    state = Path(tempfile.mkdtemp(prefix="callme-sim-"))
    (state / "public_url").write_text(PUBLIC)
    (state / "local_token").write_text(LOCAL)
    env = dict(os.environ, CALLME_STATE_DIR=str(state), CALLME_LOG_FILE=str(state / "sim.log"),
               CALLME_DRY_RUN="1", CALLME_OVERRIDE_PORT=str(PORT), CALLME_OVERRIDE_PROVIDER="twilio", CALLME_OVERRIDE_VOICEMAIL_DETECT="true",
               CALLME_OVERRIDE_IDLE_MINUTES_BEFORE_CALL="0.01", CALLME_OVERRIDE_RETRY_MINUTES="0.01",
               CALLME_OVERRIDE_CALL_ONLY_WHEN_AWAY_FROM_PC="false", CALLME_OVERRIDE_SUMMARIZER="heuristic",
               CALLME_OVERRIDE_MAX_CALLS_PER_HOUR="50", CALLME_OVERRIDE_BATCH_SECONDS="5", CALLME_OVERRIDE_QUIET_HOURS="none",
               CALLME_OVERRIDE_TWILIO_ACCOUNT_SID=ACCT, CALLME_OVERRIDE_TWILIO_AUTH_TOKEN=TOKEN_TW,
               CALLME_ALERT_TEST="1", CALLME_OVERRIDE_RELAY_URL=f"http://127.0.0.1:{ALERT_PORT}/relay",
               CALLME_OVERRIDE_RELAY_BOARD_SECRET="sim-secret", CALLME_OVERRIDE_ALERT_POLL_SECONDS="0.5")
    srv = subprocess.Popen([sys.executable, "-m", "uvicorn", "server:app", "--port", str(PORT), "--log-level",
                            "warning"], cwd=BASE, env=env)
    try:
        for _ in range(50):
            try:
                if http("GET", "/health")[0] == 200:
                    break
            except OSError:
                time.sleep(0.2)
        scenario_conversation_and_batching()
        scenario_merge_sessions_due_close_together()
        scenario_join_ringing_call()
        scenario_typed_cancels()
        scenario_nothing_to_ask()
        scenario_other_device()
        scenario_permission()
        scenario_ask()
        scenario_no_answer_retry()
        scenario_voicemail()
        scenario_silent_call()
        scenario_security()
        scenario_home_alert()
        scenario_snooze()  # last: leaves the sim server snoozed
    finally:
        srv.terminate()
        shutil.rmtree(state, ignore_errors=True)
    failed = [n for n, ok in results if not ok]
    print(f"\n{len(results) - len(failed)}/{len(results)} passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
