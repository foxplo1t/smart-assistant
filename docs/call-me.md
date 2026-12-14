# Call me when Claude is stuck

This works in the **Claude desktop app** and the CLI. When Claude finishes a turn and you stay away for `IDLE_MINUTES_BEFORE_CALL` minutes (default 5), Twilio phones you. "Away" means you haven't typed in that session and haven't touched the keyboard or mouse. The call reads you Claude's question in a short spoken form and listens to your answer. It reads the answer back for you to confirm, then wakes Claude with it.

## On a call
| Say | What happens |
|---|---|
| your answer | It's read back to you: say **"yes"** to send it, **"no"** to answer again |
| "repeat" | Hear the question again |
| "details" | Hear Claude's full message (up to about 1 minute) |
| "skip" | Leave this one for the keyboard and move on |
| "stop calling" | No calls for the next hour |
| "yes" / "no" | Permission prompts. Destructive commands need **"confirm approve"** |
| "option two", "the second one", or a label | Multiple-choice questions (AskUserQuestion); several picks work too |

**Several sessions are merged into one call.** If another session will need you within `BATCH_SECONDS` (default 60), the call waits for it. A session that comes due while the phone is ringing or you're on the call is added to that call. You hear "I have 2 things for you. First: … Next: …", and each answer goes back to its own session.

## Commands
In any Claude session: `/callme status | on | off | snooze [minutes] | test | start | stop`.

From a shell:
```
.venv/Scripts/python.exe manage.py status
.venv/Scripts/python.exe manage.py snooze 120
.venv/Scripts/python.exe manage.py autostart on|off       # start the server by itself when the board phones
.venv/Scripts/python.exe check_twilio.py                  # Twilio account / Greece permission check
.venv/Scripts/python.exe tests/sim_test.py                # full simulated test, no real calls
./start.sh [PROJECT_DIR]                                  # optional: also open a CLI window running claude
./stop.sh
```

## Settings (`.env`)
| Setting | Default | Meaning |
|---|---|---|
| `IDLE_MINUTES_BEFORE_CALL` | 5 | Grace period before calling |
| `CALL_ONLY_WHEN_AWAY_FROM_PC` | true | Also require no keyboard/mouse input for the grace period |
| `NO_CALLS_AFTER_PHONE_APP_MINUTES` | 30 | You messaged Claude from another device (e.g. the Claude app on your phone) while this PC was idle: no calls for this long, unless you use the PC again |
| `GREEK_TTS_VOICE` | `Azure.el-GR-NestorasNeural` (Telnyx) | voice for the Greek parts of what the call says (a Greek answer read back); empty = the main voice says everything |
| `QUIET_HOURS` | empty | e.g. `23-08`: never call in those hours. The morning part (from 04:00) ends early once you're up: a message to Claude from any device, or use of the PC, since 04:00. Home alerts from the board's Wi-Fi watch still phone at any hour |
| `MAX_CALLS_PER_HOUR` | 8 | Safety cap |
| `RETRY_MINUTES` | 10 | One retry when you don't pick up |
| `SERVER_IDLE_EXIT_MINUTES` | 15 | Stop the server and tunnel after this long with nothing to do (0 = keep running) |
| `TTS_VOICE` / `SPEECH_LANGUAGE` | Polly.Matthew-Neural / en-US | Voice and recognition language |
| `LOCAL_STT` / `LOCAL_STT_IDLE_MINUTES` / `LOCAL_STT_WAIT_SECONDS` | 1 / 15 / 4 | Backup recognition on this PC (below); unload after idle minutes; longest wait |
| `SUMMARIZER` | claude | `claude -p --model haiku` rewrites Claude's message as a spoken question. `heuristic` doesn't use an LLM |

After changing `.env`, restart the server with `/callme stop`. It starts again by itself when a call is needed, or you can run `/callme start`.

## How it works
- **`hook.py`** is registered in `~/.claude/settings.json`:
  - **SessionStart** does nothing: the server only runs while a call may be needed.
  - **UserPromptSubmit** notes that you typed (in `state/typed/`, and to the server if it's up), which cancels any pending call for that session.
  - **Stop** (`asyncRewake`, timeout 1 h) waits in the background for the grace period on its own, without the server. Only if you stayed away (no typing in that session, no keyboard or mouse for `IDLE_MINUTES_BEFORE_CALL`) and Claude's last message asks you something does it start the server and the cloudflared quick tunnel (about 30 s) and hand the call over. A message that only reports what was done (no question, choice or action left for you) gets no call: `speech.py` asks the summarizer for the spoken question first, and it answers NOTHING for those (the heuristic summarizer looks for a question mark, or the Greek ";"). When you answer by phone, it exits with code 2, which wakes Claude with your answer.
  - **PermissionRequest** acts only if you've already been away from the PC for the grace period. It phones you and returns allow or deny, or the AskUserQuestion answers. If you're at the PC, or come back before picking up, the normal dialog shows instead.
- **`server.py`** (FastAPI, `127.0.0.1:8765`) runs one call at a time.
  - Every Twilio webhook must carry a valid `X-Twilio-Signature`.
  - A watchdog restarts the tunnel if it stops answering, and the tunnel is also checked before each call.
  - Internal endpoints need a per-start random token and refuse anything that came through the tunnel.
  - It stops itself and the tunnel once nothing has needed them (no call, nothing queued, no hook waiting for an answer) for `SERVER_IDLE_EXIT_MINUTES` (default 15; 0 keeps it running). The hooks and `callme_watch.py` start it again when needed.
- **`speech.py`** turns Claude's message into 2–3 spoken sentences and interprets what you say (English or Greek: ναι, όχι, επανάλαβε, άκυρο, επιλογή δύο...).
- **`local_stt.py`**: backup speech recognition on this PC.
  - The first question of a call also starts `<Start><Stream>`: the provider sends your side of the call (8 kHz mu-law) to `/twilio/stream/<job>/<secret>`. Only the last 90 s are kept, in memory, and dropped when the call ends.
  - The provider's recognition still answers first. When it heard nothing, gave up (confidence under 0.2), heard something that doesn't fit the question, or it was an answer in your own words, the PC re-reads that reply with Whisper large-v3-turbo (CPU, int8) and uses it if it's clearer.
  - Azure first: the PC sends the reply's audio to Azure Speech (the same resource as the Greek voice) as Greek and as English at once and keeps the better reading; it was far better at Greek on phone audio than Whisper (19 of 20 test replies against 14). Whisper, below, is the fallback when Azure can't be reached. `AZURE_STT=0` keeps the audio on the PC.
  - Greek (Whisper): every reply is decoded twice, in Greek (starting from a short Greek context, "Ναι. Όχι.") and in English (no context), and the better reading wins; a word the call understands (yes, no, skip, repeat, in either language) beats made-up words. Whisper's own language guess on phone audio called short Greek replies English, and giving it the question as context made it copy the question. "ναι" and "όχι" heard as Latin letters ("ne", "ohi") still count. On 40 test replies at phone quality (Azure voices, clean and with noise) Greek went from 8 to 14 of 20 right and English stayed at 19 of 20; each reply takes about 1 s.
  - Speed: Whisper normally reads a padded 30 s window (about 6 s per reply on an i5-14400F). It's fed just the speech instead (Silero voice detection first), which takes 0.4–1 s, plus a cut for the repeats a short window causes. Silence takes 20 ms and never reaches the model.
  - The model (~1.6 GB, Hugging Face cache) loads while the phone rings and unloads after `LOCAL_STT_IDLE_MINUTES`. If it's missing or slower than `LOCAL_STT_WAIT_SECONDS`, calls carry on with the provider's result.
- **Logs:** `calls.log` (rotating, phone numbers and secrets masked), plus `logs/` for the server, tunnel and hook.

## Voicemail and missed calls
The provider's answering-machine detection is off (it held the voice back up to 6 s), so the PC works it out itself from the call's audio while the voice is already talking (`voicemail.py`). In the first 10 seconds it looks for the voicemail beep (one steady pure tone of 0.2 s or more) and for the network's greeting in Greek or English ("Ο συνδρομητής που καλέσατε δεν είναι διαθέσιμος", "leave a message after the tone"), from the phone's recognition and the PC's. Either one hangs up right away and counts the call as not answered, so you're called again after `RETRY_MINUTES`. Long talking alone doesn't count: that could be you asking who it is. Once you've given a reply it understood, the watch stops. `VOICEMAIL_DETECT=false` turns this off (it is off here, by choice): a call that reaches voicemail then talks to it until it gives up.

A call you didn't answer, or that reached your voicemail, is posted on Discord through the relay: when it called, what was waiting (up to 5 things, each with its project and the message), and whether it calls once more (and when) or has stopped. A call you answered but where it heard no reply in two tries ("I couldn't hear a reply") is posted too. Home alerts aren't posted again (the board already sent them), and test calls aren't posted. `MISSED_CALL_DISCORD=false` turns this off.

## Home alerts from the board
While the server runs it also checks the relay every 15 seconds (`pc.php`) for alerts the board left there, such as a watched phone joining the home Wi-Fi. Each one is a short call that says the alert twice and hangs up; there is nothing to answer. Alerts ignore snooze and quiet hours, but not `/callme off`, and count towards `MAX_CALLS_PER_HOUR`. When the PC is off there is no call, only the Discord alert. `ALERT_CALLS=false` in `.env` turns this off.

With `manage.py autostart on`, the call server doesn't have to be running: `callme_watch.py` starts from logon, hidden, and while the server is off it checks the relay every 20 seconds. When the board has left an alert it starts the server (no Claude window) and hands the alert over (`state/pending_alerts.json`), so the call still happens, about 30 seconds later than with the server already up. Its log is `logs/watch.log`. `manage.py autostart off` removes it.

## Provider: Telnyx (Greek number) or Twilio
`PROVIDER=telnyx|twilio` in `.env`; everything provider-specific is in `providers.py`.
- **Telnyx** (Greek +30 local number, $1 setup + $1/month): `telnyx_setup.py` allows calls to Greece on the outbound
  profile, creates the TeXML app `call-me`, links your Greek number and switches `PROVIDER=telnyx`. Voice
  `Polly.Arthur-Neural` (British male) by default; in use: `Azure.en-GB-OllieMultilingualNeural`. Speech `deepgram/nova-3` with language `multi` (English and Greek; `TELNYX_SPEECH_LANGUAGE`). No answering-machine detection (it delayed the voice by up to 6 s). A different Telnyx voice goes in `TELNYX_TTS_VOICE` (any `Polly.`, `Azure.`, `Telnyx.NaturalHD.` ... voice Telnyx's `<Say>` accepts), so `TTS_VOICE` can keep the Twilio one. The number went live on 2026-12-13; the first live call showed the PC's recogniser making up a loop after the reply ("Thank you. Yes. Yes. Yes."), which `local_stt.cut_tail_loop` now drops. Webhooks: Ed25519 signature when `TELNYX_PUBLIC_KEY`
  is set (Portal > Keys & Credentials > Public Key); otherwise per-call 128-bit secret + CallSid pinned on first contact.
- Tests: `tests/sim_test.py` (Twilio mode) and `tests/sim_telnyx_test.py` (Telnyx mode), no real calls. `tests/sim_local_stt_test.py` streams speech made with the Windows voice and checks that the PC recovers what the phone missed (loads the real model). `tests/speech_test.py`: reply matching in English and Greek.

## Twilio trial notes
- Calls come from Twilio's shared trial number (`+4915888623971`). A trial account can't buy its own number until it's upgraded. After upgrading, put your number in `TWILIO_FROM_NUMBER`.
- The trial rejects answering-machine detection, call timeouts and status-callback options. The server falls back automatically and polls the call status instead. Because of this, voicemail counts as an answered call.
- The trial's first voice request (from `TwilioProxy`) has **no signature header**. It's accepted only if three things match: the per-call 128-bit secret in the URL, the CallSid returned when the call was placed, and your AccountSid. Every other request needs a valid signature.
- Calls to Greece must be allowed: Console → Voice → Settings → Geo permissions → Greece.

## Undo
The hooks are in `~/.claude/settings.json`; backups sit next to it as `settings.json.bak-<timestamp>`. The skill is in `~/.claude/skills/callme/`.
