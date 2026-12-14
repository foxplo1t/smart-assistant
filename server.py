"""Call-me server: receives hook requests locally, places Twilio calls, handles the call webhooks.

Flow: a hook (Stop / PermissionRequest) POSTs to /internal/*, which creates a *job* with an asyncio
future and waits on it. Jobs are placed into calls by a single worker (one call at a time). Jobs
that become due while you're already on a call are added to that call. Your spoken answer resolves
the job's future, the hook returns, and Claude wakes with the answer.
"""
import asyncio
import base64
import collections
import hmac
import json
import os
import secrets
import subprocess
import sys
import time
from datetime import datetime, timedelta, timezone
import urllib.error
import urllib.request
import uuid
from contextlib import asynccontextmanager
from pathlib import Path

import numpy as np
from fastapi import FastAPI, HTTPException, Request, WebSocket, WebSocketDisconnect
from fastapi.responses import JSONResponse, Response
from twilio.twiml.voice_response import VoiceResponse

import config
import local_stt
import voicemail
import phrases as P
import providers
import relay_link
import speech

log = config.get_logger()

jobs = {}  # job id -> job dict
waiters = {}  # session_id -> (task, job): Stop-hook jobs in their grace period
typed_at = {}  # session_id -> last time you typed there
titles = {}  # session_id -> session title (when Claude Code provides one)
call_times = []  # timestamps of placed calls (rate limit)
state = {"call": None, "tunnel_failures": 0, "remote_at": 0.0}
PROV = providers.get()
delivered_at = {}  # session_id -> when we last woke it with a phone answer
queue = None
FINAL_STATUSES = ("completed", "busy", "no-answer", "failed", "canceled")
HINTS = "yes, no, repeat, details, skip, confirm approve, option one, option two, option three"


# =============================== helpers ===============================
def where(job):
    t = job.get("title") or titles.get(job.get("session_id"))
    return f"{job['folder']}" + (f", in the session {t}" if t else "")


def user_acted(job):
    if job["kind"] in ("test", "alert"):
        return False
    return job["future"].done() or typed_at.get(job["session_id"], 0) > job["t0"]


def on_other_device():
    """True while you're using Claude from another device (e.g. the phone app): a message arrived
    while this PC was idle, it's less than REMOTE_QUIET_MINUTES ago, and the PC is still untouched."""
    if not config.REMOTE_QUIET_MINUTES or not state["remote_at"]:
        return False
    since = time.time() - state["remote_at"]
    return since < config.REMOTE_QUIET_MINUTES * 60 and config.pc_idle_seconds() >= since - 5


def last_active():
    """When you last showed you're up: a message to Claude from any device, or input on this PC."""
    return max([time.time() - config.pc_idle_seconds(), state.get("remote_at") or 0.0] + list(typed_at.values()))


def paused_reason():
    return (config.calls_paused(last_active()) or
            ("you're using Claude on another device" if on_other_device() else ""))


def resolve(job, **result):
    f = job.get("future")
    if f is not None and not f.done():
        f.set_result(result or {"reason": "done"})


def finish(job, outcome, **result):
    job["final"] = True
    job["outcome"] = outcome
    resolve(job, **(result or {"reason": outcome}))
    log.info(f"Job {job['id']} ({job['kind']}, {job['folder']}): {outcome}")


async def local_only(request: Request):
    await request.body()  # read it first: refusing with an unread body can reset the connection
    if request.headers.get("cf-ray") or request.headers.get("cf-connecting-ip"):
        raise HTTPException(403)
    tok = config.local_token()
    if not tok or not hmac.compare_digest(request.headers.get("x-local-token", ""), tok):
        raise HTTPException(403)


def pin_call_sid(job, sid):
    call = job.get("call") or {}
    call["sid"] = sid
    for j in call.get("jobs", [job]):
        j["call_sid"] = sid
    log.info(f"Call id learned from first webhook: {sid}")


async def twilio_params(request: Request):
    """Authenticate a provider webhook and return its params.

    Signed requests must carry a valid signature (X-Twilio-Signature, or Telnyx's Ed25519 headers once
    TELNYX_PUBLIC_KEY is set). Requests without any signature (Twilio's trial proxy; Telnyx before the
    public key is configured) are accepted only if the per-job 128-bit secret in the URL matches and the
    CallSid matches the call we placed. When the provider didn't return a CallSid at placement (Telnyx),
    the first secret-authenticated request pins it, and every later request must match it.
    """
    raw = await request.body()
    params = providers.parse_body(raw, request.headers.get("content-type", ""))
    url = config.public_url() + request.url.path + (f"?{request.url.query}" if request.url.query else "")
    what = f"{request.url.path} (ua={request.headers.get('user-agent', '')})"
    verdict = PROV.verify(request, raw, url, params)
    if verdict is True:
        signed_job = jobs.get(request.query_params.get("jid", ""))
        if signed_job and str(signed_job.get("call_sid", "")).startswith("pending-") and providers.call_id(params):
            pin_call_sid(signed_job, providers.call_id(params))
        return params
    if verdict is False:
        log.warning(f"Rejected {what}: invalid signature")
        raise HTTPException(403, "invalid signature")
    job = jobs.get(request.query_params.get("jid", ""))
    for _ in range(50):  # the call may still be being placed; wait for its id
        if not job or job.get("call_sid"):
            break
        await asyncio.sleep(0.1)
    sid = providers.call_id(params)
    if job is not None and hmac.compare_digest(request.query_params.get("k", ""), job["secret"]) \
            and PROV.account_ok(params) and sid:
        if str(job.get("call_sid", "")).startswith("pending-"):  # pin the real CallSid on first contact
            pin_call_sid(job, sid)
        if sid == job.get("call_sid"):
            return params
    log.warning(f"Rejected {what}: unsigned and secret/CallSid did not match")
    raise HTTPException(403, "unauthenticated")


# =============================== TwiML ===============================
def act(job, path):
    return f"{config.public_url()}/twilio/{path}?jid={job['id']}&k={job['secret']}"


def twiml(vr):
    return Response(str(vr), media_type="application/xml")


def stream_url(job):
    """Where the provider sends your side of the call (see media_stream)."""
    base = config.public_url()
    base = "wss://" + base[len("https://"):] if base.startswith("https://") else base.replace("http://", "ws://", 1)
    return f"{base}/twilio/stream/{job['id']}/{job['secret']}"


def ask(job, text):
    """Say text, then listen; the reply goes to /twilio/gather for this job."""
    hints = HINTS
    if job["kind"] == "ask":
        labels = [o.get("label", "") for o in job["questions"][job["qi"]].get("options") or []]
        hints = ", ".join([*labels, HINTS])[:900]
    call = job.get("call")
    stream = None
    if call is not None:
        if local_stt.ENABLED and not call.get("stream_started"):
            call["stream_started"] = True  # once per call; it runs until the call ends
            stream = stream_url(job)
        call["listen_from"] = time.time()  # your reply to this is in the audio from here on
    quick = job["stage"] == "confirm" or job["kind"] in ("permission", "ask")
    return Response(PROV.gather(act(job, "gather"), text, hints, stream, quick=quick), media_type="application/xml")


def say(node, text):
    providers.say_parts(node, text)


def hangup(text):
    vr = VoiceResponse()
    say(vr, text)
    vr.hangup()
    return twiml(vr)


def current_question(job):
    """What to (re)ask for this job given its stage."""
    if job["stage"] == "confirm":
        if job["kind"] == "ask":
            return P.readback_choice(", ".join(job["candidate"]))
        return P.readback(job["candidate"])
    if job["kind"] == "ask":
        return speech.ask_prompt(job["questions"][job["qi"]], job["qi"] + 1, len(job["questions"]))
    return job["question"]


def next_or_hangup(job, said):
    """Move the call on to its next pending job, or say goodbye."""
    call = job.get("call") or {}
    for nxt in call.get("jobs", []):
        if nxt.get("final"):
            continue
        if user_acted(nxt):
            finish(nxt, "skipped: you already responded")
            continue
        nxt["stage"] = "answer"
        return ask(nxt, f"{said} {P.NEXT} {nxt['intro']} {current_question(nxt)}")
    call["ended"] = True
    return hangup(f"{said} {P.GOODBYE}")


# =============================== jobs ===============================
def new_job(p, kind, **extra):
    job = dict(id=uuid.uuid4().hex[:12], secret=secrets.token_hex(16), kind=kind,
               session_id=p.get("session_id"), folder=Path(p.get("cwd") or ".").name or "your project",
               title=p.get("session_title"), t0=time.time(), attempt=1, destructive=False,
               future=asyncio.get_running_loop().create_future(), stage="answer", candidate=None,
               readbacks=0, silences=0, final=False, outcome=None, details="", qi=0, answers={})
    job.update(extra)
    jobs[job["id"]] = job
    return job


async def enqueue(job):
    paused = paused_reason()
    if paused and job["kind"] != "test":
        finish(job, f"not called: {paused}")
        return
    call = state["call"]
    if call and call.get("sid") and not call.get("ended"):  # ringing or in progress: join it
        job["call"] = call
        job["call_sid"] = call["sid"]
        if job["attempt"] < call["jobs"][0]["attempt"]:
            job["attempt"] = call["jobs"][0]["attempt"]
        call["jobs"].append(job)
        log.info(f"Added job {job['id']} ({job['folder']}) to the current call")
        return
    await queue.put(job)


def due_soon(within):
    """Other sessions whose grace period ends within `within` seconds (so we can call once)."""
    now = time.time()
    return [j for _, j in waiters.values()
            if not j.get("final") and not j.get("queued") and j["t0"] + config.IDLE_MINUTES * 60 <= now + within]


async def stop_waiter(job, p):
    """Grace period (what's left of it: the hook usually waited it out already), then wait until you're
    away from the PC and calls are allowed, then queue."""
    await asyncio.sleep(max(0.0, job["t0"] + config.IDLE_MINUTES * 60 - time.time()))
    deadline = job["t0"] + 50 * 60  # the Stop hook itself times out after an hour
    while True:
        if user_acted(job):
            return
        away = not config.AWAY_CHECK or config.pc_idle_seconds() >= config.IDLE_MINUTES * 60
        paused = paused_reason()
        if away and not paused:
            break
        if paused == "turned off":
            finish(job, "not called: turned off")
            return
        if time.time() > deadline:
            finish(job, "not called: " + (paused or "you stayed at the PC"))
            return
        await asyncio.sleep(15)
    msg = p.get("last_assistant_message") or speech.last_assistant_text(p.get("transcript_path"))
    question = p.get("question")  # hook.py worked it out before starting this server
    if question is None:
        question = await asyncio.to_thread(speech.question_from, msg)
    if not question:
        finish(job, "not called: nothing to ask")
        return
    job.update(question=question, details=msg, intro=P.regarding(where(job)), queued=True)
    log.info(f"Queueing job {job['id']}: {job['intro']} {question}")
    await enqueue(job)


async def retry_later(batch):
    await asyncio.sleep(config.RETRY_MINUTES * 60)
    for job in batch:
        if user_acted(job):
            finish(job, "retry cancelled: you responded")
        else:
            job["attempt"] = 2
            await enqueue(job)


# =============================== calling ===============================
def tunnel_ok():
    url = config.public_url()
    if config.DRY_RUN:
        return bool(url)
    if not url:
        return False
    try:
        with urllib.request.urlopen(url + "/health", timeout=10) as r:
            return r.status == 200
    except (urllib.error.URLError, OSError):
        return False


def restart_tunnel():
    log.warning("Tunnel unreachable; restarting it")
    r = subprocess.run([sys.executable, str(config.BASE / "manage.py"), "restart-tunnel"],
                       capture_output=True, text=True, timeout=200, creationflags=0x08000000)
    log.info(f"Tunnel restart: {(r.stdout or r.stderr).strip()[-200:]}")
    return tunnel_ok()


async def watchdog():
    while True:
        await asyncio.sleep(180)
        if await asyncio.to_thread(tunnel_ok):
            state["tunnel_failures"] = 0
            continue
        state["tunnel_failures"] += 1
        if state["tunnel_failures"] >= 2 and not state["call"]:
            await asyncio.to_thread(restart_tunnel)
            state["tunnel_failures"] = 0


async def worker():
    while True:
        batch = [await queue.get()]
        while not queue.empty():  # bundle everything already due into one call
            batch.append(queue.get_nowait())
        # A home alert is its own short call, first; questions for Claude follow in another.
        for alert in [j for j in batch if j["kind"] == "alert"]:
            try:
                await run_call([alert])
            except Exception as e:
                log.exception(f"Alert call crashed: {e}")
                finish(alert, f"error: {e}")
            finally:
                state["call"] = None
        batch = [j for j in batch if j["kind"] != "alert"]
        if not batch:
            continue
        # Another session about to be due? Wait for it (up to BATCH_SECONDS) so you get one call.
        deadline = time.time() + config.BATCH_SECONDS
        if batch[0]["kind"] != "test" and due_soon(config.BATCH_SECONDS):
            log.info("Another session is about to need you; waiting briefly to make it one call")
            while time.time() < deadline and due_soon(deadline - time.time()):
                await asyncio.sleep(1)
                while not queue.empty():
                    batch.append(queue.get_nowait())
        try:
            await run_call(batch)
        except Exception as e:
            log.exception(f"Call crashed: {e}")
            for j in batch:
                if not j.get("final"):
                    finish(j, f"error: {e}")
        finally:
            state["call"] = None


async def place_call(first):
    if not config.DRY_RUN:
        local_stt.warm()  # loads while the phone rings
    return await asyncio.to_thread(PROV.place_call, act(first, "voice"), act(first, "status"))


async def run_call(batch):
    batch = [j for j in batch if j["kind"] in ("test", "alert") or not user_acted(j)
             or finish(j, "skipped: you already responded")]
    if not batch:
        return
    now = time.time()
    call_times[:] = [t for t in call_times if t > now - 3600]
    if len(call_times) >= config.MAX_CALLS_PER_HOUR:
        for j in batch:
            finish(j, f"not called: limit of {config.MAX_CALLS_PER_HOUR} calls per hour reached")
        return
    if not await asyncio.to_thread(tunnel_ok) and not await asyncio.to_thread(restart_tunnel):
        for j in batch:
            finish(j, "not called: tunnel is down")
        return
    first = batch[0]
    call = dict(sid=None, jobs=batch, answered=False, ended=False, status=None, done=asyncio.Event())
    state["call"] = call
    for j in batch:
        j["call"] = call
    try:
        sid = await place_call(first)
    except providers.ProviderError as e:
        for j in batch:
            finish(j, f"call failed: {e}")
        return
    call["sid"] = sid
    call_times.append(time.time())
    for j in call["jobs"]:
        j["call_sid"] = sid
    log.info(f"Calling you (attempt {first['attempt']}) with {len(batch)} item(s), call {sid}")

    end = time.time() + 25 * 60
    while time.time() < end and not call["done"].is_set():
        try:
            await asyncio.wait_for(call["done"].wait(), timeout=10)
        except asyncio.TimeoutError:  # status callbacks may be disallowed: poll instead
            status_now = await asyncio.to_thread(PROV.fetch_status, call["sid"])
            if status_now in FINAL_STATUSES:
                call["status"] = status_now
                call["done"].set()
    call["ended"] = True
    call.pop("audio", None)  # the call's audio only ever lives in memory, and only during the call
    left = [j for j in call["jobs"] if not j.get("final")]
    log.info(f"Call {sid} ended ({call['status']}); {len(left)} item(s) unanswered")
    silent = [j for j in call["jobs"] if j.get("outcome") == "no clear speech"]
    if silent:  # answered, but no reply in two tries: you, or a voicemail
        asyncio.create_task(tell_missed(silent, "silent", None))
    if not left:
        return
    if left[0]["attempt"] == 1 and left[0]["kind"] != "test":
        again = datetime.now() + timedelta(minutes=config.RETRY_MINUTES)
        if call.get("voicemail"):
            log.info(f"It was your voicemail; calling again in {config.RETRY_MINUTES:g} minutes")
            asyncio.create_task(retry_later(left))
            asyncio.create_task(tell_missed(left, "voicemail", again))
        elif call["answered"]:  # you hung up early: try the rest again soon
            for j in left:
                j["attempt"] = 2
                await queue.put(j)
        else:
            log.info(f"No answer; retrying in {config.RETRY_MINUTES:g} minutes")
            asyncio.create_task(retry_later(left))
            asyncio.create_task(tell_missed(left, "no answer", again))
    else:
        asyncio.create_task(tell_missed(left, "voicemail" if call.get("voicemail") else "no answer", None))
        for j in left:
            finish(j, "gave up: no answer")


# =============================== missed calls -> Discord ===============================
MISSED_KINDS = {"question": "Waiting for your reply", "permission": "Asking for permission",
                "ask": "Asking you to choose", "test": "Test call"}


def short(text, limit):
    text = " ".join(str(text or "").split())
    if len(text) <= limit:
        return text
    cut = text[:limit]
    end = max(cut.rfind(". "), cut.rfind("? "), cut.rfind("! "))
    return cut[:end + 1] if end > limit // 2 else cut.rsplit(" ", 1)[0] + " …"


MISSED_HOW = {"no answer": "you didn't answer", "voicemail": "your voicemail answered",
              "silent": "I couldn't hear a reply (maybe your voicemail answered)"}


def missed_card(items, why, again):
    """The Discord message for a call you didn't take: what it was about, and what happens next."""
    how = MISSED_HOW[why]
    nxt = ("Test calls aren't called again." if items[0]["kind"] == "test" else
           f"I'll call once more at {again:%H:%M}." if again else
           "I've stopped calling about this. It's still waiting for you in Claude." if why == "silent" else
           "That was the second try, so I've stopped calling about this. It's still waiting for you in Claude.")
    fields = [{"name": f"{MISSED_KINDS[j['kind']]} · {j.get('title') or j['folder']}",
               "value": short(j.get("details") or j.get("question"), 700)} for j in items[:5]]
    if len(items) > 5:
        fields.append({"name": f"And {len(items) - 5} more", "value": "Open Claude on the PC to see them."})
    return {"id": f"missed-{items[0]['id']}-{'1' if again else '2'}",
            "title": "Missed call" if len(items) == 1 else f"Missed call · {len(items)} things waiting",
            "color": "orange", "lines": [f"I called at {datetime.now():%H:%M} and {how}.", nxt], "fields": fields,
            "source": {"name": "Claude, from your PC"},
            "time": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")}


async def tell_missed(jobs_, why, again):
    items = [j for j in jobs_ if j["kind"] in MISSED_KINDS]  # alerts have their own message
    if not items or not config.MISSED_CALL_DISCORD or (config.DRY_RUN and os.getenv("CALLME_ALERT_TEST") != "1"):
        return
    secret = relay_link.board_secret()
    if not secret:
        return
    url = config.env("RELAY_URL") or relay_link.DEFAULT_URL
    try:
        status, j = await asyncio.to_thread(relay_link.post, url, "send", secret, missed_card(items, why, again), 20)
        if status != 200:
            raise RuntimeError(f"HTTP {status} {j}")
        log.info("Missed call posted on Discord")
    except Exception as e:  # noqa: BLE001
        log.warning(f"Couldn't post the missed call on Discord: {e}")


# =============================== voicemail (worked out here, see voicemail.py) ===============================
VM_CHECKS_S = (3.5, 6.5, 10.0)  # seconds after the audio starts


def silent_hangup():
    vr = VoiceResponse()
    vr.hangup()
    return twiml(vr)


async def voicemail_reached(call, why, hang_up=True):
    if call.get("voicemail"):
        return
    call["voicemail"] = True
    log.info(f"Reached your voicemail ({why}); hanging up")
    if not hang_up:
        return  # the webhook answering now hangs up
    try:
        await asyncio.to_thread(PROV.hangup, call["sid"], call.get("account_sid"))
    except Exception as e:  # noqa: BLE001 - the next webhook hangs up instead
        log.warning(f"Couldn't hang up right away ({type(e).__name__}: {e}); hanging up at the next step")


async def watch_for_voicemail(call):
    """The first 10 s of your side of the call: a voicemail beep or greeting ends the call."""
    t0 = time.time()
    for at in VM_CHECKS_S:
        await asyncio.sleep(max(0.0, t0 + at - time.time()))
        if call.get("ended") or call.get("replied") or call.get("voicemail"):
            return
        data = b"".join(chunk for _, chunk in list(call.get("audio") or []))
        if not data:
            continue
        try:
            pcm = local_stt.ulaw_to_pcm16k(data)
            if await asyncio.to_thread(voicemail.has_beep, pcm):
                await voicemail_reached(call, "voicemail beep")
                return
            got = await asyncio.wait_for(asyncio.to_thread(local_stt.transcribe, data, "", 8.0), timeout=10)
        except Exception as e:  # noqa: BLE001 - never let the watch break a call
            log.warning(f"Voicemail check failed: {type(e).__name__}: {e}")
            return
        if got and voicemail.is_voicemail_text(got["text"]) and not call.get("replied"):
            await voicemail_reached(call, f"greeting: {got['text']!r}")
            return


# =============================== local speech recognition ===============================
LOCAL_WAIT_S = float(config.env("LOCAL_STT_WAIT_SECONDS", "4"))
LOCAL_HINT = "Claude."  # a word the phone's recognition keeps mishearing ("Claw"); a list makes Whisper list


async def stt_janitor():
    while True:
        await asyncio.sleep(60)
        if not state["call"] or state["call"].get("ended"):
            await asyncio.to_thread(local_stt.unload_if_idle)


def understood(job, heard):
    """Can this step of the call use `heard`? (If not, the PC's recognition gets a try.)"""
    if speech.command(heard):
        return True
    if job["stage"] == "confirm":
        return speech.is_yes(heard) or speech.is_reject(heard)
    if job["kind"] == "permission":
        return speech.permission_choice(heard, job["destructive"]) is not None
    if job["kind"] == "ask":
        return not speech.match_options(heard, job["questions"][job["qi"]])[1]
    return bool(heard)


def free_answer(job):
    """A reply in your own words (sent to Claude): accuracy matters most, so the PC always checks it."""
    return job["stage"] == "answer" and job["kind"] in ("question", "test")


REPLY_DIR = config.BASE / "logs" / "replies"  # gitignored; only on this PC
REPLY_KEEP = 40


def keep_reply_audio(job, data):
    """The last replies' audio (8 kHz mu-law), to check what was misheard. Never sent anywhere."""
    if os.getenv("CALLME_DRY_RUN"):
        return
    try:
        REPLY_DIR.mkdir(parents=True, exist_ok=True)
        (REPLY_DIR / f"{datetime.now():%Y%m%d-%H%M%S}-{job['id']}-{job['stage']}.ulaw").write_bytes(data)
        for old in sorted(REPLY_DIR.glob("*.ulaw"))[:-REPLY_KEEP]:
            old.unlink(missing_ok=True)
    except OSError:
        pass


# Early recognition: the PC starts reading your reply as soon as you stop talking (0.5 s of quiet in
# the streamed audio), instead of after the phone's own end-of-reply wait (1 s) and its webhook. When
# the webhook comes and you haven't spoken since, that reading is used: usually already done.
EP_LEVEL = 0.03  # mean |sample| of a 20 ms frame that counts as voice (silence on the line ~0.005)
EP_SPEECH_S = 0.3
EP_QUIET_S = 0.5


def endpoint(job, call, now, chunk):
    since = call.get("listen_from")
    if not since or not local_stt.ENABLED or not chunk:
        return
    ep = call.get("ep")
    if not ep or ep["since"] != since:
        ep = call["ep"] = {"since": since, "voice": 0.0, "quiet": 0.0, "last_voice": 0.0, "task": None, "upto": 0.0}
    level = float(np.abs(local_stt.ULAW[np.frombuffer(chunk, dtype=np.uint8)]).mean())
    dt = len(chunk) / 8000
    if level >= EP_LEVEL:
        ep["voice"] += dt
        ep["quiet"] = 0.0
        ep["last_voice"] = now
        return
    ep["quiet"] += dt
    if ep["voice"] >= EP_SPEECH_S and ep["quiet"] >= EP_QUIET_S and ep["last_voice"] > ep["upto"]:
        data = b"".join(c for t, c in list(call.get("audio") or []) if t >= since - 0.5)
        ep["upto"] = now
        ep["task"] = asyncio.get_running_loop().run_in_executor(
            None, local_stt.transcribe, data, LOCAL_HINT, LOCAL_WAIT_S)


async def hear_locally(job):
    """Your reply to the current question, recognised on this PC from the streamed call audio."""
    call = job.get("call") or {}
    since, audio = call.get("listen_from"), call.get("audio")
    if not since or not audio:
        return None
    ep = call.get("ep") or {}
    if ep.get("since") == since and ep.get("task") and ep["last_voice"] <= ep["upto"]:
        try:  # read as soon as you stopped talking, and you haven't spoken since
            got = await asyncio.wait_for(asyncio.shield(ep["task"]), timeout=LOCAL_WAIT_S + 1)
            keep_reply_audio(job, b"".join(c for t, c in list(audio) if t >= since - 0.5))
            if got:
                got = dict(got, early=True)
            return got
        except Exception as e:  # noqa: BLE001 - fall back to reading it now
            log.warning(f"Early recognition failed ({type(e).__name__}: {e}); reading the reply again")
    await asyncio.sleep(0.15)  # the last frames of the reply may still be on their way
    data = b"".join(chunk for t, chunk in list(audio) if t >= since - 0.5)
    keep_reply_audio(job, data)
    try:
        return await asyncio.wait_for(asyncio.to_thread(local_stt.transcribe, data, LOCAL_HINT, LOCAL_WAIT_S),
                                      timeout=LOCAL_WAIT_S + 1)
    except asyncio.TimeoutError:
        log.warning(f"Local recognition took over {LOCAL_WAIT_S:g}s; using the phone's result")
        return None
    except Exception as e:  # noqa: BLE001 - never let the backup break a call
        log.warning(f"Local recognition failed: {type(e).__name__}: {e}")
        return None


# =============================== home alerts (the board's Wi-Fi watch) ===============================
ALERT_POLL_S = float(config.env("ALERT_POLL_SECONDS", "15"))
seen_alerts = collections.deque(maxlen=50)


def alert_job(text):
    """A short call that says a home alert from the board (relay call.php -> pc.php)."""
    return new_job({"cwd": "home board"}, "alert", intro="", question=f"{P.ALERT_INTRO} {text}")


async def phone_alerts(alerts):
    for a in alerts:
        aid, text = str(a.get("id") or ""), str(a.get("text") or "").strip()
        if not text or aid in seen_alerts or time.time() - float(a.get("made") or 0) > 600:
            continue
        seen_alerts.append(aid)
        if config.DISABLED_FILE.exists():  # calls turned off: honoured; snooze and quiet hours aren't
            log.info("Home alert not phoned: calls are turned off")
            continue
        log.info("Home alert from the board: phoning you")
        await queue.put(alert_job(text))


async def alert_poller():
    """While this server runs, collect the board's alerts from the relay and phone about them.
    The relay places no calls itself: when the PC is off, the alert stays a Discord message."""
    if config.DRY_RUN and os.getenv("CALLME_ALERT_TEST") != "1":
        return  # simulations never touch the real relay
    secret = relay_link.board_secret()
    if not secret or not config.ALERT_CALLS:
        log.info("Home alerts: off (no RELAY_BOARD_SECRET, or ALERT_CALLS=false)")
        return
    url = config.env("RELAY_URL") or relay_link.DEFAULT_URL
    pending = config.STATE / "pending_alerts.json"  # alerts callme_watch.py took while this server was off
    try:
        handed = json.loads(pending.read_text(encoding="utf-8"))
        pending.unlink(missing_ok=True)
        log.info(f"{len(handed)} alert(s) handed over by the watcher")
        await phone_alerts(handed)
    except (OSError, ValueError):
        pass
    last_error = 0.0
    while True:
        try:
            status, j = await asyncio.to_thread(relay_link.post, url, "pc", secret, {"probe": True}, 20)
            if status != 200 or not isinstance(j, dict):
                raise RuntimeError(f"HTTP {status}")
            await phone_alerts(j.get("alerts") or [])
        except Exception as e:
            if time.time() - last_error > 600:
                log.warning(f"Home alerts: can't reach the relay ({e}); retrying")
                last_error = time.time()
        await asyncio.sleep(ALERT_POLL_S)


# =============================== idle exit ===============================
IDLE_EXIT_MINUTES = float(config.env("SERVER_IDLE_EXIT_MINUTES", "15"))


def busy():
    """A call, a queued job, or a hook still waiting for an answer (ignoring any older than the hooks' hour)."""
    if state["call"] or (queue is not None and not queue.empty()):
        return True
    now = time.time()
    return any(j.get("future") is not None and not j["future"].done() and now - j["t0"] < 3600
               for j in jobs.values())


def shut_down():
    """Stop the tunnel and this server; the hooks and callme_watch.py start them again when needed."""
    try:
        pid = int((config.STATE / "tunnel.pid").read_text().strip())
        subprocess.run(["taskkill", "/PID", str(pid), "/T", "/F"], capture_output=True, creationflags=0x08000000)
    except (OSError, ValueError):
        pass
    for name in ("tunnel.pid", "server.pid", "public_url"):
        (config.STATE / name).unlink(missing_ok=True)
    os._exit(0)


async def idle_exit():
    if IDLE_EXIT_MINUTES <= 0 or config.DRY_RUN:
        return
    quiet_since = time.time()
    while True:
        await asyncio.sleep(30)
        if busy():
            quiet_since = time.time()
        elif time.time() - quiet_since >= IDLE_EXIT_MINUTES * 60:
            log.info(f"Nothing needed the server for {IDLE_EXIT_MINUTES:g} min; stopping it and the tunnel")
            shut_down()


# =============================== app ===============================
@asynccontextmanager
async def lifespan(app):
    global queue
    queue = asyncio.Queue()
    try:  # a message from another device while the server was down (hook.py writes it)
        at = float((config.STATE / "remote_at").read_text())
        if time.time() - at < config.REMOTE_QUIET_MINUTES * 60:
            state["remote_at"] = at
    except (OSError, ValueError, TypeError):
        pass
    tasks = [asyncio.create_task(worker()), asyncio.create_task(stt_janitor()), asyncio.create_task(alert_poller()),
             asyncio.create_task(idle_exit())]
    if not config.DRY_RUN:
        tasks.append(asyncio.create_task(watchdog()))
    log.info(f"Server up on port {config.PORT} via {PROV.name}{' (DRY RUN)' if config.DRY_RUN else ''}")
    yield
    for t in tasks:
        t.cancel()


app = FastAPI(lifespan=lifespan)


@app.get("/health")
async def health():
    return {"ok": True}


@app.post("/internal/typed")
async def typed(request: Request):
    await local_only(request)
    p = await request.json()
    sid = p.get("session_id")
    typed_at[sid] = time.time()
    idle = p.get("pc_idle_seconds")
    if idle is not None:
        if idle < 30:
            state["remote_at"] = 0.0  # typed at this PC: you're here
        elif time.time() - delivered_at.get(sid, 0) > 120:  # not our own phone-answer wake-up
            state["remote_at"] = time.time()
            log.info("A message came from another device (this PC is idle); "
                     f"no calls for {config.REMOTE_QUIET_MINUTES:g} min unless you're back at the PC")
    if p.get("session_title"):
        titles[sid] = p["session_title"]
    w = waiters.pop(sid, None)
    if w:
        w[0].cancel()
        if not w[1].get("final"):
            finish(w[1], "cancelled: you typed")
    return {"ok": True}


@app.post("/internal/stop")
async def stop_hook(request: Request):
    """Async Stop hook: returns {answer} once you've answered by phone, else {reason}."""
    await local_only(request)
    p = await request.json()
    sid = p.get("session_id")
    old = waiters.pop(sid, None)
    if old:
        old[0].cancel()
        resolve(old[1], reason="superseded")
    job = new_job(p, "question")
    try:
        job["t0"] = min(job["t0"], float(p.get("started_at") or job["t0"]))  # when Claude actually stopped
    except (TypeError, ValueError):
        pass
    waiters[sid] = (asyncio.create_task(stop_waiter(job, p)), job)
    log.info(f"Claude finished in {where(job)}; will call after {config.IDLE_MINUTES:g} min if you're away")
    result = await job["future"]
    if waiters.get(sid, (None, None))[1] is job:
        waiters.pop(sid, None)
    return result


async def wait_unless_back(job):
    """Wait for a dialog job; if you come back to the PC before picking up, give up so the
    normal dialog shows."""
    while not job["future"].done():
        await asyncio.wait([job["future"]], timeout=5)
        call = job.get("call") or {}
        if (not job["future"].done() and config.AWAY_CHECK and not call.get("answered")
                and config.pc_idle_seconds() < 20):
            finish(job, "you're back at the PC; showing the dialog instead")
    return job["future"].result()


@app.post("/internal/permission")
async def permission_hook(request: Request):
    await local_only(request)
    p = await request.json()
    if paused_reason():
        return {"reason": paused_reason()}
    desc, destructive = speech.describe_tool({"name": p.get("tool_name"), "input": p.get("tool_input")})
    tail = P.PERM_DESTRUCTIVE if destructive else P.PERM_ASK
    job = new_job(p, "permission", destructive=destructive)
    job.update(intro=P.permission(where(job), desc), question=tail,
               details=f"The tool is {p.get('tool_name')}. {desc}.")
    log.info(f"Queueing permission job {job['id']}: {job['intro']}")
    await enqueue(job)
    return await wait_unless_back(job)


@app.post("/internal/ask")
async def ask_hook(request: Request):
    """AskUserQuestion dialog (via PermissionRequest): answer the multiple-choice questions by phone."""
    await local_only(request)
    p = await request.json()
    if paused_reason():
        return {"reason": paused_reason()}
    tool_input = p.get("tool_input") or {}
    questions = [q for q in tool_input.get("questions") or [] if q.get("question")]
    if not questions:
        return {"reason": "no questions"}
    job = new_job(p, "ask", questions=questions, tool_input=tool_input)
    job.update(intro=P.questions_intro(where(job), len(questions)),
               details=" ".join(speech.ask_prompt(q, i, len(questions)) for i, q in enumerate(questions, 1)))
    log.info(f"Queueing ask job {job['id']}: {len(questions)} question(s)")
    await enqueue(job)
    return await wait_unless_back(job)


@app.post("/internal/test")
async def test_call(request: Request):
    await local_only(request)
    data = await request.json()
    job = new_job({"cwd": "test"}, "test", intro="This is a test call.",
                  question=data.get("text") or "Say anything.")
    await queue.put(job)
    return {"id": job["id"]}


@app.get("/internal/job/{jid}")
async def job_status(jid: str, request: Request):
    await local_only(request)
    j = jobs.get(jid)
    if not j:
        return JSONResponse({"error": "unknown"}, 404)
    call = j.get("call") or {}
    done = call.get("done")
    return {"status": call.get("status"), "answered": call.get("answered", False), "outcome": j["outcome"],
            "finished": bool(j.get("final")) or bool(done and done.is_set())}


@app.get("/internal/status")
async def status_info(request: Request):
    await local_only(request)
    now = time.time()
    call = state["call"]
    return {
        "paused": paused_reason(),
        "waiting": [{"where": where(j), "since_min": round((now - j["t0"]) / 60, 1)}
                    for _, j in waiters.values() if not j.get("final")],
        "queued": queue.qsize(),
        "call": None if not call else {"answered": call["answered"], "items": len(call["jobs"])},
        "calls_last_hour": len([t for t in call_times if t > now - 3600]),
    }


if config.DRY_RUN:  # test-only introspection (tests/sim_test.py); never exists in normal runs
    @app.get("/internal/debug/call")
    async def debug_call(request: Request):
        await local_only(request)
        call = state["call"]
        if not call or not call.get("sid"):
            return {"call": None}
        return {"call": {"sid": call["sid"], "answered": call["answered"], "voicemail": call.get("voicemail"),
                         "jobs": [{"id": j["id"], "secret": j["secret"], "kind": j["kind"],
                                   "final": j.get("final")} for j in call["jobs"]]}}


# =============================== Twilio webhooks ===============================
@app.websocket("/twilio/stream/{jid}/{key}")
async def media_stream(ws: WebSocket, jid: str, key: str):
    """Your side of the call, from the provider (TeXML/TwiML <Start><Stream>), kept in memory for
    the last 90 s so hear_locally() can re-read a reply. Needs the call's 128-bit secret."""
    job = jobs.get(jid)
    call = (job or {}).get("call")
    if not job or not call or call.get("ended") or not hmac.compare_digest(key, job["secret"]):
        log.warning("Rejected a media stream: no such call, or wrong key")
        await ws.close(code=1008)
        return
    await ws.accept()
    audio = call.setdefault("audio", collections.deque())
    frames = 0
    try:
        while True:
            msg = json.loads(await ws.receive_text())
            event = msg.get("event")
            if event == "start":
                st = msg.get("start") or {}
                fmt = st.get("media_format") or st.get("mediaFormat") or {}
                enc = str(fmt.get("encoding") or "").upper()
                log.info(f"Call audio streaming to this PC ({enc or '?'}, {fmt.get('sample_rate') or fmt.get('sampleRate')} Hz)")
                if enc not in ("PCMU", "AUDIO/X-MULAW", ""):
                    log.warning(f"Unexpected call audio format {enc}; the PC can't read it")
                    break
                local_stt.warm()
                if config.VOICEMAIL_DETECT and not call.get("vm_watch"):
                    call["vm_watch"] = asyncio.create_task(watch_for_voicemail(call))
            elif event == "media":
                m = msg.get("media") or {}
                if str(m.get("track", "inbound")).startswith("inbound"):
                    now = time.time()
                    chunk = base64.b64decode(m.get("payload") or "")
                    audio.append((now, chunk))
                    frames += 1
                    endpoint(job, call, now, chunk)
                    while audio and audio[0][0] < now - 90:
                        audio.popleft()
            elif event == "stop" or call.get("ended"):
                break
    except WebSocketDisconnect:
        pass
    except ValueError as e:
        log.warning(f"Bad media stream message: {e}")
    finally:
        log.info(f"Call audio stream closed after {frames} frames ({frames * 20 / 1000:.0f}s)")



@app.post("/twilio/voice")
async def voice(request: Request, jid: str):
    p = await twilio_params(request)
    job = jobs.get(jid)
    if not job or not job.get("call"):
        return hangup(P.EXPIRED)
    call = job["call"]
    answered_by = p.get("AnsweredBy", "")
    if answered_by.startswith("machine") or answered_by == "fax":  # voicemail: hang up silently
        log.info("Call reached voicemail; hanging up")
        vr = VoiceResponse()
        vr.hangup()
        return twiml(vr)
    call["answered"] = True
    call["account_sid"] = p.get("AccountSid")
    log.info(f"You answered the call ({len(call['jobs'])} item(s))")
    if job["kind"] == "alert":  # a home alert: said twice, nothing to answer
        finish(job, "alert said")
        call["ended"] = True
        return hangup(f"{job['question']} {P.AGAIN_SAID} {job['question']}")
    if job["kind"] == "test":
        q = job["question"]
        greet = "" if q.lower().startswith(("good morning", "good afternoon", "good evening")) else P.greeting()
        return ask(job, f"{greet} {job['intro']} {q}".strip())
    pending = [j for j in call["jobs"] if not j.get("final")]
    greet = P.greeting(len(pending))
    if job.get("final") or user_acted(job):
        if not job.get("final"):
            finish(job, "skipped: you already responded")
        return next_or_hangup(job, greet)
    return ask(job, f"{greet} {job['intro']} {current_question(job)}")


@app.post("/twilio/gather")
async def gather(request: Request, jid: str):
    p = await twilio_params(request)
    job = jobs.get(jid)
    if not job:
        return hangup(P.EXPIRED)
    call = job.get("call") or {}
    if call.get("voicemail"):
        return silent_hangup()
    heard = providers.speech_result(p)
    log.info(f"Job {jid} heard: {heard!r} (confidence {p.get('Confidence')})")
    if config.VOICEMAIL_DETECT and not call.get("replied") and voicemail.is_voicemail_text(heard):
        await voicemail_reached(call, f"the phone heard {heard!r}", hang_up=False)
        return silent_hangup()

    try:
        confidence = float(p.get("Confidence") or 1.0)
    except ValueError:
        confidence = 1.0
    unclear = bool(heard) and confidence < 0.2  # e.g. "Foreign speech." at 0.06 = recogniser gave up

    # The PC's own recognition (bigger model, understands Greek) re-reads the reply when the
    # phone's missed it, didn't fit the question, or was an answer in your own words.
    free = free_answer(job)
    if free or not heard or unclear or not understood(job, heard):
        local = await hear_locally(job)
        # The phone's recognition (Deepgram) is the better one for English but can't do Greek: it
        # makes English words of it ("Social.", "Pasta no minutes"). So the PC's version is used when
        # the phone heard nothing usable, when the PC heard Greek and the phone's doesn't fit, when
        # the PC's fits the question where the phone's doesn't, or for an answer in your own words
        # when the PC is sure of it (it fixed "The play no." to "Deploy tomorrow morning", but made
        # "That's a yes." into "That's the year ago."). Not over a word or two the phone was fairly
        # sure of: Whisper guesses short replies worst ("Yes" at 0.60 became "If.").
        short_sure = bool(heard) and confidence >= 0.5 and len(heard.split()) <= 2 \
            and local is not None and len(local["text"].split()) <= 2 and local["language"] != "el"
        fits = understood(job, heard) and not free
        use = local and not short_sure and (
            not heard or unclear or (local["language"] == "el" and not fits)
            or (free and local.get("sure")) or (not free and understood(job, local["text"])))
        if local and not use:
            log.info(f"Job {jid} the PC heard {local['text']!r} ({local['language']}, {local.get('by')} "
                     f"{local['score']}); "
                     "kept the phone's")
        if use:
            log.info(f"Job {jid} heard on the PC: {local['text']!r} ({local['language']}, {local.get('by')} {local['score']}, "
                     f"{'read early, ' if local.get('early') else ''}"
                     f"{local['seconds']}s)"
                     f" instead of {heard!r}")
            heard, unclear = local["text"], False
            if config.VOICEMAIL_DETECT and not call.get("replied") and voicemail.is_voicemail_text(heard):
                await voicemail_reached(call, f"the PC heard {heard!r}", hang_up=False)
                return silent_hangup()
    if heard and not unclear and understood(job, heard):
        call["replied"] = True  # it's you: the voicemail watch can stop

    if not heard or unclear:
        job["silences"] += 1
        if job["silences"] >= 2:  # two tries with no reply, then leave it (and post it on Discord)
            finish(job, "no clear speech")
            return next_or_hangup(job, P.GIVE_UP_UNCLEAR)
        lead = P.UNCLEAR if unclear else P.SILENCE
        return ask(job, f"{lead} {current_question(job)}")

    cmd = speech.command(heard)
    if cmd == "repeat":
        return ask(job, f"{job['intro']} {current_question(job)}")
    if cmd == "details":
        return ask(job, f"{P.DETAILS} {speech.details_text(job['details'])} {current_question(job)}")
    if cmd == "snooze":
        config.SNOOZE_FILE.write_text(str(time.time() + 3600))
        call = job.get("call") or {}
        for j in call.get("jobs", [job]):
            if not j.get("final"):
                finish(j, "snoozed by phone")
        call["ended"] = True
        return hangup(P.SNOOZED)
    if cmd == "skip":
        finish(job, "skipped by phone")
        return next_or_hangup(job, P.SKIPPED)

    if job["kind"] == "permission":
        return handle_permission(job, heard)
    if job["kind"] == "ask":
        return handle_ask(job, heard)
    return handle_answer(job, heard)


def readback_limit(job):
    job["readbacks"] += 1
    if job["readbacks"] > 3:
        finish(job, "not confirmed after 3 tries")
        return next_or_hangup(job, P.GIVE_UP_CONFIRM)
    return None


def handle_answer(job, heard):
    if job["stage"] == "confirm":
        if speech.is_yes(heard):
            return deliver(job, job["candidate"])
        if speech.is_reject(heard):
            job["stage"] = "answer"
            return ask(job, P.AGAIN)
        fixed = speech.correction(heard)  # "No, I said yes." -> the answer is "yes."
        if fixed:
            heard = fixed[0].upper() + fixed[1:]
    stop = readback_limit(job)
    if stop:
        return stop
    job["candidate"] = speech.clean_answer(heard)
    job["stage"] = "confirm"
    return ask(job, current_question(job))


def deliver(job, answer):
    if job["kind"] == "test":
        finish(job, f"test answer confirmed: {answer}")
        return next_or_hangup(job, P.TEST_DONE)
    if user_acted(job):
        finish(job, "skipped: you already answered at the keyboard")
        return next_or_hangup(job, P.ALREADY)
    delivered_at[job["session_id"]] = time.time()
    finish(job, f"sent to Claude: {answer}", answer=answer)
    return next_or_hangup(job, P.SENT)


def handle_permission(job, heard):
    choice = speech.permission_choice(heard, job["destructive"])
    if choice in (None, "need_confirm"):
        job["readbacks"] += 1
        if job["readbacks"] >= 3:
            finish(job, "permission: no clear answer, left for the dialog")
            return next_or_hangup(job, P.PERM_GIVE_UP)
        if choice == "need_confirm":
            msg = P.PERM_NEED_CONFIRM
        else:
            msg = P.PERM_UNCLEAR_DESTRUCTIVE if job["destructive"] else P.PERM_UNCLEAR
        return ask(job, msg)
    if user_acted(job):
        finish(job, "skipped: you already handled it")
        return next_or_hangup(job, P.ALREADY)
    finish(job, f"permission {choice}", decision=choice)
    return next_or_hangup(job, P.ALLOWED if choice == "allow" else P.DENIED)


def handle_ask(job, heard):
    q = job["questions"][job["qi"]]
    if job["stage"] == "confirm":
        if speech.is_yes(heard):
            job["answers"][q["question"]] = ", ".join(job["candidate"])
            job["qi"] += 1
            job["stage"] = "answer"
            job["readbacks"] = 0
            if job["qi"] < len(job["questions"]):
                return ask(job, f"{P.NOTED} {current_question(job)}")
            if user_acted(job):
                finish(job, "skipped: you already answered")
                return next_or_hangup(job, P.ALREADY)
            updated = dict(job["tool_input"], answers=job["answers"])
            delivered_at[job["session_id"]] = time.time()
            finish(job, f"answered: {job['answers']}", decision="allow", updatedInput=updated)
            return next_or_hangup(job, P.SENT)
        if speech.is_reject(heard):
            job["stage"] = "answer"
            return ask(job, f"{P.AGAIN_SHORT} {current_question(job)}")
        fixed = speech.correction(heard)  # "No, option two."
        if fixed:
            heard = fixed
    stop = readback_limit(job)
    if stop:
        return stop
    labels, _custom = speech.match_options(heard, q)
    job["candidate"] = labels
    job["stage"] = "confirm"
    return ask(job, current_question(job))


@app.post("/twilio/status")
async def status(request: Request, jid: str):
    p = await twilio_params(request)
    job = jobs.get(jid)
    call = (job or {}).get("call")
    if call:
        call["status"] = p.get("CallStatus")
        log.info(f"Call status {call['status']}, {p.get('CallDuration', '0')}s")
        call["done"].set()
    return Response(status_code=204)
