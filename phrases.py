"""Everything the assistant says on a call. A discreet, efficient assistant who calls you 'sir'.

Kept short and direct on purpose: no filler, the question first, one clear instruction.
"""
from datetime import datetime


def greeting(items=1):
    h = datetime.now().hour
    part = "Good morning" if 5 <= h < 12 else "Good afternoon" if 12 <= h < 18 else "Good evening"
    if items > 1:
        return f"{part}, sir. Claude here, with {_count(items).lower()} matters for you."
    return f"{part}, sir. Claude here."


def _count(n):
    return {2: "Two", 3: "Three", 4: "Four", 5: "Five"}.get(n, str(n))


def regarding(where):
    return f"Regarding {where}."


def permission(where, desc):
    return f"In {where}, permission is requested to {desc}."


def questions_intro(where, n):
    return f"In {where}, " + ("one question for you." if n == 1 else f"{_count(n).lower()} questions for you.")


def readback(answer):
    return f"I have: {answer}. Shall I send it?"


def readback_choice(answer):
    return f"I have: {answer}. Correct?"


PERM_ASK = "Shall I allow it, sir?"
PERM_DESTRUCTIVE = "This one is destructive, sir. To allow it, say: confirm approve. Otherwise, say no."
PERM_NEED_CONFIRM = "Yes isn't enough for this one, sir. Say: confirm approve. Or no."
PERM_UNCLEAR = "Forgive me, sir. Yes or no?"
PERM_UNCLEAR_DESTRUCTIVE = "Forgive me, sir. Confirm approve, or no?"
PERM_GIVE_UP = "I'll leave that request waiting for you, sir."
ALLOWED = "Allowed, sir."
DENIED = "Denied, sir."

NEXT = "Next."
SENT = "Very good, sir. Passed along."
NOTED = "Noted."
AGAIN = "Of course. Your answer, sir?"
AGAIN_SHORT = "Of course."
SKIPPED = "Very well, I'll leave that one for later."
SILENCE = "Forgive me, sir, I didn't catch that."
UNCLEAR = "My apologies, sir, I couldn't make that out."
GIVE_UP_UNCLEAR = "The line isn't clear, sir. I'll leave this one at the keyboard."
GIVE_UP_CONFIRM = "I'll leave this one at the keyboard, sir."
DETAILS = "The full message reads:"
ALREADY = "You've already handled that at the keyboard, sir."
SNOOZED = "Understood, sir. I won't trouble you for the next hour."
TEST_DONE = "Thank you, sir. That was only a test."
ALERT_INTRO = "Sir, an alert from your home board."
AGAIN_SAID = "Once more."
EXPIRED = "My apologies, sir, that request has expired."
GOODBYE = "That's all, sir. Goodbye."
