# Smart Assistant

A personal assistant that runs around the clock on a low-power microcontroller. It reads incoming email as it arrives, sorts it with Claude Haiku, drafts replies with Claude Sonnet, keeps a university timetable in sync with official announcements, and wakes its owner up with a spoken briefing on an Amazon Echo. Every action with a side effect waits for a one-tap approval on Discord.

The PC is optional. When it is on, a second component phones the user when a Claude Code session needs an answer and they are away from the keyboard.

| | |
|---|---|
| Hardware | ESP32-C6, 512 KB RAM and no PSRAM (about 172 KB free while running), 16 MB flash, about 0.5 W |
| Firmware | C++17 on the Arduino core, PlatformIO, about 10,000 lines |
| Relay | PHP 8.3 on shared hosting, behind a Cloudflare Tunnel |
| PC tools | Python 3 (FastAPI, Telnyx / Twilio, faster-whisper) |
| AI | Claude Haiku 5.5 for classification, Claude Sonnet 5.5 for writing and extraction |
| Tests | 852 host-side firmware checks, plus simulated end-to-end suites for the relay, the USB link and telephony |

## What it does

**Email triage**
- Receives mail by IMAP IDLE push, with no polling and no cost while the inbox is quiet.
- Handles up to three Gmail accounts: the main one by push, the others checked every five minutes over the same single connection, with sorting, alerts, drafts and Send working the same in each.
- Filters newsletters, bulk mail and promotions in code, and classifies the rest with Haiku as urgent, needs reply, FYI or noise.
- Writes a reply draft with Sonnet only when the owner presses Draft reply on Discord, with optional context typed in a box, in the sender's language (Greek or English), using the conversation history and the owner's writing style, and saves it to Gmail Drafts.
- Sends a draft only after two presses on Discord, and only if the draft in Gmail is unchanged.
- Posts a digest at 09:00 and 18:00.

**Calendar and university**
- Reads the iCloud calendar over CalDAV and builds a morning briefing timed to the day's first event.
- Times the wake-up by how the owner gets there: the time to get ready, a walk in town, or for another city the walk to the bus station, the intercity timetable (weekday, Saturday, Sunday), the ride and the last leg. It picks the last bus that still arrives on time, says so when even the first bus of the day is late, and gives the plan in the briefing, in an evening note the night before and in a "time to go" reminder on Discord and the Echo when the owner is home (at any hour, like the alarm; none when they are away). The profile lives in a file kept out of git (format: travel.example.json).
- Watches university email, the department website (including timetable PDFs) and the exam schedule, then proposes calendar changes on Discord with Apply, Skip and Undo.
- Proposes meetings as well as classes: office hours, a supervisor, the secretariat, with relative days ("την ερχόμενη Τρίτη") and short hours ("12-2") read correctly.
- When an email gives an event's day but no hours and links the event's page, a second Sonnet call opens the page (Anthropic's web fetch) and reads the hours, quoting the line on the Discord card.
- Spots appointments and bookings in ordinary email and offers to add them.

**Voice**
- Detects whether the owner is home by finding their phone on the Wi-Fi.
- When they are home, between 10:00 and 22:10, the Echo reads urgent emails, new calendar proposals and reminders before events, in Greek or English with neural voices. The wake-up alarm and the "time to go" reminder before a trip play at any hour; nothing plays when they are away.
- Wake-up sequence: a 30-second alarm, the spoken briefing, then a music playlist on shuffle. Only on days that need it: something timed that needs the owner up before 12:00, or a "Wake up" event. An empty day (or only all-day entries and afternoon plans) gets the briefing quietly on Discord, with no alarm and no ping. If the calendar can't be read, the alarm rings anyway.

**Home security**
- Wi-Fi watch: alerts on Discord when a device it doesn't know joins the home Wi-Fi, with its name and whether it looks like a Samsung Galaxy. One press marks a device as known or watches it; a watched device alerts every time it arrives, and the PC phones the owner if it is on, and it alerts again when it leaves. Nothing is said on the Echo.

**Phone calls** (on the PC, through a Greek Telnyx number)
- When a Claude Code session is waiting for the owner (its last message asks them something) and they have been away from the PC for 10 minutes, it phones them, reads the question in a British voice tuned for phone audio, and passes the spoken answer back to the session after a read-back and a "yes". Permission prompts and multiple-choice questions work the same way.
- Understands replies in English and Greek: the provider's recognition (Deepgram) plus Azure Speech re-reading each unclear reply in both languages and keeping the better reading (much better at Greek on phone audio), with a local Whisper model on the PC as the fallback.
- Phones about home alerts from the board too; if the call server isn't running, a small watcher started at logon opens it when the board has something to say.
- Runs only when needed: the call server and its tunnel start when a call is actually due (the wait before calling happens without them) and stop themselves after 15 minutes with nothing to do.
- Quiet hours (23:00-08:00 here): no calls, except that the morning part ends early once the owner is up (a message to Claude from any device, or use of the PC, since 04:00). Home alerts from the Wi-Fi watch still phone at any hour.
- An unanswered call, or one where no reply was heard after two tries, is posted on Discord with what was waiting and in which project, and is tried once more ten minutes later. Optional voicemail detection on the PC (the beep or the network's greeting) hangs up on voicemail at once.

**Operations**
- Signed over-the-air firmware updates with automatic rollback.
- Secrets encrypted at rest with a key held in the chip's eFuse.
- Crash reports that identify what the board was doing, posted to Discord after a reset.
- A watchdog that reports when the board goes offline.

## Architecture

```mermaid
flowchart LR
    subgraph Home["Home network"]
        Board["ESP32-C6<br/>mail board"]
        Phone["iPhone"]
        Echo["Echo"]
        PC["PC (optional)"]
    end
    Gmail["Gmail"]
    Claude["Claude API"]
    ICloud["iCloud CalDAV"]
    Dept["Department site"]
    Relay["PHP relay"]
    Discord["Discord"]
    Azure["Azure Speech"]
    VM["Voice Monkey"]

    Board <-->|IMAP IDLE, SMTP| Gmail
    Board -->|Haiku / Sonnet| Claude
    Board <-->|CalDAV| ICloud
    Board -->|WordPress API| Dept
    Board <-->|HMAC-signed HTTPS| Relay
    Board -.->|unicast ARP| Phone
    PC <-->|USB| Board
    Relay <--> Discord
    Relay --> Azure
    Relay --> VM --> Echo
```

The board does all the work that needs credentials. The relay exists because the only always-on server available was shared PHP hosting with no long-running processes. It holds no mail access and no Claude key, and the board re-verifies every Discord interaction itself, so a compromised relay cannot act on the user's behalf.

Detailed diagrams of the email pipeline, the Discord press flow, calendar proposals, the wake-up sequence, presence detection and the update process are in [docs/architecture.md](docs/architecture.md).

## Design highlights

Each of these is explained, with the alternatives considered, in [docs/design-decisions.md](docs/design-decisions.md).

- **A microcontroller instead of an always-on PC.** It costs about one euro of electricity a year, has no open ports and no general-purpose OS, and its limited memory forces bounded inputs and one request at a time.
- **Two models, each sized to its job.** Haiku at low effort sorts mail into a fixed JSON schema; Sonnet runs only where people read the output or the calendar changes. A code prefilter keeps most mail away from both.
- **Email is untrusted input.** Prompts mark email and web content as data. The models have no tools, and every effect requires a press that the board verifies cryptographically.
- **Human approval by design.** Drafts are never sent automatically and calendar changes are proposals with Undo. The model advises; the user decides.
- **Defense against a compromised relay.** Board requests are HMAC-signed with replay protection. Discord interactions are verified on the board with Ed25519. Firmware updates are signed with a key that never leaves the developer's PC.
- **Testable firmware.** Parsing, recurrence rules, time zones, request building and decision logic are plain C++ compiled and tested on the PC, so the board needs only integration testing.
- **Practical presence detection.** A sleeping iPhone ignores broadcast ARP, so the board sends ARP requests straight to the phone's MAC address, which the access point holds until the phone wakes.

## Cost and resource use

| | Measured or estimated | Details |
|---|---|---|
| Claude API | About $1.55 a month ($0.05 a day); capped at $0.50 a day in firmware | [docs/cost.md](docs/cost.md) |
| Phone calls (Telnyx) | About $2.50 a month: $1 for the number, about $0.05 a call (measured) | [docs/cost.md](docs/cost.md#phone-calls) |
| Other services | About $0.25: Azure Speech recognition of call replies; Azure voice, Voice Monkey, Discord, Cloudflare, iCloud and Gmail on free plans; the relay on existing hosting | [docs/cost.md](docs/cost.md#other-services) |
| Total | About $4.30 a month (estimate) | [docs/cost.md](docs/cost.md#summary) |
| Electricity | 0.4 to 0.5 W, €0.65 to €0.80 a year (estimate) | [docs/resources.md](docs/resources.md#power) |
| RAM | 512 KB; 171 to 173 KB free when idle, largest block 112 to 131 KB | [docs/resources.md](docs/resources.md#ram) |
| Flash | Firmware 1.92 MB of a 6.25 MB slot (31%), two slots for safe updates, 3.4 MB of files | [docs/resources.md](docs/resources.md#flash-16-mb) |
| Network | About 9 MB a day (estimate) | [docs/resources.md](docs/resources.md#network) |

Every model call was measured with the API's token counter on the exact requests the firmware builds; the cost of each one, typical and at its limits, is in [docs/cost.md](docs/cost.md). A token-cost review covered prompt caching, batching, input and output bounds and model choice, and found no change that would lower cost without lowering quality.

## Security

The threat model, trust boundaries and known limitations are in [docs/security.md](docs/security.md). In summary:

- Only the board holds mailbox credentials. The relay holds only messaging and speech keys.
- The board's secrets are sealed with XSalsa20-Poly1305 under a key derived from an eFuse that software cannot read.
- Every credential is separate and can be revoked independently.
- No secrets are committed. All configuration comes from a local `.env` file, documented in `.env.example`.

## Repository layout

```
esp32/                   Board firmware (PlatformIO)
  src/                   Firmware modules (see docs/architecture.md, section 2)
  hosttest/              Host-side unit tests for the portable modules
  tools/                 Test runner and generators for certificates and charset tables
relay/                   PHP relay for Discord, speech and firmware hosting
  app/                   Relay logic, kept outside the web root
  public/                The six public endpoints (add your own alarm.mp3 here for the wake-up sound)
requirements.txt         Python dependencies for the PC tools
manage.py                Command-line entry point for the board, the relay and call-me
esp_link.py              USB provisioning and diagnostics for the board
relay_link.py            Builds the relay configuration and uploads it over SFTP
release.py               Signs and publishes firmware updates
server.py, hook.py       call-me: phone calls for Claude Code sessions
speech.py, providers.py  call-me: speech handling and telephony providers
local_stt.py             call-me: local Whisper fallback for speech recognition
voicemail.py             call-me: tells a voicemail from the owner (greeting or beep)
callme_watch.py          call-me: starts the call server when the board phones and it isn't running
profile_build.py         One-off generation of the owner's writing profile
timetable.py             Imports the semester timetable into the calendar (format: timetable.example.json)
travel.example.json      How the owner gets places; copied to travel.json (kept out of git), sent by `manage.py esp travel`
tests/                   Simulated end-to-end tests (no real calls or messages)
docs/                    Architecture, design decisions, cost, resource use, security, development log
```

## Building and testing

Requirements: Python 3.11 or later, an ESP32-C6 board for the firmware, and the accounts listed in `.env.example` for the features you enable. The relay upload uses the system `sftp` client with an SSH key.

```powershell
python -m venv .venv
.venv\Scripts\pip install -r requirements.txt
copy .env.example .env      # then fill in your own values
```

Run the tests (no hardware, network services or phone calls needed):

```powershell
.venv\Scripts\python esp32\tools\run_host_tests.py
.venv\Scripts\python tests\sim_relay_test.py
.venv\Scripts\python tests\sim_esp_link_test.py
.venv\Scripts\python tests\sim_test.py
.venv\Scripts\python tests\sim_telnyx_test.py
.venv\Scripts\python tests\speech_test.py
.venv\Scripts\python tests\voicemail_test.py
.venv\Scripts\python tests\sim_watch_test.py
```

Build the firmware:

```powershell
.venv\Scripts\python -m platformio run -d esp32 -e esp32c6
```

Provision and operate the board (it must be connected over USB for the first two):

```powershell
.venv\Scripts\python manage.py esp provision
.venv\Scripts\python manage.py esp status
.venv\Scripts\python manage.py relay upload
.venv\Scripts\python manage.py esp release
```

Relay setup, including the Discord application and the Cloudflare Tunnel, is described in [relay/README.md](relay/README.md). The call-me component is described in [docs/call-me.md](docs/call-me.md).

## Documentation

| Document | Contents |
|---|---|
| [docs/architecture.md](docs/architecture.md) | Components, data flows and sequence diagrams |
| [docs/design-decisions.md](docs/design-decisions.md) | Each design decision with its reasoning and rejected alternatives |
| [docs/security.md](docs/security.md) | Assets, trust boundaries, threats and known limitations |
| [docs/cost.md](docs/cost.md) | Price list: every service and model call, measured per call and per month, and the cost review |
| [docs/resources.md](docs/resources.md) | RAM, task stacks, flash partitions, stored files, network data, power and outside quotas |
| [docs/call-me.md](docs/call-me.md) | The PC phone-call component for Claude Code |
| [relay/README.md](relay/README.md) | Relay setup and the board-relay protocol |
| [docs/development-log.md](docs/development-log.md) | The chronological build log |

## Status

The email, calendar, Discord, Echo and update features are in daily use. Outbound phone calls went live on a Greek number in December 2026. Meeting proposals, hours read from event pages and travel-aware wake-ups were added in December 2026 (firmware 0.9.24 to 0.9.26).

## Author

Built by **Giannis Intzirtzis**, a computer engineering student at the International Hellenic University, open to internships and jobs in software, AI, hardware and cybersecurity.

- Portfolio: [intzirtzis.com](https://intzirtzis.com)
- LinkedIn: [giannis-intzirtzis](https://www.linkedin.com/in/giannis-intzirtzis/)
- Contact: [intzirtzis.com/#contact](https://intzirtzis.com/#contact)

## Licence

© 2026 Giannis Intzirtzis. All rights reserved. The code is published so it can be read and reviewed; copying or reusing it, in whole or in part, needs written permission. See [LICENSE](LICENSE).
