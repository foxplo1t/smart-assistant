"""Is it you on the line, or your voicemail? Worked out on this PC from the call's own audio, while
the voice is already talking (the provider's answering-machine detection made you wait up to 6 s).

Two signs, either is enough:
- the network's voicemail greeting, in Greek or English ("Ο συνδρομητής που καλέσατε δεν είναι
  διαθέσιμος", "leave a message after the tone"), from the phone's recognition or the PC's;
- the voicemail beep: one steady pure tone for a fifth of a second or more (a voice never is).
Long talking alone is not a sign: you might be saying "hello? who's this?".
"""
import re

import numpy as np

import speech

# Matched on speech.norm() text (lower case, no accents, no punctuation).
PHRASES = [re.compile(p) for p in (
    r"τηλεφωνητ",                         # τηλεφωνητής: voicemail
    r"συνδρομητ",                         # ο συνδρομητής που καλέσατε ...
    r"δεν ειναι διαθεσιμ",                # ... δεν είναι διαθέσιμος
    r"αφηστε (το |ενα )?μηνυμα",          # αφήστε το μήνυμά σας
    r"μετα τον (χαρακτηριστικο )?ηχο",    # μετά τον χαρακτηριστικό ήχο
    r"χαρακτηριστικο ηχο",
    r"εκτος (δικτυου|λειτουργιας)",       # off the network
    r"η κληση σας (προωθειται|εκτρεπεται)",
    r"voice ?mail", r"mailbox",
    r"(is )?not available", r"unavailable",
    r"leave (a |your )?(message|name)",
    r"after the (tone|beep)", r"at the (tone|beep)",
    r"record your message",
    r"(can ?not|can't|cant|unable to) (take|answer) (your|the) call",
    r"the (person|number|subscriber) you (have )?(called|dialled|dialed)",
)]


def is_voicemail_text(text):
    t = speech.norm(text)
    return bool(t) and any(p.search(t) for p in PHRASES)


def has_beep(pcm, rate=16000, min_s=0.2):
    """A steady pure tone between 300 and 2500 Hz lasting `min_s` or more, in float audio at `rate`."""
    n = rate // 50  # 20 ms frames
    win = np.hanning(n)
    freqs = np.fft.rfftfreq(n, 1 / rate)
    band = (freqs >= 300) & (freqs <= 2500)
    need = max(1, int(min_s * 50))
    run, last = 0, None
    for i in range(0, len(pcm) - n + 1, n):
        frame = pcm[i:i + n]
        if np.sqrt(np.mean(frame ** 2)) < 0.01:  # too quiet to be a beep
            run, last = 0, None
            continue
        spec = np.abs(np.fft.rfft(frame * win)) ** 2
        k = int(np.argmax(np.where(band, spec, 0)))
        pure = spec[max(0, k - 2):k + 3].sum() / (spec.sum() + 1e-12)
        if band[k] and pure > 0.7 and (last is None or abs(freqs[k] - last) <= 60):
            run, last = run + 1, freqs[k]
            if run >= need:
                return True
        else:
            run, last = 0, None
    return False
