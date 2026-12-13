"""The PC's own speech recognition on a simulated Telnyx call (no real call is placed).

The test speaks replies with the Windows voice, turns them into phone audio (8 kHz mu-law) and
streams them to the server over the media WebSocket, the way Telnyx does. The phone's recognition
is faked to fail (silence, "Foreign speech.", a wrong answer); the server has to recover the reply
with Whisper. Loads the real model (~1.6 GB, a few seconds). Windows only.

Run:  .venv/Scripts/python.exe tests/sim_local_stt_test.py
"""
import base64
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import warnings
import wave
from pathlib import Path

import numpy as np
from websockets.exceptions import InvalidStatus
from websockets.sync.client import connect

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sim_telnyx_test as T  # noqa: E402  (shared helpers: signed webhooks, the debug call view)

T.PORT = 8797
warnings.filterwarnings("ignore", message=r"connect\(\) must be used", category=DeprecationWarning)
check, results = T.check, T.results


def say_wav(text, path):
    ps = ("Add-Type -AssemblyName System.Speech;"
          "$s = New-Object System.Speech.Synthesis.SpeechSynthesizer;"
          "$f = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(8000, "
          "[System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono);"
          f"$s.SetOutputToWaveFile('{path}', $f); $s.Speak('{text}'); $s.Dispose()")
    subprocess.run(["powershell", "-NoProfile", "-Command", ps], check=True, capture_output=True)
    with wave.open(str(path)) as w:
        return np.frombuffer(w.readframes(w.getnframes()), np.int16)


def ulaw(x):
    """Reference G.711 mu-law encoder (int16 -> bytes)."""
    x = x.astype(np.int32)
    sign = np.where(x < 0, 0x80, 0)
    mag = np.minimum(np.abs(x), 32635) + 0x84
    exp = np.clip(np.floor(np.log2(mag)).astype(np.int32) - 7, 0, 7)
    mant = (mag >> (exp + 3)) & 0x0F
    return (~(sign | (exp << 4) | mant) & 0xFF).astype(np.uint8).tobytes()


def stream_reply(ws, pcm, silence_s=3.0):
    """Like Telnyx: 20 ms media frames of your side of the call (a pause first, while the question plays)."""
    audio = ulaw(np.concatenate([np.zeros(int(8000 * silence_s), np.int16), pcm, np.zeros(4000, np.int16)]))
    for i in range(0, len(audio), 160):
        ws.send(json.dumps({"event": "media", "media": {"track": "inbound", "payload":
                                                        base64.b64encode(audio[i:i + 160]).decode()}}))
    time.sleep(0.3)


def open_stream(xml):
    m = re.search(r'<Stream[^>]*url="wss://[^/]+(/twilio/stream/[^"]+)"', xml)
    if not m:
        return None
    ws = connect(f"ws://127.0.0.1:{T.PORT}{m.group(1)}", open_timeout=10)
    ws.send(json.dumps({"event": "connected", "version": "1.0.0"}))
    ws.send(json.dumps({"event": "start", "start": {"call_control_id": "v3:x",
                                                   "media_format": {"encoding": "PCMU", "sample_rate": 8000, "channels": 1}}}))
    return ws


def main():
    if os.name != "nt":
        print("SKIP: needs the Windows voice to make test audio")
        return
    tmp = Path(tempfile.mkdtemp(prefix="callme-stt-"))
    state = tmp / "state"
    state.mkdir()
    (state / "public_url").write_text(T.PUBLIC)
    (state / "local_token").write_text(T.LOCAL)
    pub = base64.b64encode(bytes(T.KEY.verify_key)).decode()
    env = dict(os.environ, CALLME_STATE_DIR=str(state), CALLME_LOG_FILE=str(state / "sim.log"), CALLME_DRY_RUN="1",
               CALLME_OVERRIDE_PORT=str(T.PORT), CALLME_OVERRIDE_PROVIDER="telnyx", CALLME_OVERRIDE_VOICEMAIL_DETECT="true",
               CALLME_OVERRIDE_TELNYX_PUBLIC_KEY=pub, CALLME_OVERRIDE_TELNYX_APP_ID="app123",
               CALLME_OVERRIDE_TELNYX_FROM_NUMBER="+302100000000", CALLME_OVERRIDE_TELNYX_API_KEY="KEYTEST_x",
               CALLME_OVERRIDE_IDLE_MINUTES_BEFORE_CALL="0.01", CALLME_OVERRIDE_CALL_ONLY_WHEN_AWAY_FROM_PC="false",
               CALLME_OVERRIDE_SUMMARIZER="heuristic", CALLME_OVERRIDE_BATCH_SECONDS="2",
               CALLME_OVERRIDE_QUIET_HOURS="none", CALLME_OVERRIDE_MAX_CALLS_PER_HOUR="50", CALLME_OVERRIDE_AZURE_STT="0",
               CALLME_OVERRIDE_LOCAL_STT_WAIT_SECONDS="30")  # the first use loads the model
    srv = subprocess.Popen([sys.executable, "-m", "uvicorn", "server:app", "--port", str(T.PORT), "--log-level",
                            "warning"], cwd=T.BASE, env=env)
    try:
        for _ in range(50):
            try:
                if T.http("GET", "/health")[0] == 200:
                    break
            except OSError:
                time.sleep(0.2)
        deploy = say_wav("Deploy tomorrow morning.", tmp / "deploy.wav")
        yes = say_wav("Yes, that''s right.", tmp / "yes.wav")
        allow = say_wav("Yes, allow it.", tmp / "allow.wav")

        print("-- question: the phone mishears, the PC gets it --")
        t, r = T.bg("/internal/stop", {"session_id": "L1", "cwd": "C:/w/app",
                                       "last_assistant_message": "Ready. Should I deploy now or tomorrow?"})
        call = T.wait_call()
        j = call["jobs"][0]
        sid = {"CallSid": "v3:local-1"}
        code, xml = T.telnyx("/twilio/voice" + T.q(j), sid)
        check("first TeXML starts the audio stream (PCMU, inbound only)",
              "<Start><Stream" in xml and 'codec="PCMU"' in xml and 'track="inbound_track"' in xml, xml)
        bad = re.sub(r"(/twilio/stream/[0-9a-f]+/)[0-9a-f]+", r"\g<1>" + "0" * 32, xml)
        try:
            open_stream(bad).close()
            check("stream with the wrong key refused", False)
        except InvalidStatus as e:
            check("stream with the wrong key refused", e.response.status_code in (403, 1008), e)
        ws = open_stream(xml)
        check("stream accepted with the call's key", ws is not None)
        stream_reply(ws, deploy)
        t0 = time.time()
        code, xml = T.telnyx("/twilio/gather" + T.q(j), dict(sid, SpeechResult="The play no.", Confidence="0.71"))
        check("free answer: the PC's version is read back",
              re.search(r"I have: deploy tomorrow morning", xml, re.I), xml)
        print(f"   (took {time.time() - t0:.1f}s including loading the model)")
        stream_reply(ws, yes)
        t0 = time.time()
        code, xml = T.telnyx("/twilio/gather" + T.q(j), dict(sid, SpeechResult="Foreign speech.", Confidence="0.06"))
        check(f"gave-up recognition replaced: 'yes' confirms ({time.time() - t0:.1f}s)",
              "Goodbye" in (xml or "") or "<Hangup" in (xml or ""), xml)
        t.join(10)
        check("answer delivered to Claude", "deploy tomorrow morning" in str(r.get("res", {}).get("answer", "")).lower(), r)
        ws.close()
        T.telnyx("/twilio/status" + T.q(j), dict(sid, CallStatus="completed"))
        time.sleep(0.5)

        print("-- permission: the phone hears nothing --")
        t, r = T.bg("/internal/permission", {"session_id": "L2", "cwd": "C:/w/app", "tool_name": "Read",
                                             "tool_input": {"file_path": "C:/w/app/notes.txt"}})
        call = T.wait_call()
        j = call["jobs"][0]
        sid = {"CallSid": "v3:local-2"}
        code, xml = T.telnyx("/twilio/voice" + T.q(j), sid)
        ws = open_stream(xml)
        stream_reply(ws, allow)
        t0 = time.time()
        code, xml = T.telnyx("/twilio/gather" + T.q(j), sid)  # empty: the phone heard nothing
        t.join(10)
        check(f"permission allowed from the PC's recognition ({time.time() - t0:.1f}s)",
              (r.get("res") or {}).get("decision") == "allow", (r, xml))
        ws.close()
        T.telnyx("/twilio/status" + T.q(j), dict(sid, CallStatus="completed"))
        time.sleep(0.5)

        print("-- silence stays silence --")
        t, r = T.bg("/internal/stop", {"session_id": "L3", "cwd": "C:/w/app", "last_assistant_message": "Done. Next?"})
        call = T.wait_call()
        j = call["jobs"][0]
        sid = {"CallSid": "v3:local-3"}
        code, xml = T.telnyx("/twilio/voice" + T.q(j), sid)
        ws = open_stream(xml)
        stream_reply(ws, np.zeros(8000 * 3, np.int16))
        code, xml = T.telnyx("/twilio/gather" + T.q(j), sid)
        check("nothing said: still 'didn't catch that'", "didn't catch that" in xml, xml)
        ws.close()
        T.local("/internal/typed", {"session_id": "L3"})  # done before the call ends: no call-back
        T.telnyx("/twilio/status" + T.q(j), dict(sid, CallStatus="completed"))
        t.join(5)

        print("-- voicemail answers: the PC hears it and hangs up --")
        greeting = say_wav("The person you have called is not available. Please leave a message after the tone.",
                           tmp / "vm.wav")
        tone = (8000 * np.sin(2 * np.pi * 1000 * np.arange(4000) / 8000)).astype(np.int16)
        t, r = T.bg("/internal/stop", {"session_id": "L4", "cwd": "C:/w/vm", "last_assistant_message": "Done. Next?"})
        for _ in range(50):  # the last scenario's call may still be the current one for a moment
            call = T.wait_call()
            if call and not call["jobs"][0].get("final"):
                break
            time.sleep(0.2)
        j = call["jobs"][0]
        sid = {"CallSid": "v3:local-4"}
        code, xml = T.telnyx("/twilio/voice" + T.q(j), dict(sid, AccountSid="acct-1"))
        ws = open_stream(xml)
        stream_reply(ws, np.concatenate([greeting, tone]), silence_s=0.3)
        c = None
        for _ in range(60):
            c = T.local("/internal/debug/call", method="GET").get("call")
            if c and c.get("voicemail"):
                break
            time.sleep(0.25)
        check("the PC recognises the voicemail and hangs up", c and c.get("voicemail"), c)
        code, xml = T.telnyx("/twilio/gather" + T.q(j), sid)
        check("anything after that just hangs up", "<Hangup" in xml and "<Say" not in xml, xml)
        ws.close()
        T.telnyx("/twilio/status" + T.q(j), dict(sid, CallStatus="completed"))
        time.sleep(0.5)
        T.local("/internal/typed", {"session_id": "L4"})  # the retry would come in 10 minutes
        t.join(5)
        log = (state / "sim.log").read_text(encoding="utf-8", errors="replace")
        check("log says when the PC's version was used", "heard on the PC" in log, log[-1500:])
        check("log says why it was voicemail", "Reached your voicemail" in log and "calling again" in log, log[-1500:])
    finally:
        srv.terminate()
        shutil.rmtree(tmp, ignore_errors=True)
    failed = [n for n, ok in results if not ok]
    print(f"\n{len(results) - len(failed)}/{len(results)} passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
