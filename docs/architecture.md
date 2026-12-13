# Architecture

This document describes how the system is put together: the components, where each one runs, and how data moves between them. The reasoning behind each choice is in [design-decisions.md](design-decisions.md).

## 1. System context

The system has three places where code runs:

| Component | Runs on | Language | Always on |
|---|---|---|---|
| Mail board firmware | ESP32-C6 (512 KB RAM, no PSRAM, about 172 KB free while running; 16 MB flash) | C++ (Arduino core, PlatformIO) | Yes |
| Discord relay | Shared PHP 8.3 hosting behind a Cloudflare Tunnel | PHP | Request-driven plus a 1-minute cron job |
| PC tools | Windows PC | Python | No: only when the PC is on |

```mermaid
flowchart LR
    subgraph Home["Home network"]
        Board["ESP32-C6 mail board<br/>(always on, about 0.5 W)"]
        Phone["iPhone<br/>(presence signal)"]
        Echo["Amazon Echo"]
        PC["Windows PC<br/>(optional)"]
    end

    subgraph Cloud["Internet services"]
        Gmail["Gmail<br/>IMAP IDLE / SMTP"]
        Claude["Claude API<br/>Haiku 5.5 / Sonnet 5.5"]
        ICloud["iCloud Calendar<br/>CalDAV"]
        Dept["Department website<br/>WordPress API"]
        Weather["Open-Meteo"]
    end

    subgraph Hosting["Shared PHP hosting"]
        Relay["Discord relay<br/>send / poll / discord / say"]
    end

    Discord["Discord<br/>(private channel)"]
    Azure["Azure Speech<br/>(neural TTS)"]
    VM["Voice Monkey<br/>(Alexa skill)"]

    Board <-->|"TLS, app password"| Gmail
    Board -->|"TLS, API key"| Claude
    Board <-->|"TLS, app-specific password"| ICloud
    Board -->|"TLS"| Dept
    Board -->|"TLS"| Weather
    Board <-->|"TLS, HMAC-signed requests"| Relay
    Board -.->|"unicast ARP + TCP knock"| Phone
    PC <-->|"USB serial"| Board

    Relay <-->|"REST + signed interactions"| Discord
    Relay -->|"text to MP3"| Azure
    Relay -->|"announce / trigger"| VM
    VM --> Echo
```

Key properties:

- **The board works alone.** With the PC switched off it still sorts mail, writes drafts, checks the calendar, sends Discord alerts and wakes the user up.
- **The board only makes outgoing connections.** It has no web server and no open ports. Settings change over USB only.
- **The relay holds no mail access and no Claude key.** It only holds the Discord bot token, the board's shared secret and the text-to-speech keys.

## 2. Firmware structure

The firmware is split into small modules. Every module whose logic can run without hardware (parsing, decisions, request building) is plain C++ and is compiled and tested on the PC (`esp32/hosttest/`, 920 checks).

```mermaid
flowchart TB
    subgraph Tasks["FreeRTOS tasks"]
        Loop["Arduino loop<br/>mail.cpp: IMAP session"]
        RelayTask["relay task<br/>relay_link.cpp"]
        HomeTask["home task<br/>home.cpp"]
    end

    subgraph Mail["Email"]
        IMAP["imap_parse / body / mime / charsets"]
        Sorter["sorter: prefilter + Haiku"]
        Writer["writer: Sonnet drafts, digest, briefing"]
        SMTP["smtp: send after two presses"]
        Drafts["drafts: replace / expire / tidy rules"]
        Accounts["accounts: email refs, which inbox is due"]
    end

    subgraph Assist["Assistant features"]
        Briefing["briefing: CalDAV + weather + travel"]
        Cal["cal: iCalendar, recurrence, time zone"]
        School["school: calendar-change proposals"]
        News["news: department posts + exams"]
        EchoMod["echo: what to say, and when"]
    end

    subgraph Platform["Platform"]
        ClaudeAPI["claude_api: one call at a time"]
        Budget["budget: daily cap"]
        Vault["vault: eFuse-keyed encryption at rest"]
        Store["store: settings in NVS"]
        OTA["ota: signed updates + rollback"]
        Crash["crash: notes that survive a reset"]
        Health["health: planned restarts"]
        Console["console: USB command line"]
    end

    Loop --> IMAP --> Sorter --> Writer
    Loop --> School
    RelayTask --> Briefing --> Cal
    RelayTask --> News --> School
    RelayTask --> EchoMod
    HomeTask --> EchoMod
    Sorter --> ClaudeAPI
    Writer --> ClaudeAPI
    School --> ClaudeAPI
    ClaudeAPI --> Budget
    Store --> Vault
```

If the Wi-Fi is down, the board starts the connection again every minute and restarts after 15 minutes without it, so a power cut that takes the router down longer than the board can't leave it stuck. Memory is the main constraint on this chip. Over many hours of TLS connections and large replies the heap fragments, until a calendar reply no longer fits in one free block. When that happens the work is put back rather than dropped, the waiting calendar checks are sealed into flash, and `health.cpp` restarts the board at the next quiet moment (no firmware on probation, no mail being drafted or sent, no Discord messages queued, no wake-up in progress, nothing within 90 minutes before or 75 minutes after the wake-up time, no model call running). The board also restarts once a night after a day of uptime, and `esp status` reports the largest free block. When reading the department site runs out of memory, the site is left alone for 6, then 12, then 24 hours; that back-off is kept in RTC memory across the restart, so the board can't fall into a read, run out, restart loop. The last sign of the owner's phone is kept there too, so a restart doesn't make the board think they're away. A read asked for by hand (`esp news poll`) ignores the back-off. Replies that are known to be large, such as the 35 KB exam list, set aside their buffer in one piece before the TLS connection opens, since the handshake splits up the largest free block. Measured RAM, stack and flash figures are in [resources.md](resources.md).

The wake-up time comes from travel.cpp: for each timed event that day, the time to get ready plus the trip (a walk in town, or the walk to the bus station, the last intercity bus that arrives in time and the last leg for another town), never later than the usual time. The alarm only rings on a day that needs it (travel::needsAlarm: a "Wake up" event, or something timed that needs you up by 12:00; a calendar that couldn't be read counts as needing it); otherwise the briefing goes to Discord quietly. At the wake-up time the board first looks for the phone afresh. If the phone still isn't seen, the briefing goes to Discord and the alarm waits: it plays as soon as the phone is seen, for up to an hour.

Each TLS connection costs about 40 KB of RAM, so the design keeps at most two open at once (Gmail plus one of Claude or the relay), `claude_api` serializes all model calls behind one lock, and one email is processed at a time.

## 3. Email pipeline

```mermaid
flowchart TD
    A["Gmail pushes EXISTS<br/>(IMAP IDLE, renewed every 10 min)"] --> B["Fetch headers + first 8 KB of text<br/>BODY.PEEK: mail stays unread"]
    B --> C{"Code prefilter<br/>(no AI)"}
    C -->|"List-Id, Precedence: bulk,<br/>Promotions / Social tab,<br/>muted sender"| D["Counted in the next digest"]
    C -->|"VIP sender"| E["Urgent"]
    C -->|"everything else"| F["Haiku 5.5<br/>effort low, JSON schema, 400 tokens max"]
    F --> G{"Category"}
    G -->|"urgent"| E
    G -->|"needs reply"| R["Discord card: Draft reply<br/>(no AI until pressed)"]
    R -->|"Draft reply, optional context"| H["Sonnet 5.5 writes a draft<br/>saved to Gmail Drafts via IMAP APPEND"]
    G -->|"FYI / noise"| D
    E --> I["Discord alert (pings)<br/>Echo reads it when home, 10:00-22:10"]
    H --> J["Discord card: Send / Redo / Mute"]
    J -->|"Send, then Yes, send"| K["SMTP send of that exact draft<br/>after checking it is unchanged"]
    G -->|"has a date in it"| L["Calendar check (section 5)"]
    F -->|"job or paid-work offer"| M["Green Discord card at once:<br/>Job or work offer"]
    F -->|"debt, loan, guarantee<br/>or legal claim"| N["Red Discord card at once,<br/>never read on the Echo"]
```

Haiku also flags job and paid-work offers: a recruiter, an internship, a paid collaboration, or news on an application. These are posted at once whatever their category, because the owner is looking for work. Cold emails from outreach tools carry an unsubscribe link, so a `List-Unsubscribe` header alone no longer skips the AI; mailing lists and `Precedence: bulk` still do.

Haiku also flags emails about a debt, loan, guarantee, collection, court case or legal notice that may concern the owner, including someone else's debt being linked to them. These get a red card at once with a warning not to reply, pay or sign before checking, and are never read aloud on the Echo, since others in the house may hear.

Design points:

- **Push, not polling.** No new mail means no network traffic beyond the IDLE keep-alive and no AI cost.
- **More than one account, one connection.** Up to two more Gmail accounts are checked every five minutes. The main session leaves IDLE and logs out, the due account gets a short session (new mail, then the Discord presses waiting on it), and the main session logs back in and catches up from its saved UID. Only one IMAP connection is ever open, so RAM use is the same as with one account (D3a). Each email is known by one number, its ref: the UID for the main account and `account × 10⁹ + UID` for the others, so Discord buttons, drafts and the PC commands need no account field, and every button posted before this feature still works.
- **Catch-up after outages.** The last handled UID is kept in flash. After a reboot or Wi-Fi drop the board fetches only newer mail; a UIDVALIDITY change is detected and handled.
- **Drafts are never sent automatically.** Sending requires two presses on Discord, only sends a draft the board wrote, only to the address it answers, and only if the draft in Gmail is byte-for-byte the one it saved.
- **Placeholders block sending.** When Sonnet lacks a fact it writes a placeholder such as `[day and time]`; a draft with placeholders gets no Send button.

## 4. Discord relay and button presses

The hosting cannot run a long-lived process, so the relay is three PHP endpoints and a cron job. Presses travel back to the board through a long-poll.

```mermaid
sequenceDiagram
    autonumber
    participant B as Mail board
    participant R as PHP relay
    participant D as Discord
    participant U as User

    B->>R: POST send.php (HMAC-SHA256 over ts, nonce, endpoint, body)
    R->>R: Verify HMAC, timestamp window, nonce not reused
    R->>D: Create message with buttons (REST)
    U->>D: Press "Apply"
    D->>R: POST discord.php (Ed25519-signed interaction)
    R->>R: Verify Discord signature and user ID
    R-->>D: Acknowledge within 3 s
    B->>R: POST poll.php (held open up to 25 s)
    R-->>B: Queued press, with Discord's original signature and body
    B->>B: Verify Ed25519 signature itself, user ID, bot ID,<br/>age under 15 min, not seen before
    B->>R: Edit the card with the result
```

The board re-verifies Discord's signature itself. A compromised hosting account can therefore read and delay messages, but it cannot forge a press: the board would reject it and post a warning. The cron job doubles as a watchdog that posts "board offline" if the board has not checked in for 10 minutes.

## 5. Calendar changes from university email and the department website

```mermaid
flowchart TD
    S1["Email from an @ihu.gr address"] --> Q
    S2["New or edited post on the department site<br/>(polled every 30 min, deduplicated by content hash)"] --> Q
    S3["Any email Haiku flagged as holding a date"] --> Q2
    S4["Exam timetable page<br/>(every 6 h, user's subjects only)"] --> P
    Q["Read the next 120 days of the 'school' calendar<br/>(CalDAV)"] --> M["Sonnet 5.5, effort medium<br/>JSON schema: move / cancel / add / weekly"]
    Q2["Read the personal calendars"] --> M
    M -->|"timetable post with a PDF"| M2["Same call with the PDF attached<br/>and adaptive thinking"]
    M --> P["Discord card: proposed change<br/>Apply / Skip"]
    M2 --> P
    P -->|"Apply"| W["Write to iCloud over CalDAV<br/>(event tagged X-MAIL-BOARD)"]
    W --> U["Undo restores the previous event"]
```

Nothing changes in the calendar until the user presses Apply. When one announcement brings several changes (a cancelled lecture and its make-up, for example), they are kept as separate records, so each can be undone, but shown as a single card: Apply makes all of them in order, Skip skips all of them, and Undo reverses them last-first. If one fails part-way, the card says how many were applied and offers to retry the rest or undo the applied ones. A change to a single date of a weekly class becomes an exception for that date; a permanent change splits the series so past weeks keep their history.

## 6. Morning wake-up on the Echo

```mermaid
sequenceDiagram
    autonumber
    participant B as Mail board
    participant C as Claude (Sonnet)
    participant R as Relay (say.php)
    participant A as Azure Speech
    participant V as Voice Monkey
    participant E as Echo

    Note over B: Wake time from the calendar:<br/>a "Wake up" event, or 60 min before the first event,<br/>never before 06:30
    B->>B: Home check (phone seen on Wi-Fi in last 20 min)
    B->>C: Briefing request (today, tomorrow, mail, weather)
    C-->>B: Written lines + spoken version with numbers as words
    B->>R: say {alarm: true, first: true, parts: [Greek, English]}
    R->>A: One SSML request, a male neural voice per language
    A-->>R: MP3 audio
    R->>R: Prepend the 30 s alarm MP3 to the speech MP3
    R->>V: announce (audio URL, valid for 3 hours)
    V->>E: Play alarm, then briefing
    R-->>B: ok, seconds, music_after
    B->>B: Wait music_after seconds
    B->>R: say {music: true}
    R->>V: trigger (routine)
    V->>E: Alexa Routine: shuffle the morning playlist
    Note over B: Without music configured, the alarm repeats<br/>after 5 and 10 min until "I'm up" on Discord
```

## 7. Home presence

The Echo should never talk to an empty flat, so every announcement is gated on whether the user's phone is on the home Wi-Fi.

```mermaid
stateDiagram-v2
    [*] --> Unknown: boot
    Unknown --> Home: phone answers
    Unknown --> Away: no answer for 5 min
    Home --> Home: answer within 20 min
    Home --> Away: 20 min without a sign
    Away --> Home: phone answers
```

Each minute the board checks the phone's last known address:

1. A **unicast ARP request** sent directly to the phone's MAC address. A sleeping iPhone ignores broadcast ARP, but the access point buffers frames addressed to it and the phone answers those.
2. A standard broadcast ARP request.
3. A TCP connection attempt to the iPhone's sync port (62078), which wakes the radio; either a reply or a refusal produces an ARP entry.

If the phone is not at its last address, the board sweeps the /24 network at most every 10 minutes. The 20-minute away threshold absorbs the periods when an idle iPhone drops off Wi-Fi.

### Wi-Fi watch

A device that joins the network broadcasts a DHCP request with its MAC address and, usually, its name. The board listens on UDP port 67 (`esp32/src/guard.h`) and so hears every join without asking the router.

```mermaid
flowchart TD
    J["DHCP request heard"] --> W{"Watched?"}
    W -->|"yes"| WA["Red alert unless it is still here<br/>or was alerted in the last 30 min"]
    W -->|"no"| U{"Known?"}
    U -->|"yes"| I["Nothing"]
    U -->|"no"| UA["Orange alert: Watch this device / It's known<br/>(again on each join, at most every 30 min)"]
```

- Known devices are the owner's phone and, during the first 24 hours, every device that answers a broadcast ARP sweep of the network (every two hours): the ones that stay connected. The board then posts that list. A device that joins is never learned silently, so a visitor on the first day is still reported, and a sweep never marks a device the user was already alerted about as known.
- Watched devices (from a button, or `WATCH_WIFI_MACS` in `.env`) are checked every minute with a unicast ARP request at their last address and swept for every 10 minutes when absent. Twenty minutes without a sign sends a "has left" message.
- A watched device's arrival also phones the owner, but only from the PC. The board leaves the alert at the relay (`call.php`), which places no calls and holds no telephony key. The PC's call server, while it runs, collects alerts every 15 seconds (`pc.php`, signed with the shared secret) and places a short call that says the alert twice. When the PC is off, Discord says there was no call under the alert.
- Known and watched addresses are kept in flash (64 and 8 at most). Nothing is announced on the Echo, so a visitor does not hear the alert.

## 8. Firmware updates

```mermaid
flowchart LR
    Dev["PC: manage.py esp release"] -->|"build, SHA-256,<br/>Ed25519 sign manifest"| Up["Upload image, then manifest.json<br/>to the relay over SFTP"]
    Up --> Board["Board checks 3 min after boot,<br/>every 6 h, or on /update"]
    Board --> V{"Manifest signed by the<br/>built-in public key?<br/>Version newer?<br/>Size and hash match?"}
    V -->|"no"| X["Refuse"]
    V -->|"yes"| F["Flash to the other OTA slot"]
    F --> P{"Gmail and Discord both work<br/>within 10 minutes?"}
    P -->|"yes"| K["Mark valid"]
    P -->|"no, or crash"| RB["Roll back, mark the version bad,<br/>post 'Update rolled back'"]
```

The private signing key never leaves the developer's PC. A compromised hosting account cannot push firmware: a forged manifest signed with another key was rejected during testing, and so was a deliberately broken build, which rolled back on its own.

## 9. The PC side

The PC is optional and adds features that need a full computer:

- **call-me** (`server.py`, `hook.py`, `speech.py`, `providers.py`, `local_stt.py`): when a Claude Code session finishes a turn and the user is away from the keyboard, it phones the user, reads the question, and wakes the session with the spoken answer. See [call-me.md](call-me.md).
- **Board management** (`manage.py`, `esp_link.py`, `relay_link.py`, `release.py`): provisioning the board over USB, uploading the relay over SFTP, signing and publishing firmware, and diagnostics.
- **Profile builder** (`profile_build.py`): a one-off Sonnet call that writes the user's "about me" notes from their sent mail, for the user to review before uploading to the board.
- **Timetable** (`timetable.py`): writes the semester timetable from a JSON file into the iCloud calendar.

The PC never receives mailbox credentials. During a phone call it asks the board over USB for summaries or drafts, and the board does the mailbox work.
