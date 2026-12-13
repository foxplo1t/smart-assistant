"""voicemail.py: the greeting and the beep that mean your voicemail answered, not you."""
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import voicemail as V  # noqa: E402

results = []


def check(name, cond):
    results.append(bool(cond))
    print(("PASS " if cond else "FAIL ") + name)


for t in ["Ο συνδρομητής που καλέσατε δεν είναι διαθέσιμος.", "Αφήστε το μήνυμά σας μετά τον χαρακτηριστικό ήχο.",
          "Καλέσατε τον τηλεφωνητή", "The person you have called is not available.",
          "Please leave a message after the tone.", "Welcome to the voicemail of", "I can't take your call right now"]:
    check(f"voicemail: {t}", V.is_voicemail_text(t))
for t in ["Yes.", "Hello? Who is this?", "Ναι, στείλ' το.", "Send it to Maria.", "Blue.", "", "Όχι, ξανά.",
          "Γεια σου, τι θέλεις;", "Leave it for tomorrow."]:
    check(f"you: {t!r}", not V.is_voicemail_text(t))

rate = 16000
rng = np.random.default_rng(1)
tt = np.arange(int(rate * 0.4)) / rate
noise = rng.normal(0, 0.01, rate)
beep = np.concatenate([noise[:4000], 0.3 * np.sin(2 * np.pi * 1000 * tt), noise[:4000]])
check("a 0.4 s 1 kHz beep", V.has_beep(beep))
check("a 0.1 s click isn't a beep", not V.has_beep(np.concatenate([noise[:4000], beep[4000:5600], noise[:4000]])))
t2 = np.arange(rate * 2) / rate
f0 = 120 + 30 * np.sin(2 * np.pi * 3 * t2)  # a voice: moving pitch, many harmonics
phase = 2 * np.pi * np.cumsum(f0) / rate
voice = sum((0.5 / h) * np.sin(h * phase) for h in range(1, 20)) * (0.6 + 0.4 * np.sin(2 * np.pi * 4 * t2)) * 0.2
check("a voice isn't a beep", not V.has_beep(voice + noise[:1].repeat(len(voice)) * 0))
check("silence isn't a beep", not V.has_beep(noise))
print(f"\n{sum(results)}/{len(results)} passed")
sys.exit(0 if all(results) else 1)
