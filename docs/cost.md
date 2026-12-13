# Price list and running cost

This document lists what the system costs to run: every paid or free service it uses, every call it makes to the Claude API with its measured size and price, and a monthly estimate. The board's memory, flash, power and network use are in [resources.md](resources.md).

Prices were checked on 10 December 2026 and again on 13 December 2026, when the phone line went live; the phone figures are the real charges from the Telnyx account's detail records for the first 16 calls. Token counts were measured with the API's token-counting endpoint on the exact request bodies the firmware builds (`esp32/src/sorter.cpp`, `writer.cpp`, `school.cpp`), filled with Greek text of the given size.

## Summary

| Item | Monthly cost | Notes |
|---|---|---|
| Claude API (board) | about $1.55 (estimate); at most $15.50 from the $0.50 daily cap, or the workspace's monthly limit if that is lower | Input tokens measured per call below; the monthly figure assumes the volumes in the estimate |
| Telnyx (phone calls from the PC) | about $2.50: $1.00 for the Greek number and about $0.05 a call, 30 calls assumed | Measured on the first 16 calls; see [Phone calls](#phone-calls) |
| Azure Speech, recognition of call replies | about $0.25, or $0 on the free tier | About 30 s of audio a call (each reply sent as Greek and as English); $1 an hour on the Standard tier, 5 hours a month free on F0 |
| Azure Speech, Greek voice on the Echo | $0 on the free tier; about $1.50 on Standard | About 100,000 characters a month; F0 includes 500,000, Standard charges about $15 per million. Check the resource's pricing tier in the Azure portal |
| Electricity for the board | about €0.06 (€0.70 a year) | Estimated 0.4 to 0.5 W around the clock, see [resources.md](resources.md#power) |
| Voice Monkey (plays audio on the Echo) | $0 | Free plan: 200 requests a month; see the warning below |
| Relay hosting | $0 extra | Runs on an existing shared-hosting plan |
| Cloudflare Tunnel, Discord, Gmail IMAP, iCloud CalDAV, Open-Meteo | $0 | Free |
| Claude Code on the PC (summarizing a question for a call) | $0 extra | Runs `claude -p` with Haiku on the owner's Claude Code plan |
| **Total** | **about $4.30 a month (estimate), $5.80 if the Speech resource is on Standard** | |

## Claude API

### Prices

| Model | Input | Output | Used for |
|---|---|---|---|
| Claude Haiku 5.5 (`claude-haiku-5-5`) | $0.10 per million tokens | $0.50 per million tokens | Sorting every email |
| Claude Sonnet 5.5 (`claude-sonnet-5-5`) | $2.00 per million tokens | $10.00 per million tokens | Drafts, digests, briefing, calendar checks |

The firmware charges every call against its daily meter at these prices (`writer::costMicros`), using the token counts the API returns.

### Every call, measured

"Typical" uses an ordinary email or day; "largest" fills every input to its cap and the output to `max_tokens`, so it is the most one call can cost. Input tokens are measured; typical output tokens are an estimate from the size of real answers.

| Job | Model | Input tokens (typical / largest) | Output tokens (typical / cap) | Cost per call (typical / largest) |
|---|---|---|---|---|
| Sort an email | Haiku 5.5 | 1,442 / 3,244 (6 KB of email text) | about 80 / 400 | $0.0002 / $0.0005 |
| Reply draft | Sonnet 5.5 | 1,585 / 8,589 (6 KB email, 4 KB thread, 2.8 KB past emails, 11.6 KB about-me notes) | about 300 / 2,000 | $0.006 / $0.037 |
| Digest (09:00 and 18:00) | Sonnet 5.5 | 1,659 for 30 emails | about 250 / 1,000 | $0.006 / $0.013 |
| Morning briefing (two versions: Discord and spoken Greek) | Sonnet 5.5 | 1,830 | about 700 / 1,600 | $0.011 / $0.020 |
| Calendar check of a university email or post | Sonnet 5.5 | 4,016 / 9,236 (6 KB of text, 80 calendar events) | about 150 / 1,500 | $0.010 / $0.034 |
| Hours look-up: an all-day event whose email links to a page with the times (firmware 0.9.25) | Sonnet 5.5 with the web fetch tool | about 11,400 (the fetched page is part of the input) | about 400 / 1,500 | $0.027 / $0.04 |
| Calendar check with a timetable PDF | Sonnet 5.5, thinking on | depends on the PDF, a few thousand per page | up to 16,000 | about $0.05 to $0.18 |
| About-me notes from 150 sent emails (PC, once) | Sonnet 5.5, thinking on | the 150 emails | up to 16,000 | about $0.10 |

Calls that cost nothing: a reply draft until you press Draft reply on Discord (the box for context is optional); newsletters, bulk mail, Gmail's Promotions and Social tabs and muted senders are filtered in code and never reach a model; an alarm that repeats reuses the briefing it already has; a department post saved again with the same text is skipped by its hash; a digest with only noise in it is not written.

### Monthly estimate

| Job | How often | Monthly cost |
|---|---|---|
| Sorting | 400 emails | $0.07 |
| Drafts | Only when Draft reply is pressed (since firmware 0.9.20); 20, half with the about-me notes | $0.18 |
| Digests | 60 | $0.35 |
| Briefings | 30 | $0.32 |
| Calendar checks | 40 emails and posts | $0.38 |
| Timetable PDFs | 1 or 2 | $0.15 |
| Hours look-ups | 3 | $0.08 |
| **Total (estimate)** | | **about $1.55 a month, or $0.05 a day** |

The board's status shows the real figure for the day (`python manage.py esp status`, line "AI today"). A quiet day costs under one cent; a day with several drafts and a timetable PDF can reach $0.20.

### Limits

| Control | Where | Value |
|---|---|---|
| Separate API key in its own workspace | Anthropic Console | The workspace's monthly spending limit (set in the Console), revocable on its own |
| Daily cap in firmware | `esp32/src/budget.cpp` | $0.50 a day by default (`AI_DAILY_CAP`), kept in flash so a restart does not reset it |
| Pause switch | Discord `/pause`, `/resume` | Stops all model calls at once |
| One call at a time | `esp32/src/claude_api.cpp` | A lock serializes every request, so a bug cannot fan out parallel calls |

When the cap is reached, sorting, drafts and written summaries stop until local midnight and Discord gets one notice; the code-built digest and briefing keep working, and VIP senders still raise an urgent alert.

### Settings of each call

| Job | Thinking | Effort | `max_tokens` | Input bounds |
|---|---|---|---|---|
| Sort | Off | low | 400 | 6 KB of cleaned text |
| Draft | Off | medium | 2,000 | Email text; 3 earlier thread messages (1.2 KB each, 4 KB in all); 4 past emails with the sender (700 bytes each); about-me notes (up to 24 KB) only for known correspondents |
| Digest | Off | low | 1,000 | One line per email |
| Briefing | Off | low | 1,600 | Today's and tomorrow's events, waiting mail, weather |
| Calendar check | Off | medium | 1,500 | 6 KB of text, up to 80 calendar events |
| Calendar check with PDF | Adaptive | medium | 16,000 | The post and its linked PDF |

All board calls use structured outputs (`output_config.format` with a JSON schema), so no answer needs a retry for being malformed, and no call uses tools.

## Phone calls

The PC phones the owner when a Claude Code session needs an answer and they're away (and for the board's home alerts). Telnyx bills each call in parts; these are the real rates from the account's detail records (13 December 2026, 16 calls, 20 billed minutes, $0.92 in all):

| Part | Rate | Per typical call (1 billed minute, 3 things said, 3 replies) |
|---|---|---|
| Carrier: outbound to a Greek mobile | $0.0325 a minute, rounded up to whole minutes | $0.033 |
| Call control (TeXML) | $0.002 a minute | $0.002 |
| Media stream of the owner's side to the PC (for the PC's recognition) | $0.0035 a minute | $0.004 |
| Speech recognition on the line (Deepgram, each reply) | $0.005 a minute of listening | $0.002 |
| Voice (Azure neural voices through Telnyx) | $0.000024 a character | $0.007 |
| Answering-machine detection | $0.002 a call, only when MACHINE_DETECTION is on (off) | $0 |
| **A call** | | **about $0.05** |
| The Greek number | $1.00 a month | |

The carrier minute is most of it, and it is rounded up: a 42-second call costs a full minute. The account is prepaid; the balance after the first 16 calls was $7.12.

The PC re-reads each reply with Azure Speech (recognition, not the voice), sending the stretch of audio around the reply once as Greek and once as English. That is about 30 seconds of audio for a call, 15 minutes for 30 calls: $0.25 at the Standard rate of $1 an hour, or nothing within the free tier's 5 hours.

## Other services

| Service | What it does here | Plan and price | Use per month |
|---|---|---|---|
| Azure AI Speech | Turns the Greek briefing, reminders and alerts into speech (`el-GR` neural voice) on the relay; reads call replies on the PC | Free tier F0: 500,000 characters of neural text-to-speech and 5 hours of recognition a month; Standard: about $15 per million characters and $1 an hour | About 100,000 characters (the alarm on days that need it, up to 3 plays of about 800 characters, plus reminders) and about 15 minutes of recognition |
| Voice Monkey | Plays the audio and the wake-up playlist on the Echo | Free: 200 requests a month. Hobby: $6.99 a month for 15,000 | About 120 to 200 (see below) |
| Telnyx | Phone calls from the PC when a Claude Code session needs an answer, and home alerts | $1 setup, $1 a month for a Greek number, about $0.05 a call (see [Phone calls](#phone-calls)) | About 30 calls |
| Shared hosting (relay) | PHP relay between the board, Discord, Azure and Voice Monkey | Existing plan | No extra cost |
| Cloudflare Tunnel | HTTPS address for the relay | Free | |
| Discord | Alerts, buttons, slash commands | Free | |
| Gmail (IMAP and SMTP) | Mail in, drafts, sending | Free | |
| iCloud (CalDAV) | The calendar | Free with the Apple account | |
| Open-Meteo | Weather in the briefing | Free for non-commercial use | 1 request a day |
| www.ict.ihu.gr | Department posts and exam schedule | Public website | See [resources.md](resources.md#network) |

### Voice Monkey's free limit

Every spoken item is one Voice Monkey request, and so is starting the playlist. A morning with the alarm uses up to 4 (the alarm, two repeats if "I'm up" is not pressed, and the music). Since firmware 0.9.29 the alarm only plays on days that need it, about 20 a month, so mornings use about 80; the reminders 30 minutes before events and the "time to go" reminders before a trip add one each. On a busy month this approaches the free plan's 200 requests. When the limit is reached, the Echo stays silent until the next month; Discord still gets everything. If that happens, the options are pressing "I'm up" sooner (fewer repeats), fewer reminders, or the Hobby plan.

## Cost review

The review followed a fixed order: free wins first (prompt caching, input hygiene, output hygiene, batching), then trade-offs (effort, model choice), with "no change" as an acceptable outcome. Output quality had to stay the same.

### Already in place

- **Code before AI.** Newsletters, bulk mail, Gmail's Promotions and Social categories and muted senders never reach a model.
- **Smallest model that does the job.** Classification uses Haiku at low effort; Sonnet runs only where the output is read by people or changes the calendar.
- **Thinking off by default.** Thinking is on only for timetable PDFs, where testing showed the model missed a real change without it.
- **Bounded inputs.** Mail is fetched as the first 8 KB of the text part with HTML stripped; thread history and past emails are capped per message and in total.
- **Bounded outputs.** Every request has an explicit `max_tokens` sized to its schema.
- **No duplicate work.** Posts are deduplicated by a content hash, the briefing runs at most once a day, alarm repeats reuse the same text, and an empty digest is not written.

### Levers considered and not applied

| Lever | Finding | Decision |
|---|---|---|
| Prompt caching | Calls are minutes to hours apart, beyond the cache lifetime. A cache write costs more than an uncached read, so caching would pay the write premium without later reads. | Not applied: it would raise cost |
| Batch API | Alerts, drafts and calendar proposals are time-sensitive; the digest and briefing are one call each. | Not applied: latency matters more than the discount |
| Lower effort or a smaller model for drafts and calendar checks | Would reduce cost but could change output quality. | Not applied: a quality trade-off |

### Proposal for a future change

- **Collapse weekly classes in the calendar-check context.** The check lists individual occurrences, so a weekly timetable fills the 80-event limit within about five weeks. Sending each recurring class as one line ("every Monday 10:00 to 12:00 until 8 January") would cut input tokens and let the model see the whole term. It changes how the model refers to single occurrences, so it needs an evaluation on past announcements first.
