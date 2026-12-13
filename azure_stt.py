"""Speech recognition by Azure, the PC's first choice for re-reading a call reply.

The phone's own recognition (Deepgram "multi") has no Greek, and Whisper on 8 kHz phone audio
guessed Greek badly ("Κάμε τα ηλιομικά καλύτερα" for "Κάνε τα ελληνικά καλύτερα"). Azure's
el-GR model got nearly every test reply right. Each reply (just the speech, found by the VAD) is
sent twice at once, as Greek and as English, and the better reading kept: a word the call
understands first, then the higher confidence, Greek given a small lead (English recognition
turns Greek into confident-sounding English: "May Canto" for "Ναι, κάν' το").

Uses the same Speech resource as the Greek voice (AZURE_SPEECH_KEY, AZURE_SPEECH_REGION). The
audio of the reply goes to Azure; AZURE_STT=0 in .env keeps it on the PC (Whisper only).
"""
import io
import json
import urllib.parse
import urllib.request
import wave
from concurrent.futures import ThreadPoolExecutor

import numpy as np

import config

KEY = config.env("AZURE_SPEECH_KEY", "") or ""
REGION = config.env("AZURE_SPEECH_REGION", "") or ""
ENABLED = bool(KEY and REGION) and (config.env("AZURE_STT", "1") or "1").lower() not in ("0", "off", "false", "no")
LOCALES = {"el": "el-GR", "en": "en-US"}
GREEK_LEAD = 0.1
MIN_CONFIDENCE = 0.2  # under this a reading is a guess ("Είναι πολύ σημαντικό είναι." at 0.09 for an unclear word)
SURE = 0.75  # confidence at which a reading in your own words replaces the phone's English
TIMEOUT_S = 6.0

_pool = ThreadPoolExecutor(4)


def wav16k(samples):
    """16 kHz float samples -> a 16-bit PCM WAV file."""
    pcm = (np.clip(samples, -1, 1) * 32767).astype("<i2").tobytes()
    b = io.BytesIO()
    with wave.open(b, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(16000)
        w.writeframes(pcm)
    return b.getvalue()


def _one(data, lang):
    url = (f"https://{REGION}.stt.speech.microsoft.com/speech/recognition/conversation/cognitiveservices/v1?"
           + urllib.parse.urlencode({"language": LOCALES[lang], "format": "detailed", "profanity": "raw"}))
    req = urllib.request.Request(url, data=data, method="POST", headers={
        "Ocp-Apim-Subscription-Key": KEY, "Content-Type": "audio/wav; codecs=audio/pcm; samplerate=16000"})
    with urllib.request.urlopen(req, timeout=TIMEOUT_S) as r:
        j = json.load(r)
    best = (j.get("NBest") or [{}])[0]
    return (best.get("Display") or "").strip(), lang, float(best.get("Confidence") or 0.0)


def choose(results, known):
    """The better of (text, lang, confidence) readings; `known(text)` says if the call understands it."""
    results = [r for r in results if r and r[0] and r[2] >= MIN_CONFIDENCE]
    if not results:
        return None
    return max(results, key=lambda r: (known(r[0]), r[2] + (GREEK_LEAD if r[1] == "el" else 0.0)))


def recognize(speech, known):
    """(text, lang, confidence) for 16 kHz speech, None when neither language heard words.
    Raises when Azure couldn't be reached in either language (the caller falls back to Whisper)."""
    data = wav16k(speech)
    futures = [_pool.submit(_one, data, lang) for lang in LOCALES]
    results, errors = [], []
    for f in futures:
        try:
            results.append(f.result(timeout=TIMEOUT_S + 1))
        except Exception as e:  # noqa: BLE001 - one language failing still leaves the other
            errors.append(e)
    if not results:
        raise errors[0]
    return choose(results, known)
