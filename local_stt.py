"""Speech recognition on this PC (Whisper large-v3-turbo), the backup for calls.

The phone provider's own recognition (Deepgram) answers first, as always. When it hears
nothing, gives up ("Foreign speech." at low confidence) or hears something that isn't a valid
answer, the server re-reads the same seconds of call audio here (server.py streams your side of
the call to the PC). Whisper is a much bigger model and understands Greek as well as English; each
reply is read in both languages and the better reading kept.

Runs on the CPU (int8). The model (~1.6 GB, in the Hugging Face cache) is loaded when a call is
placed and unloaded after LOCAL_STT_IDLE_MINUTES without calls, so it only takes memory around
calls. LOCAL_STT=0 in .env turns it off.
"""
import os
import re
import threading
import time

import numpy as np

import azure_stt
import config

log = config.get_logger()

ENABLED = (config.env("LOCAL_STT", "1") or "1").lower() not in ("0", "off", "false", "no")
MODEL = config.env("LOCAL_STT_MODEL", "large-v3-turbo")
IDLE_MINUTES = float(config.env("LOCAL_STT_IDLE_MINUTES", "15"))
LANGUAGES = ("en", "el")  # what you speak; anything else Whisper guesses is retried as the likelier of these
# Room for the words, per second of speech. Greek takes about 2x the tokens of English (a live Greek
# reply was cut off mid-word at 7/s: "... αύριο το π"); a made-up loop is still cut by cut_loop.
TOKENS_PER_S = {"en": 7, "el": 20}
# Both languages are always decoded and the better score kept: Whisper's language guess on 8 kHz
# phone audio called short Greek replies English ("Ney", "Ohi", "Astono mimiet"). The Greek decode
# starts from a short Greek context; the English one from none. The question asked was given as
# context before, but Whisper then copied it ("will it be like a change?" for "Άστο όπως είναι").
GREEK_CONTEXT = "Ναι. Όχι."
BEAM = 5
WHISPER_SURE = -0.3  # score at which a reading in your own words replaces the phone's English
RATE = 16000

_lock = threading.Lock()
_model = None
_loading = None  # threading.Thread while loading
_last_used = 0.0
_error = None


# ---------------- audio ----------------
def _ulaw_table():
    u = ~np.arange(256, dtype=np.int32) & 0xFF
    sign, exponent, mantissa = u & 0x80, (u >> 4) & 0x07, u & 0x0F
    magnitude = (((mantissa << 3) + 0x84) << exponent) - 0x84
    return (np.where(sign != 0, -magnitude, magnitude) / 32768.0).astype(np.float32)


ULAW = _ulaw_table()


def ulaw_to_pcm16k(data: bytes) -> np.ndarray:
    """8 kHz G.711 mu-law (what phone calls stream) -> 16 kHz float samples (what Whisper takes)."""
    x = ULAW[np.frombuffer(data, dtype=np.uint8)]
    if len(x) < 2:
        return x
    return np.interp(np.arange(len(x) * 2) / 2.0, np.arange(len(x)), x).astype(np.float32)


# ---------------- model ----------------
def _load():
    global _model, _error
    try:
        from faster_whisper import WhisperModel
        t = time.time()
        m = WhisperModel(MODEL, device="cpu", compute_type="int8", cpu_threads=min(8, os.cpu_count() or 4))
        with _lock:
            _model, _error = m, None
        log.info(f"Local speech recognition ready ({MODEL}, {time.time() - t:.1f}s to load)")
    except Exception as e:  # noqa: BLE001 - missing package/model: calls carry on without it
        with _lock:
            _error = f"{type(e).__name__}: {e}"
        log.warning(f"Local speech recognition unavailable: {_error}")


def warm(whisper=False):
    """Get ready for a call's replies (called when a call is placed): open the Azure connections, and
    load Whisper in the background only when it's the one reading (Azure off). With Azure on it's
    the fallback, loaded when first needed: 1.6 GB of memory and a few seconds of full CPU per call
    saved."""
    global _loading, _last_used
    if not ENABLED:
        return
    azure_stt.warm()
    if azure_stt.ENABLED and not whisper:
        return
    with _lock:
        _last_used = time.time()
        if _model is not None or (_loading and _loading.is_alive()):
            return
        _loading = threading.Thread(target=_load, name="local-stt-load", daemon=True)
        _loading.start()


def _get(wait_s):
    warm(whisper=True)
    t = _loading
    if t and t.is_alive():
        t.join(wait_s)
    with _lock:
        return _model


def unload_if_idle():
    """Free the memory when no call has needed it for IDLE_MINUTES."""
    global _model
    with _lock:
        if _model is not None and time.time() - _last_used > IDLE_MINUTES * 60:
            _model = None
            log.info("Local speech recognition unloaded (no calls for a while)")


def status():
    with _lock:
        if not ENABLED:
            return "off"
        if _model is not None:
            return "loaded"
        if _loading and _loading.is_alive():
            return "loading"
        return f"error: {_error}" if _error else "idle"


# ---------------- recognition ----------------
# Whisper's known inventions on silence/noise (it was trained on subtitled video).
_JUNK = re.compile(r"^\W*(thank you( (so much|very much))?( for watching)?|thanks for watching|bye|you|"
                   r"subtitles by.*|.*amara\.org.*|υπότιτλοι.*|ευχαριστώ( πολύ)?( που (με )?παρακολουθήσατε)?)\W*$",
                   re.IGNORECASE)


MAX_SPEECH_S = 20.0  # a reply longer than this keeps its last 20 s
TAIL_S = 2.0         # silence after the speech, so the model sees where it ends


def speech_only(audio):
    """Just the speech in `audio` (16 kHz), found by the Silero VAD that comes with faster-whisper;
    None when there's none. Takes ~10 ms, so silence never reaches the big model."""
    from faster_whisper.vad import VadOptions, collect_chunks, get_speech_timestamps
    stamps = get_speech_timestamps(audio, VadOptions(min_silence_duration_ms=400, speech_pad_ms=200))
    if not stamps or sum(s["end"] - s["start"] for s in stamps) < RATE * 0.15:
        return None
    chunks, _meta = collect_chunks(audio, stamps)
    return np.concatenate(chunks)[-int(MAX_SPEECH_S * RATE):]


def speech_span(audio, pad_s=0.6):
    """`audio` from just before the first speech to just after the last, unchanged in between (Azure
    reads a short word better with its natural surroundings than from speech_only's spliced chunks)."""
    from faster_whisper.vad import VadOptions, get_speech_timestamps
    stamps = get_speech_timestamps(audio, VadOptions(min_silence_duration_ms=400, speech_pad_ms=200))
    if not stamps:
        return None
    # A short blip seconds before the reply (a noise while the question played) is left out.
    while len(stamps) > 1 and stamps[0]["end"] - stamps[0]["start"] < 0.5 * RATE \
            and stamps[1]["start"] - stamps[0]["end"] > 1.5 * RATE:
        stamps = stamps[1:]
    pad = int(pad_s * RATE)
    return audio[max(0, stamps[0]["start"] - pad):stamps[-1]["end"] + pad][-int((MAX_SPEECH_S + 2) * RATE):]


def first_period(seq):
    """Whisper on a short window tends to loop ("Yes. Yes. Yes."): keep the first round only."""
    for p in range(1, len(seq) // 2 + 1):
        if all(seq[i] == seq[i - p] for i in range(p, len(seq))):
            return seq[:p]
    return seq


def cut_loop(words):
    """The looser kind of loop ("Option two, option two, please, option two, please"): cut where the
    reply's first two words come round again. `words` are the decoded tokens."""
    norm = [re.sub(r"[^\w]", "", w).lower() for w in words]
    real = [i for i, w in enumerate(norm) if w]
    if len(real) < 4:
        return words
    head = (norm[real[0]], norm[real[1]])
    for k in range(2, len(real) - 1):
        if (norm[real[k]], norm[real[k + 1]]) == head:
            return words[:real[k]]
    return words


def cut_tail_loop(words):
    """A loop that starts after the real reply ("Thank you. Yes. Yes. Yes. Yes."), made up from the
    silence after the speech (heard on the first live Telnyx call, 2026-12-13): a run of the same
    1-4 words three or more times to the end. After real words the whole run goes (it was never
    said); a reply that is nothing but the run keeps one round of it."""
    real = [(i, re.sub(r"[^\w]", "", w).lower()) for i, w in enumerate(words)]
    real = [(i, w) for i, w in real if w]
    best = None
    for p in range(1, 5):
        for s in range(len(real) - 3 * p + 1):
            if all(real[k][1] == real[k - p][1] for k in range(s + p, len(real))):
                if best is None or s < best[0]:
                    best = (s, p)
                break
    if best is None:
        return words
    s, p = best
    if s == 0:
        return words[:real[p][0]]  # only the loop: one round of it
    return words[:real[s][0]]


def _recognize(m, speech, hints):
    """One encoder pass over just the speech (not Whisper's usual padded 30 s: about 10x faster
    on this CPU), then a short decode in each language; the better score wins. `hints` is no
    longer used (see GREEK_CONTEXT)."""
    import ctranslate2
    tok = m.hf_tokenizer
    audio = np.concatenate([np.zeros(RATE // 5, np.float32), speech, np.zeros(int(RATE * TAIL_S), np.float32)])
    frames = len(audio) // 160
    frames += frames % 2
    feats = m.feature_extractor(audio)[:, :frames]
    feats = np.pad(feats, ((0, 0), (0, frames - feats.shape[1])), mode="edge")
    enc = m.model.encode(ctranslate2.StorageView.from_array(np.ascontiguousarray(feats[None], dtype=np.float32)),
                         to_cpu=False)
    ids = tok.token_to_id
    eot = ids("<|endoftext|>")

    def decode(lang):
        prompt = []
        if lang == "el":
            prompt = [ids("<|startofprev|>")] + tok.encode(" " + GREEK_CONTEXT, add_special_tokens=False).ids
        prompt += [ids("<|startoftranscript|>"), ids(f"<|{lang}|>"), ids("<|transcribe|>"), ids("<|notimestamps|>")]
        per_s = TOKENS_PER_S.get(lang, 7)
        res = m.model.generate(enc, [prompt], beam_size=BEAM, max_length=len(prompt) + int(12 + len(speech) / RATE * per_s),
                               return_scores=True, return_no_speech_prob=True)[0]
        seq = res.sequences_ids[0] if res.sequences_ids else []
        seq = first_period([i for i in seq if i < eot])
        # Loops are found on the pieces, but the kept tokens are decoded together: a Greek letter can be
        # split over two tokens, and decoding them one by one made "Ά" and "ώ" into "\ufffd\ufffd".
        keep = len(cut_tail_loop(cut_loop([tok.decode([i]) for i in seq])))
        text = tok.decode(seq[:keep]).replace("\ufffd", "").strip().rstrip(",")
        return text, lang, res.scores[0], res.no_speech_prob

    return pick([decode(lang) for lang in LANGUAGES])


GREEK = re.compile(r"[\u0370-\u03ff\u1f00-\u1fff]")


def known_reply(text):
    """A word the call itself understands (yes, no, repeat, skip ...), in either language."""
    import speech
    n = speech.norm(text)
    return bool(n) and (speech.command(text) is not None or n in speech.YES or n in speech.REJECT
                        or n in speech.PERM_YES or n in speech.PERM_NO)


def pick(results):
    """The better of the decodes (text, lang, score, no_speech). A known call word beats made-up
    words ("No." over "Now.", "skip" over "Σκετ"), then the better score. The language reported is
    the alphabet the text is in: the Greek decode often writes English words as they are."""
    best = max(results, key=lambda r: (known_reply(r[0]), r[2]))
    text = re.sub(r"([.!?])\s+\w$", r"\1", best[0])  # a stray letter after the end ("... είναι. Ά")
    return (text, "el" if GREEK.search(text) else "en") + tuple(best[2:])


def transcribe(ulaw: bytes, hints: str = "", wait_s: float = 20.0):
    """What was said in `ulaw` (8 kHz mu-law), or None when there was no clear speech.

    Returns {"text", "language", "seconds", "score"}: seconds = time spent here.
    """
    global _last_used
    if not ENABLED or not ulaw:
        return None
    t0 = time.time()
    audio = ulaw_to_pcm16k(ulaw)
    if len(audio) < RATE // 3:
        return None
    speech = speech_only(audio)
    if speech is None:
        return None  # nothing that sounds like speech
    if azure_stt.ENABLED:  # better at Greek than Whisper on phone audio; Whisper if it can't be reached
        try:
            r = azure_stt.recognize(speech_span(audio), known_reply)
            if r is None or _JUNK.match(r[0]):
                log.info(f"Azure recognition heard no words{f' ({r[0]!r})' if r else ''}")
                return None
            text, _lang, conf = r
            text = text.rstrip(",")
            return {"text": text, "language": "el" if GREEK.search(text) else "en", "by": "azure",
                    "seconds": round(time.time() - t0, 2), "score": round(conf, 2), "sure": conf >= azure_stt.SURE}
        except Exception as e:  # noqa: BLE001
            log.warning(f"Azure recognition failed ({type(e).__name__}: {e}); using Whisper")
    m = _get(wait_s)
    if m is None:
        return None
    _last_used = time.time()
    text, lang, score, no_speech = _recognize(m, speech, hints)
    if not text or _JUNK.match(text) or score < -1.0 or (no_speech > 0.6 and score < -0.5):
        log.info(f"Local recognition discarded {text!r} (score {score:.2f}, no-speech {no_speech:.2f})")
        return None
    return {"text": text, "language": lang, "seconds": round(time.time() - t0, 2), "score": round(score, 2),
            "sure": score >= WHISPER_SURE, "by": "whisper"}
