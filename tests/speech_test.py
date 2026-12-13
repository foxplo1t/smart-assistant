"""Unit tests: how spoken replies are understood (English and Greek), and local_stt's helpers.

Run:  .venv/Scripts/python.exe tests/speech_test.py
"""
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import local_stt  # noqa: E402
import speech  # noqa: E402

results = []
sys.stdout.reconfigure(encoding="utf-8")


def check(name, cond, extra=""):
    results.append((name, bool(cond)))
    print(("PASS " if cond else "FAIL ") + name + (f"  [{extra}]" if extra and not cond else ""))


Q = {"question": "Which colour?", "options": [{"label": "Blue"}, {"label": "Red"}, {"label": "Green"}]}


def main():
    print("-- English (unchanged) --")
    check("yes", speech.is_yes("Yes."))
    check("that's right", speech.is_yes("Yes, that's right."))
    check("no is a rejection", speech.is_reject("No."))
    check("permission yes", speech.permission_choice("Yes, allow it.", False) == "allow")
    check("destructive needs confirm approve", speech.permission_choice("Yes.", True) == "need_confirm")
    check("confirm approve", speech.permission_choice("Confirm approve.", True) == "allow")
    check("skip command", speech.command("Skip.") == "skip")
    check("option two", speech.match_options("Option two please.", Q) == (["Red"], False))

    print("-- Greek --")
    check("ναι", speech.is_yes("Ναι."))
    check("ναί with accent", speech.is_yes("Ναί!"))
    check("σωστά", speech.is_yes("Σωστά."))
    check("όχι rejects", speech.is_reject("Όχι."))
    check("λάθος rejects", speech.is_reject("Όχι, λάθος."))
    check("permission ναι", speech.permission_choice("Ναι, προχώρα.", False) == "allow")
    check("permission όχι", speech.permission_choice("Όχι.", False) == "deny")
    check("destructive: ναι alone isn't enough", speech.permission_choice("Ναι.", True) == "need_confirm")
    check("destructive: επιβεβαιώνω έγκριση", speech.permission_choice("Επιβεβαιώνω έγκριση.", True) == "allow")
    check("επανάλαβε = repeat", speech.command("Επανάλαβε.") == "repeat")
    check("λεπτομέρειες = details", speech.command("Λεπτομέρειες.") == "details")
    check("άκυρο = skip", speech.command("Άκυρο.") == "skip")
    check("άσ' το = skip", speech.command("Άσ' το.") == "skip")
    check("snooze in Greek", speech.command("Σταμάτα να με παίρνεις.") == "snooze")
    check("επιλογή δύο", speech.match_options("Επιλογή δύο.", Q) == (["Red"], False))
    check("το τρίτο", speech.match_options("Το τρίτο.", Q) == (["Green"], False))
    check("a Greek free answer stays as said", speech.match_options("Κάν' το αύριο", Q) == (["Κάν' το αύριο"], True))

    print("-- local_stt helpers --")
    x = np.linspace(-32000, 32000, 4001).astype(np.int32)
    sign = np.where(x < 0, 0x80, 0)
    mag = np.minimum(np.abs(x), 32635) + 0x84
    exp = np.clip(np.floor(np.log2(mag)).astype(np.int32) - 7, 0, 7)
    enc = (~(sign | (exp << 4) | ((mag >> (exp + 3)) & 0x0F)) & 0xFF).astype(np.uint8)
    back = local_stt.ULAW[enc] * 32768
    err = np.max(np.abs(back - x) / np.maximum(np.abs(x), 256))
    check("mu-law decoding matches G.711 (within 4%)", err < 0.04, err)
    pcm = local_stt.ulaw_to_pcm16k(enc.tobytes())
    check("8 kHz -> 16 kHz doubles the samples", len(pcm) == 2 * len(enc) and pcm.dtype == np.float32)
    check("loop cut: Yes. Yes. Yes.", local_stt.first_period([1, 2, 1, 2, 1, 2]) == [1, 2])
    check("loop cut keeps a non-loop", local_stt.first_period([1, 2, 3, 4]) == [1, 2, 3, 4])
    words = [" Option", " two", ",", " option", " two", ",", " please"]
    check("loose loop cut: 'Option two, option two, please'", "".join(local_stt.cut_loop(words)) == " Option two,")
    tl = lambda s: "".join(local_stt.cut_tail_loop(s)).strip()
    words = [" Thank", " you", ".", " Yes", ".", " Yes", ".", " Yes", ".", " Yes", ".", " Yes", ".", " Yes", "."]
    check("made-up loop after the reply goes: 'Thank you. Yes. Yes. Yes...'", tl(words) == "Thank you.", tl(words))
    words = [" Send", " it", " to", " Maria", ",", " to", " Maria", ",", " to", " Maria", ",", " to"]
    check("a 2-word loop after the reply goes", tl(words) == "Send it", tl(words))
    words = [" Yes", ".", " Yes", ".", " Yes", "."]
    check("a reply that is only the loop keeps one round", tl(words) == "Yes.", tl(words))
    words = [" Yes", ",", " yes", ",", " send", " it"]
    check("a repeat that isn't at the end stays", local_stt.cut_tail_loop(words) == words)
    words = [" Option", " one", ".", " Yes", ".", " Yes", "."]
    check("two repeats aren't a loop", local_stt.cut_tail_loop(words) == words)
    words = [" Tell", " Claude", " to", " tell", " Bob"]
    check("no cut when only one word repeats", local_stt.cut_loop(words) == words)
    for junk in ("Thank you.", "Thanks for watching!", "Υπότιτλοι από την κοινότητα Amara.org", "Ευχαριστώ πολύ."):
        check(f"Whisper silence junk dropped: {junk}", local_stt._JUNK.match(junk))
    check("a real reply isn't junk", not local_stt._JUNK.match("Thank you, send it."))
    check("silence finds no speech", local_stt.speech_only(np.zeros(16000 * 3, np.float32)) is None)

    failed = [n for n, ok in results if not ok]
    print(f"\n{len(results) - len(failed)}/{len(results)} passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
