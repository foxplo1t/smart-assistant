"""Turn Claude's transcript into short spoken text, and classify spoken replies."""
import json
import os
import re
import shutil
import subprocess
import unicodedata
from pathlib import Path

import config

log = config.get_logger()


# ---------------- transcript ----------------
def _entries(path):
    out = []
    try:
        with open(path, encoding="utf-8") as f:
            for line in f:
                try:
                    e = json.loads(line)
                except ValueError:
                    continue
                if e.get("type") in ("user", "assistant") and not e.get("isSidechain"):
                    out.append(e)
    except (OSError, TypeError):
        pass
    return out


def turn_count(path):
    """Number of user/assistant entries; grows when anyone acts in the session."""
    return len(_entries(path))


def _is_real_prompt(e):
    if e.get("type") != "user":
        return False
    c = e.get("message", {}).get("content")
    if isinstance(c, str):
        return True
    return isinstance(c, list) and not any(b.get("type") == "tool_result" for b in c if isinstance(b, dict))


def last_assistant_text(path):
    """All assistant text since the user's last real prompt (last 4000 chars)."""
    texts = []
    for e in reversed(_entries(path)):
        if _is_real_prompt(e):
            break
        if e["type"] == "assistant":
            for b in reversed(e.get("message", {}).get("content") or []):
                if isinstance(b, dict) and b.get("type") == "text" and b.get("text", "").strip():
                    texts.insert(0, b["text"].strip())
    return "\n\n".join(texts)[-4000:]


def last_tool_use(path):
    for e in reversed(_entries(path)):
        if e["type"] == "assistant":
            blocks = [b for b in e.get("message", {}).get("content") or []
                      if isinstance(b, dict) and b.get("type") == "tool_use"]
            if blocks:
                return blocks[-1]
    return None


# ---------------- making text speakable ----------------
_PATHLIKE = re.compile(r"(?:[A-Za-z]:)?[\w.~\-]*[/\\][\w.\-/\\~]+")


def _basename(m):
    p = m.group(0).rstrip("/\\")
    name = re.split(r"[/\\]", p)[-1]
    return name or "a folder"


def speakable(text):
    t = re.sub(r"```.*?```", " ", text, flags=re.S)
    t = re.sub(r"https?://\S+", "a link", t)
    t = re.sub(r"`([^`]{0,40})`", r"\1", t)
    t = re.sub(r"`[^`]*`", "", t)
    t = _PATHLIKE.sub(_basename, t)
    t = re.sub(r"^\s*[#>*\-]+\s*", "", t, flags=re.M)  # headings, bullets, quotes
    t = re.sub(r"\*\*|__|\*|_|#|\|", " ", t)
    t = re.sub(r"\s+", " ", t)
    return t.strip()


def speakable_command(cmd):
    c = cmd.strip().splitlines()[0] if cmd.strip() else ""
    c = c[:200]
    c = re.sub(r"[\"']", "", c)
    c = _PATHLIKE.sub(_basename, c)
    c = c.replace("&&", " and then ").replace("||", " or else ").replace("|", " piped to ")
    c = c.replace(">", " into ").replace(";", ",")

    def flag(m):
        f = m.group(0)
        if f.startswith("--"):
            return f[2:].replace("-", " ")
        return "dash " + " ".join(f[1:]) if len(f) <= 4 else f[1:]

    c = re.sub(r"(?<!\w)--?[A-Za-z][\w\-]*", flag, c)
    return re.sub(r"\s+", " ", c).strip()


def _sentences(t):
    return [s.strip() for s in re.split(r"(?<=[.!?])\s+", t) if s.strip()]


NOTHING = "NOTHING"  # the summariser's answer when the message asks nothing of you


def _asks(sentence):
    """Ends in a question mark (or the Greek one, ";", after Greek words)."""
    return sentence.endswith("?") or (sentence.endswith(";") and bool(re.search(r"[\u0370-\u03ff]", sentence)))


def heuristic_question(text):
    """The last question in the message with the sentence before it, or "" when it asks nothing."""
    s = _sentences(speakable(text))
    q_idx = [i for i, x in enumerate(s) if _asks(x)]
    if not q_idx:
        return ""
    i = q_idx[-1]
    return " ".join(s[max(0, i - 1): i + 1])[:450]


def claude_question(text):
    exe = shutil.which("claude")
    if not exe:
        return None
    prompt = (
        "You are a discreet, efficient personal assistant phoning your employer; address him as 'sir' "
        "once. Rewrite the message below (written by an AI coding assistant) as what you'd say on the "
        "phone: direct, 1 or 2 short sentences, only what matters, ending with the exact question or "
        "choice he must answer. No greeting, no filler, no code, no commands, "
        "no file paths (say a file's name only), no URLs, no markdown, no lists. Keep the essential "
        "choice or question the user must answer. Always in English, even when the message has Greek in "
        "it: translate the Greek (keep names as they are). Output only the spoken text.\n"
        "If the message doesn't ask him anything or need anything from him (it only reports what was done, "
        "with no question, choice, decision or action left for him), output exactly " + NOTHING + " instead.\n\n"
        "<message>\n"
        + text + "\n</message>"
    )
    env = config.clean_env({"CALLME_DISABLE": "1"})  # never trigger our own hooks
    try:
        r = subprocess.run([exe, "-p", "--model", "haiku"], input=prompt, capture_output=True,
                           text=True, encoding="utf-8", timeout=120, cwd=config.STATE, env=env)
    except (subprocess.TimeoutExpired, OSError) as e:
        log.warning(f"claude summariser failed: {e}")
        return None
    out = speakable(r.stdout or "").strip().strip("\"'“”")
    if r.returncode == 0 and out.rstrip(".").upper() == NOTHING:
        return NOTHING
    if r.returncode != 0 or len(out) < 10:
        log.warning(f"claude summariser rc={r.returncode} err={(r.stderr or '')[:200]}")
        return None
    return out[:600]


def question_from(text):
    """What to say on the call, or "" when the message asks nothing of you (then there's no call)."""
    if not text.strip():
        return ""
    if config.SUMMARIZER == "claude":
        q = claude_question(text)
        if q == NOTHING:
            return ""
        if q:
            return q
    return heuristic_question(text)


# ---------------- permission prompts ----------------
DESTRUCTIVE = re.compile(
    r"rm\s+(-\w+\s+)*-\w*[rRf]|\brmdir\b|\bdel\s+/[sq]|Remove-Item.*-Recurse|"
    r"git\s+push\b.*(--force|\s-f\b)|git\s+reset\s+--hard|git\s+clean\s+-\w*f|git\s+branch\s+-D|"
    r"\bsudo\b|\brunas\b|\bmkfs|\bdd\s+if=|\bformat\s+[a-z]:|chmod\s+-R|chown\s+-R|"
    r"drop\s+(table|database)|truncate\s+table|"
    r"\.env\b|credential|secret|passw|token|api[_-]?key|id_rsa|\.ssh|\.aws|\.npmrc|keychain|"
    r"curl[^|]*\|\s*(ba)?sh|iwr[^|]*\|\s*iex",
    re.I,
)


def describe_tool(tool):
    """Return (spoken description, destructive?)."""
    if not tool:
        return "use a tool", False
    name = tool.get("name", "a tool")
    inp = tool.get("input") or {}
    destructive = bool(DESTRUCTIVE.search(json.dumps(inp)))
    if name in ("Bash", "PowerShell"):
        cmd = inp.get("command", "")
        destructive = bool(DESTRUCTIVE.search(cmd))
        desc = inp.get("description")
        spoken = f"run a command" + (f" to {desc[0].lower() + desc[1:]}" if desc else "")
        return f"{spoken}. The command is: {speakable_command(cmd)}", destructive
    if name in ("Edit", "MultiEdit", "Write", "NotebookEdit"):
        fp = inp.get("file_path") or inp.get("notebook_path") or ""
        verb = "write to" if name == "Write" else "edit"
        destructive = bool(DESTRUCTIVE.search(fp))  # judge edits by target file, not content
        return f"{verb} the file {Path(fp).name or 'a file'}", destructive
    if name in ("WebFetch",):
        m = re.search(r"https?://([^/]+)", inp.get("url", ""))
        return f"fetch a web page from {m.group(1) if m else 'the web'}", destructive
    if name.startswith("mcp__"):
        parts = name.split("__")
        return f"use the {parts[-1].replace('_', ' ')} tool from {parts[1]}", destructive
    return f"use the {name} tool", destructive


# ---------------- voices ----------------
_GREEK = re.compile(r"[\u0370-\u03ff\u1f00-\u1fff]")


def voice_parts(text):
    """`text` split into (part, is_greek) clauses, so Greek ones get a Greek voice (an English word
    inside a Greek clause stays with it): "I have: Ανέβασέ το στο GitHub. Shall I send it?" ->
    [("I have:", False), ("Ανέβασέ το στο GitHub.", True), ("Shall I send it?", False)]."""
    parts = []
    for clause in re.split(r"(?<=[.!?:;])\s+", (text or "").strip()):
        if not clause:
            continue
        greek = bool(_GREEK.search(clause))
        if parts and parts[-1][1] == greek:
            parts[-1] = (parts[-1][0] + " " + clause, greek)
        else:
            parts.append((clause, greek))
    return parts


# ---------------- reply classification ----------------
def norm(s):
    s = unicodedata.normalize("NFD", (s or "").lower())
    s = "".join(c for c in s if not unicodedata.combining(c))  # Greek accents: "ναί" == "ναι"
    return re.sub(r"\s+", " ", re.sub(r"[^\w\s']", " ", s)).strip()


YES = {"yes", "yeah", "yep", "yup", "yes please", "yes send it", "send it", "send", "correct",
       "that's right", "thats right", "yes that's right", "yes yes", "sure", "ok", "okay", "yes sir",
       "that's correct", "thats correct", "yes correct", "go ahead", "yes go ahead", "please do",
       "do it", "affirmative", "please send it", "yes please send it", "exactly"}
PERM_YES = {"yes", "yeah", "yep", "yes allow", "allow", "allow it", "approve", "yes approve",
            "yes please", "yes allow it", "yes do it", "do it", "go ahead", "yes go ahead"}
PERM_NO = {"no", "nope", "deny", "deny it", "no deny", "reject", "don't", "dont", "no don't",
           "no thanks", "no thank you", "do not", "stop", "no no"}
CONFIRM_APPROVE = re.compile(r"\bconfirm(ed|s)? (and )?approv(e|ed|al)\b|\bεπιβεβαιωνω (και )?εγκρι(νω|ση)\b")


def is_yes(s):
    return norm(s) in YES


def permission_choice(s, destructive):
    n = norm(s)
    if n in PERM_NO:
        return "deny"
    if destructive:
        return "allow" if CONFIRM_APPROVE.search(n) else ("need_confirm" if n in PERM_YES else None)
    if n in PERM_YES or CONFIRM_APPROVE.search(n):
        return "allow"
    return None


def clean_answer(s):
    """Strip control chars and leading chars Claude's input treats specially (/ ! #)."""
    s = re.sub(r"[\x00-\x1f\x7f]", " ", s or "").strip()
    s = re.sub(r"^[/!#&@]+\s*", "", s)
    # Speech recognition sometimes doubles a short answer ("Blue blue.") -> "Blue."
    m = re.fullmatch(r"(\w+)[.,!?]?[ ,]+\1([.!?]?)", s, flags=re.I)
    return (m.group(1) + (m.group(2) or ".")) if m else s


# ---------------- voice commands (work at any point in a call) ----------------
REPEAT = {"repeat", "repeat that", "repeat please", "say that again", "say it again", "again",
          "what", "pardon", "sorry", "come again", "what did you say", "repeat the question"}
DETAILS = {"details", "more details", "tell me more", "more", "read it all", "read everything",
           "read the full message", "full message", "read the whole message", "more info", "explain"}
SKIP = {"cancel", "never mind", "nevermind", "skip", "skip it", "later", "not now", "leave it",
        "i'll do it later", "nothing", "nothing else", "that's all", "thats all", "no thanks",
        "no thank you", "goodbye", "bye", "hang up"}
SNOOZE = re.compile(r"\b(stop calling|snooze|don't call|do not call|pause (the )?calls|"
                    r"σταματα να με παιρνεις|μη με παιρνεις|μην με παιρνεις)\b")
REJECT = {"no", "nope", "wrong", "that's wrong", "thats wrong", "no that's wrong", "incorrect",
          "not right", "no no"}


def command(s):
    """Classify an utterance as a call-control command, or None if it's an actual answer."""
    n = norm(s)
    if n in REPEAT:
        return "repeat"
    if n in DETAILS:
        return "details"
    if SNOOZE.search(n):
        return "snooze"
    if n in SKIP:
        return "skip"
    return None


def is_reject(s):
    return norm(s) in REJECT


_CORRECTION = re.compile(r"^\W*(no|nope|wrong|οχι|όχι|λαθος|λάθος)\b[\W]*(i said|i meant|i say|it's|it is|it was|"
                         r"είπα|ειπα|εννοώ|εννοω|λέω|λεω|είναι|ειναι)?\W*(?P<rest>\w.*)$", re.IGNORECASE)


def correction(s):
    """'No, I said yes.' after a read-back: the corrected answer ('yes.'), or None."""
    m = _CORRECTION.match(s or "")
    return m.group("rest").strip() if m else None


def details_text(text, limit=1400):
    t = speakable(text or "")
    if len(t) > limit:
        t = t[:limit].rsplit(" ", 1)[0] + ". That's where I'll stop reading."
    return t or "There's nothing more to read."


# ---------------- AskUserQuestion (multiple choice) ----------------
_ORDINALS = {"one": 1, "first": 1, "1": 1, "two": 2, "second": 2, "2": 2,
             "three": 3, "third": 3, "3": 3, "four": 4, "fourth": 4, "4": 4}

# Greek replies (the PC's own recognition understands Greek). norm() drops accents, so the words
# here are written without them.
# How "ναι" and "όχι" come out when heard wrong (Deepgram, or Whisper on a short reply). On its own
# after "Is that right?" none of these means anything else: a live "Ναι" came out "Με." (2026-12-13).
# Only for confirming an answer; a permission still needs a clear word.
YES |= {"nai", "ne", "nai nai", "ne ne", "me", "με", "νε", "νη", "μαι", "με με", "νε νε"}
PERM_YES |= {"nai", "ne"}
PERM_NO |= {"ohi", "oxi", "ochi", "ohi ohi", "oxi oxi"}
REJECT |= {"ohi", "oxi", "ochi", "ohi ohi", "oxi oxi", "aussie", "ossie", "οχη", "ωχι", "οχοι"}
YES |= {"ναι", "ναι ναι", "σωστα", "ναι σωστα", "ενταξει", "μαλιστα", "οκ", "στειλ το", "στειλτο",
        "ναι στειλ το", "προχωρα", "ναι προχωρα", "ακριβως", "βεβαιως", "ναι παρακαλω"}
PERM_YES |= {"ναι", "ναι ναι", "προχωρα", "ναι προχωρα", "εγκρινω", "ναι εγκρινω", "ενταξει", "κανε το",
             "ναι κανε το"}
PERM_NO |= {"οχι", "οχι οχι", "μη", "μην το κανεις", "οχι μην το κανεις", "αρνουμαι", "σταματα",
            "οχι ευχαριστω"}
REJECT |= {"οχι", "οχι οχι", "λαθος", "οχι λαθος", "δεν ειναι σωστο", "οχι δεν ειναι σωστο"}
REPEAT |= {"ξανα", "επαναλαβε", "τι", "πες το ξανα", "συγγνωμη", "οριστε", "τι ειπες", "παλι"}
DETAILS |= {"λεπτομερειες", "περισσοτερα", "πες μου περισσοτερα", "διαβασε τα ολα", "εξηγησε"}
SKIP |= {"ακυρο", "ασ το", "ασ' το", "ασ'το", "αστο", "αργοτερα", "οχι τωρα", "παραλειψε", "τιποτα", "αντιο", "κλεισε",
         "τιποτα αλλο", "αυτα", "αυτα ειναι"}
_ORDINALS.update({"ενα": 1, "πρωτο": 1, "πρωτη": 1, "δυο": 2, "δευτερο": 2, "δευτερη": 2,
                  "τρια": 3, "τριτο": 3, "τριτη": 3, "τεσσερα": 4, "τεταρτο": 4, "τεταρτη": 4})
_ORDINAL_LEADS = ("option", "number", "the", "and", "or", "επιλογη", "νουμερο", "το", "η", "και")


def ask_prompt(q, index, total):
    head = f"Question {index} of {total}. " if total > 1 else ""
    opts = q.get("options") or []
    listed = " ".join(f"Option {i}: {speakable(o.get('label', ''))}." for i, o in enumerate(opts, 1))
    multi = " You may choose more than one." if q.get("multiSelect") else ""
    return f"{head}{speakable(q.get('question', ''))} {listed}{multi} Which would you like, sir?".strip()


def match_options(heard, q):
    """Map a spoken reply to option labels. Returns (labels, is_custom)."""
    opts = [o.get("label", "") for o in (q.get("options") or [])]
    n = norm(heard)
    words = n.split()
    picked = []
    for label in opts:  # label spoken (whole label, or label contained in the reply)
        ln = norm(label)
        if ln and (ln == n or re.search(rf"\b{re.escape(ln)}\b", n)):
            picked.append(label)
    if not picked:  # "option two", "the second one", "number 1"
        for i, w in enumerate(words):
            if w in _ORDINALS and (i == 0 or words[i - 1] in _ORDINAL_LEADS
                                   or len(words) <= 3):
                k = _ORDINALS[w]
                if 1 <= k <= len(opts) and opts[k - 1] not in picked:
                    picked.append(opts[k - 1])
    if not q.get("multiSelect"):
        picked = picked[:1]
    if picked:
        return picked, False
    return [clean_answer(heard)], True


if __name__ == "__main__":
    # hook.py asks this before starting the call server: {"text", "transcript_path"} on stdin,
    # {"question": "..."} out ("" = nothing to ask, so no call).
    import sys
    sys.stdout.reconfigure(encoding="utf-8")
    p = json.loads(sys.stdin.buffer.read().decode("utf-8") or "{}")
    msg = p.get("text") or last_assistant_text(p.get("transcript_path"))
    print(json.dumps({"question": question_from(msg or "")}))
