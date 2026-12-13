"""callme_watch.py: with the call server off, an alert the board left on the relay starts the server,
and the server phones about it. Fake relay, dry-run server, no real calls."""
import json
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sim_test as S  # noqa: E402  (fake relay, helpers, ports)

state = Path(tempfile.mkdtemp(prefix="callme-watch-"))
(state / "public_url").write_text(S.PUBLIC)
(state / "local_token").write_text(S.LOCAL)
RELAY = f"http://127.0.0.1:{S.ALERT_PORT}/relay"
os.environ.update(CALLME_STATE_DIR=str(state), CALLME_OVERRIDE_PORT=str(S.PORT))
import callme_watch as W  # noqa: E402

W.LOG = state / "watch.log"


def main():
    S.start_fake_relay()
    alert = {"id": "w1", "made": int(time.time()), "text": "Your phone has left home."}

    print("-- the watcher, call server off --")
    S.check("sees the server is off", not W.server_up())
    S.fake_relay["alerts"] = [alert]
    got = W.waiting_alerts("sim-secret", RELAY)
    S.check("collects the board's alert from the relay (signed)", got == [alert], got)
    ran = []

    class Done:
        returncode, stdout, stderr = 0, "Ready.", ""

    W.subprocess.run = lambda args, **kw: ran.append(args) or Done()
    W.start_server(got)
    S.check("starts the call server (no Claude window)", ran and ran[0][-2:] == ["start", "--no-claude"], ran)
    handed = json.loads((state / "pending_alerts.json").read_text(encoding="utf-8"))
    S.check("hands the alert over in pending_alerts.json", handed == [alert], handed)
    S.fake_relay["alerts"] = []

    print("-- the server, started --")
    env = dict(os.environ, CALLME_LOG_FILE=str(state / "sim.log"), CALLME_DRY_RUN="1",
               CALLME_OVERRIDE_PROVIDER="twilio", CALLME_OVERRIDE_CALL_ONLY_WHEN_AWAY_FROM_PC="false",
               CALLME_OVERRIDE_SUMMARIZER="heuristic", CALLME_OVERRIDE_QUIET_HOURS="none",
               CALLME_OVERRIDE_TWILIO_ACCOUNT_SID=S.ACCT, CALLME_OVERRIDE_TWILIO_AUTH_TOKEN=S.TOKEN_TW,
               CALLME_ALERT_TEST="1", CALLME_OVERRIDE_RELAY_URL=RELAY,
               CALLME_OVERRIDE_RELAY_BOARD_SECRET="sim-secret", CALLME_OVERRIDE_ALERT_POLL_SECONDS="0.5")
    srv = subprocess.Popen([sys.executable, "-m", "uvicorn", "server:app", "--port", str(S.PORT), "--log-level",
                            "warning"], cwd=S.BASE, env=env)
    try:
        for _ in range(50):
            try:
                if S.http("GET", "/health")[0] == 200:
                    break
            except OSError:
                time.sleep(0.2)
        S.check("the watcher now sees it running", W.server_up())
        call = S.wait_call(timeout=10)
        S.check("the server phones about the handed-over alert",
                call and call["jobs"][0].get("kind") == "alert", call)
        S.check("the handoff file is used up", not (state / "pending_alerts.json").exists())
        _, xml = S.answer_call(call)
        S.check("and says it", "Your phone has left home." in xml, xml)
    finally:
        srv.terminate()
        srv.wait(10)
    passed = sum(ok for _, ok in S.results)
    print(f"\n{passed}/{len(S.results)} passed")
    sys.exit(0 if passed == len(S.results) else 1)


if __name__ == "__main__":
    main()
