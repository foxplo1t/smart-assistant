"""Telephony providers: everything that differs between Twilio and Telnyx lives here.

Both speak (almost) the same call-script language (TwiML / Telnyx TeXML). The differences are:
how a call is placed and polled, how webhooks are signed, and a few <Gather>/<Say> attributes.
Pick one with PROVIDER=twilio|telnyx in .env.
"""
import json
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid

from twilio.twiml.voice_response import Gather, Start, VoiceResponse

import config

FINAL = ("completed", "busy", "no-answer", "failed", "canceled")



def say_parts(node, text):
    """Say text in the main voice, with any Greek words in the Greek voice."""
    import speech
    if not config.GREEK_VOICE:
        node.say(text, voice=config.TTS_VOICE)
        return
    for part, greek in speech.voice_parts(text) or [(text, False)]:
        node.say(part, voice=config.GREEK_VOICE if greek else config.TTS_VOICE)

class ProviderError(Exception):
    pass


def parse_body(raw: bytes, content_type: str):
    """Webhook params from a form-encoded or JSON body (flattened to strings)."""
    text = raw.decode("utf-8", "replace")
    if "json" in (content_type or ""):
        try:
            data = json.loads(text or "{}")
        except ValueError:
            return {}
        if isinstance(data.get("data"), dict):  # {"data": {"payload": {...}}} style
            data = data["data"].get("payload") or data["data"]
        return {k: ("" if v is None else str(v)) for k, v in data.items() if not isinstance(v, (dict, list))}
    return {k: v[-1] for k, v in urllib.parse.parse_qs(text, keep_blank_values=True).items()}


def speech_result(p):
    """The recognised text, whatever the provider calls it."""
    for k in ("SpeechResult", "Speech", "speech_result", "Transcription", "TranscriptionText", "transcript"):
        if p.get(k):
            return p[k].strip()
    return ""


def call_id(p):
    return p.get("CallSid") or p.get("call_sid") or p.get("CallSidLegacy") or ""


def start_stream(vr, url, **extra):
    """Send your side of the call to the PC as it happens (local_stt.py re-reads replies the
    provider's recognition missed). Runs alongside everything else in the call."""
    if url:
        st = Start()
        st.stream(url=url, track="inbound_track", **extra)
        vr.append(st)


# =============================== Twilio ===============================
class Twilio:
    name = "twilio"

    def __init__(self):
        from twilio.request_validator import RequestValidator
        from twilio.rest import Client
        self._client_cls, self._validator_cls = Client, RequestValidator
        self.ladder_from = 0

    def client(self):
        return self._client_cls(config.TWILIO_ACCOUNT_SID, config.TWILIO_AUTH_TOKEN)

    def verify(self, request, raw, url, params):
        """True/False if signed; None if the request carries no signature at all."""
        sig = request.headers.get("x-twilio-signature")
        if sig is None:
            return None
        return self._validator_cls(config.TWILIO_AUTH_TOKEN or "").validate(url, params, sig)

    def account_ok(self, params):
        return params.get("AccountSid") == config.TWILIO_ACCOUNT_SID

    def gather(self, action, text, hints, stream_url=None, quick=False):
        vr = VoiceResponse()
        start_stream(vr, stream_url)
        g = Gather(input="speech", speech_timeout="auto", timeout=config.LISTEN_SECONDS,
                   language=config.SPEECH_LANGUAGE, speech_model=config.SPEECH_MODEL, hints=hints,
                   action=action, method="POST", action_on_empty_result=True)
        say_parts(g, text)
        vr.append(g)
        return str(vr)

    def place_call(self, voice_url, status_url):
        from twilio.base.exceptions import TwilioRestException
        base = dict(to=config.MY_PHONE_NUMBER, from_=config.FROM_NUMBER, url=voice_url)
        full = dict(base, status_callback=status_url, status_callback_method="POST",
                    status_callback_event=["completed"], timeout=config.RING_SECONDS)
        if config.MACHINE_DETECTION:
            full.update(machine_detection="Enable", machine_detection_timeout=6)
        no_amd = {k: v for k, v in full.items() if not k.startswith("machine_detection")}
        # Twilio's free-units trial rejects some parameters; fall back step by step (and remember).
        ladder = [full, no_amd, dict(base, status_callback=status_url), base]
        for idx in range(self.ladder_from, len(ladder)):
            try:
                c = self.client().calls.create(**ladder[idx])
                self.ladder_from = idx
                return c.sid
            except TwilioRestException as e:
                if "disallowed parameters" in str(e.msg) and idx < len(ladder) - 1:
                    continue
                raise ProviderError(f"Twilio error {e.code}: {e.msg}")

    def fetch_status(self, sid):
        try:
            return self.client().calls(sid).fetch().status
        except Exception:
            return None

    def hangup(self, sid, account_sid=None):
        self.client().calls(sid).update(status="completed")


# =============================== Telnyx ===============================
class Telnyx:
    name = "telnyx"
    API = "https://api.telnyx.com/v2"

    def _req(self, method, path, body=None):
        req = urllib.request.Request(
            self.API + path, method=method,
            data=None if body is None else json.dumps(body).encode(),
            headers={"Authorization": f"Bearer {config.TELNYX_API_KEY}", "Content-Type": "application/json",
                     "Accept": "application/json"})
        try:
            with urllib.request.urlopen(req, timeout=30) as r:
                return json.loads(r.read() or b"{}")
        except urllib.error.HTTPError as e:
            detail = e.read().decode("utf-8", "replace")[:400]
            raise ProviderError(f"Telnyx HTTP {e.code}: {detail}")

    def verify(self, request, raw, url, params):
        """Telnyx signs webhooks with Ed25519 over '<timestamp>|<raw body>'."""
        sig = request.headers.get("telnyx-signature-ed25519")
        ts = request.headers.get("telnyx-timestamp")
        if not sig or not ts:
            return None
        if not config.TELNYX_PUBLIC_KEY:
            return None  # can't check yet; fall back to the per-call secret
        try:
            import base64
            from nacl.signing import VerifyKey
            if abs(time.time() - int(ts)) > 300:
                return False
            VerifyKey(base64.b64decode(config.TELNYX_PUBLIC_KEY)).verify(
                ts.encode() + b"|" + raw, base64.b64decode(sig))
            return True
        except Exception:
            return False

    def account_ok(self, params):
        return True  # Telnyx's AccountSid is an internal UUID; the per-call secret + CallSid do the work

    def gather(self, action, text, hints, stream_url=None, quick=False):
        vr = VoiceResponse()
        start_stream(vr, stream_url, codec="PCMU")  # 8 kHz mu-law, what local_stt.py reads
        # Silence that ends a reply: 1 s (it was 2 s, which felt slow; a reply cut short is read back
        # and can be corrected with "No, ...").
        g = Gather(input="speech", timeout=config.LISTEN_SECONDS, speech_timeout=1,
                   language=config.SPEECH_LANGUAGE, transcription_engine="Deepgram",
                   model=config.SPEECH_MODEL, keyterms=hints, action=action, method="POST")
        say_parts(g, text)
        vr.append(g)
        vr.redirect(action, method="POST")  # no speech -> still report back (treated as silence)
        return str(vr)

    def place_call(self, voice_url, status_url):
        if not config.TELNYX_APP_ID:
            raise ProviderError("TELNYX_APP_ID missing: run telnyx_setup.py")
        body = {"To": config.MY_PHONE_NUMBER, "From": config.FROM_NUMBER, "Url": voice_url,
                "UrlMethod": "POST", "StatusCallback": status_url, "StatusCallbackMethod": "POST",
                "StatusCallbackEvent": "completed", "Timeout": config.RING_SECONDS}
        if config.MACHINE_DETECTION:
            body.update(MachineDetection="Enable", MachineDetectionTimeout=6000)
        res = self._req("POST", f"/texml/calls/{config.TELNYX_APP_ID}", body)
        data = res.get("data", res) if isinstance(res, dict) else {}
        sid = next((data.get(k) for k in ("call_sid", "sid", "CallSid", "call_control_id") if data.get(k)), None)
        return sid or "pending-" + uuid.uuid4().hex  # real CallSid is learned from the first webhook

    def hangup(self, sid, account_sid=None):
        """TeXML "Update call"; the account id comes from the call's own webhooks."""
        acct = account_sid or config.TELNYX_ACCOUNT_SID
        if not acct or sid.startswith("pending-"):
            raise ProviderError("no account id for this call yet")
        self._req("POST", f"/texml/Accounts/{acct}/Calls/{sid}", {"Status": "completed"})

    def fetch_status(self, sid):
        if not config.TELNYX_ACCOUNT_SID or sid.startswith("pending-"):
            return None
        try:
            res = self._req("GET", f"/texml/Accounts/{config.TELNYX_ACCOUNT_SID}/Calls/{sid}")
            return (res.get("data", res) or {}).get("status")
        except ProviderError:
            return None


class DryRun(Twilio):
    """Tests: Twilio-style signing, but no real calls."""
    name = "dry-run"

    hung_up = []

    def place_call(self, voice_url, status_url):
        return "CA" + uuid.uuid4().hex

    def hangup(self, sid, account_sid=None):
        self.hung_up.append(sid)

    def fetch_status(self, sid):
        return None


class DryRunTelnyx(Telnyx):
    """Tests: Telnyx-style scripts and Ed25519 signing, no real calls, CallSid learned from first webhook."""
    name = "dry-run-telnyx"

    def place_call(self, voice_url, status_url):
        return "pending-" + uuid.uuid4().hex

    def hangup(self, sid, account_sid=None):
        pass

    def fetch_status(self, sid):
        return None


def get():
    if config.DRY_RUN:
        return DryRunTelnyx() if config.PROVIDER == "telnyx" else DryRun()
    return Telnyx() if config.PROVIDER == "telnyx" else Twilio()
