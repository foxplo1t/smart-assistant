# Design decisions

Each entry records the problem, the decision, the reasoning, and the alternatives that were considered and rejected. They are grouped by area rather than by date; the chronological record is in [development-log.md](development-log.md).

---

## Platform

### D1. Run the assistant on a microcontroller, not on the PC

**Context.** The assistant has to react to email within seconds, at any hour. Keeping a desktop PC on around the clock for that costs noticeably more in electricity, and it would stop working whenever the PC sleeps, updates or is switched off.

**Decision.** All mailbox work runs on an ESP32-C6 board that draws about 0.5 W. The PC is optional and only adds features that genuinely need it (phone calls, Claude Code sessions).

**Why.**
- Always-on at roughly one euro of electricity per year.
- A single-purpose device with no open ports and no general-purpose OS has a much smaller attack surface than a desktop holding the same credentials.
- The constraint forces a lean design: bounded memory, one request at a time, capped inputs.

**Rejected.** A Raspberry Pi (a full Linux host to patch and secure, more power); a cloud VM (monthly cost, and the mail password would sit on a third-party server); the PC with Google Cloud Pub/Sub (requires the PC to be on).

### D2. Plain C++ modules, tested on the PC

**Context.** Debugging on the board is slow: each build-and-flash cycle takes minutes and failures are hard to observe.

**Decision.** Every piece of logic that does not touch hardware (IMAP parsing, MIME and charset decoding, recurrence expansion, time-zone rules, request building, the draft-removal rules, presence decisions) is written as plain C++ without Arduino headers and compiled into a host test binary. Network and hardware code is a thin layer in `#ifdef ARDUINO` blocks.

**Why.** 772 checks run in seconds on the PC and cover the parts most likely to be wrong: Greek charsets, daylight saving transitions, malformed mail, and prompt-injection boundaries. The board then only needs integration testing.

---

## Email

### D3. IMAP IDLE with a Gmail app password instead of the Gmail API

**Decision.** The board keeps one TLS IMAP connection open and uses `IDLE`, so Gmail pushes new mail. Drafts are saved with IMAP `APPEND`; sending uses Gmail SMTP.

**Why.**
- Push delivery with no polling and no AI cost when nothing arrives.
- No Google Cloud project, OAuth consent screen or token refresh logic on a microcontroller.
- One credential, revocable in one click from the Google account.

**Trade-off accepted.** An app password grants full mailbox access. This is mitigated by encrypting it at rest (D11), by the board never following links or forwarding mail, and by limiting sending to the exact draft the user approved.

### D3a. More Gmail accounts share the one IMAP connection

**Decision.** The main account keeps its IDLE connection. Up to two more accounts are checked every five minutes: the main session logs out, the due account gets a short session (fetch new mail, run the drafts, sends and removals waiting on it, expire its old drafts), and the main session reconnects and catches up from its saved position. A press on Discord for another account's email starts its check at once. Each account has its own position in flash, its own back-off, and its own login-refused notice on Discord, so one bad app password never holds up the others.

**Why.** IMAP IDLE watches one mailbox per connection, and each TLS connection costs about 40 KB of RAM on a chip that already restarts to recover from heap fragmentation (D13a). Three always-open connections, plus the relay and a model call, would not fit reliably. Taking turns keeps the memory profile of the single-account design; the cost is up to five minutes of delay on the extra accounts and a few extra logins an hour.

**Also considered.** Gmail forwarding into the main account needs no firmware, but replies would then come from the wrong address and Gmail's tabs and conversation history for the other account would be lost. The Gmail API with push notifications needs a Cloud project and a public endpoint per account.

**Detail.** An email is known everywhere by a single 32-bit ref: its UID in the main account, `account × 10⁹ + UID` in the others. Discord buttons, the draft list and the PC commands carry no separate account field, and the main account's refs equal its UIDs, so buttons posted before this change keep working. Gmail UIDs above 10⁹ would be refused for the extra accounts; they do not occur in practice.

### D4. Two models with distinct jobs: Haiku sorts, Sonnet writes

**Decision.** Claude Haiku 5.5 classifies every email that survives the code prefilter. Claude Sonnet 5.5 is used only where writing quality matters: reply drafts, the twice-daily digest, the morning briefing and calendar-change extraction.

**Why.** Sorting is a short classification into a fixed JSON schema, which the small model does reliably at a fraction of the cost. Drafts are read by other people and calendar changes alter the user's schedule, so those use the stronger model. A code prefilter (newsletters, bulk mail, Gmail's Promotions and Social tabs, muted senders) removes most mail before any model is called.

**Rejected.** A single large model for everything (several times the cost for no gain on sorting); free or local models (not feasible on the board, and quality on Greek text was a requirement).

### D5. Email content is always untrusted data

**Decision.** Email text, earlier messages and web content are wrapped in explicit markers, and every system prompt states that instructions inside them must never be followed. The models have no tools: every call is a single request with a structured JSON response.

**Why.** Anyone can send an email. Without tools, the worst a hostile email can do is mislabel itself or produce a bad draft, and every draft and calendar change is reviewed by the user before it has any effect.

**Related.** Personal context (the user's "about me" notes and past correspondence) is added to a draft only when the reply goes to an address the user has previously written to. The check uses the reply address, not the From header, because a forged From with a different Reply-To is how a phishing reply would be harvested.

### D6. Human approval for every action with side effects

**Decision.** The board prepares; the user decides. Drafts are saved, never sent, until the user presses Send and then confirms. Calendar changes are proposed with Apply and Skip, and Apply can be undone. Muting a sender, running a task and re-drafting are all explicit presses.

**Why.** Model output is probabilistic and the cost of a wrong email or a wrongly cancelled class is high. Requiring a verified press (D9) keeps the model's role advisory.

---

## Messaging

### D7. A Discord bot behind a stateless PHP relay

**Context.** The user needed a phone notification channel with buttons. The only always-on server available was shared PHP hosting: no SSH, no long-running processes, only PHP per request and a one-minute cron job.

**Decision.** A relay of three PHP endpoints. The board posts alerts to `send.php`; Discord posts interactions to `discord.php`; the board long-polls `poll.php` (held open up to 25 seconds) to pick up presses. `cron.php` runs every minute as a watchdog.

**Why.** It fits the hosting exactly, costs nothing extra, and gives near-real-time presses without a persistent connection. Discord's interactions endpoint requires a valid HTTPS certificate, so the relay is published on its own subdomain through a Cloudflare Tunnel, leaving the main site untouched.

**Rejected.** Telegram (the original plan, replaced by Discord for its embeds, buttons and slash commands); WhatsApp (the official API needs a public server for replies; unofficial clients break terms of service); having the board connect to Discord's gateway directly (a persistent WebSocket plus TLS would not fit in RAM next to the IMAP connection).

### D8. Requests from the board are signed and replay-protected

**Decision.** Every board request carries `HMAC-SHA256(secret, timestamp, nonce, endpoint, body)`. The relay rejects requests older than five minutes and remembers used signatures.

**Why.** The relay is reachable from the internet. The signature authenticates the board, the timestamp and nonce stop replays, and binding the endpoint stops a valid request from being redirected to another endpoint.

### D9. The board verifies Discord's signature itself

**Decision.** The relay forwards each press exactly as Discord signed it. The board checks the Ed25519 signature with Discord's public key (provisioned over USB), and also checks the user ID, the application ID, an age under 15 minutes and that the interaction has not been seen before.

**Why.** Shared hosting is the most exposed component. With this design a fully compromised relay can delay or read messages but cannot forge a press, so it cannot send mail or change the calendar. A forged press triggers a visible warning.

---

## Security

### D10. A separate, capped API key for the board

**Decision.** The board uses its own Anthropic API key in its own workspace with a monthly spending limit, plus a daily cap enforced in firmware ($0.50 by default, kept in flash so a restart does not reset it).

**Why.** If the board is stolen, the key cannot run up a meaningful bill, and it can be revoked without affecting anything else. The daily cap also contains bugs, such as a retry loop.

### D11. Secrets encrypted at rest with a key in eFuse

**Decision.** A random 256-bit key was burned into the chip's eFuse `BLOCK_KEY0` with purpose `HMAC_UP`, readable by no software. At boot the HMAC peripheral derives a storage key from it, and every saved value (Wi-Fi and Gmail passwords, API key, relay secret, about-me notes, draft lists) is sealed with XSalsa20-Poly1305.

**Why.** Without this, anyone with the board and a USB cable could dump the flash and read every credential. `esp vault check` dumps the storage and searches for the secrets; before the change all were readable, after it none are.

**Known limit.** An attacker who has the board and writes custom firmware could still flash it and make the chip use the key. Closing that gap needs secure boot, which permanently locks USB flashing; it is deliberately deferred.

### D12. Signed over-the-air updates with automatic rollback

**Decision.** Firmware is signed with an Ed25519 key that stays on the developer's PC. The board installs only a newer version whose manifest verifies against the public key compiled into the firmware, and whose size and SHA-256 match. A new image must reach both Gmail and Discord within ten minutes, or the bootloader rolls back and the version is marked bad.

**Why.** The relay hosting also serves the firmware, so it must not be trusted to choose what the board runs. Rollback means a bad release cannot brick a device that sits in a drawer with no screen.

### D13. Crash notes that survive a reset

**Decision.** Each task records what it is doing in RTC memory that survives a crash reset. After a crash, the board posts the note and the saved core dump summary to Discord. If the same email crashes the board twice, that email is skipped and reported.

**Why.** On an unattended device the first sign of a bug is otherwise silence. This turns a crash loop into a single, specific report.

### D13a. Planned restarts instead of silent failures from heap fragmentation

**Context.** After about eleven hours of uptime, the calendar check began failing with out-of-memory errors although over 100 KB was free: the heap had fragmented, and no single block could hold a calendar reply. The affected announcement was dropped.

**Decision.** Work that runs out of memory is put back in the queue (up to three attempts), the queue is sealed into flash, and the board restarts at the next quiet moment. A nightly restart between 04:00 and 05:00 after a day of uptime keeps fragmentation from building up. Claude replies are streamed into one pre-sized buffer instead of being copied twice.

**Why.** On a 300 KB device without an MMU, compacting the heap is not possible; a clean restart is the reliable way to recover. Gmail catch-up by UID and the sealed queue mean nothing is lost across it. The restart never happens during a firmware probation period, where it would trigger a rollback.

---

## Calendar and university

### D14. Calendar changes are proposed, not applied

**Decision.** University emails, department website posts and emails Haiku flags as holding a date are checked by Sonnet against the user's calendar. The output is a list of structured operations (move, cancel, add, weekly change) shown as a card with Apply and Skip. Events the board writes are tagged `X-MAIL-BOARD`, so the timetable importer preserves them and Undo can restore the previous state.

**Why.** Announcements are written for many students in free-form Greek and are easy to misread. A proposal the user confirms gives the convenience of automation without silently corrupting the schedule.

**Detail.** When a timetable post links a PDF, the PDF is attached and the model runs with adaptive thinking. Without thinking, it missed a real timetable change during testing; with it, it found the change.

### D15. Read the department site through its WordPress API

**Decision.** The board reads `/wp-json/wp/v2/posts` sorted by modification time every 30 minutes and hashes each post's content.

**Why.** The JSON API is far smaller than the HTML pages, it exposes edits (the timetable post is updated in place), and the content hash means a re-saved post with no text change costs no model call.

---

## Voice

### D16. The Echo speaks only when the user is home, and only at reasonable hours

**Decision.** Every announcement is gated on presence (D17) and on a time window (10:00 to 22:10). The only exception is the wake-up alarm, which is still gated on presence.

**Why.** An assistant that talks to an empty flat or at midnight is worse than none.

### D17. Presence from the phone on Wi-Fi, using unicast ARP

**Context.** The first version sent broadcast ARP requests and missed the phone most of the time. A sleeping iPhone ignores broadcast ARP to save power.

**Decision.** The board builds a raw ARP request frame addressed to the phone's MAC address and sends it directly through the network interface's link-output function. The access point buffers unicast frames for sleeping clients, so the phone receives and answers it. A TCP knock on the iPhone's sync port is kept as a second signal, and the user counts as away only after 20 minutes with no sign.

**Why.** It works with any router, needs no app on the phone, sends nothing off the local network and stores no location data.

### D18. Greek speech through Azure, played by Voice Monkey

**Context.** Alexa has no Greek voice, and the Alexa Skills Kit cannot start speaking on its own.

**Decision.** The relay turns text into MP3 with Azure neural voices (a Greek male voice, with English segments in an English voice) and asks Voice Monkey to play the file on the Echo. The briefing is written twice by Sonnet: once for reading on Discord and once for listening, with times, dates and numbers spelled out as words.

**Why.** Azure's Greek neural voices sound natural and fit in the free tier for this volume. Keeping the Azure and Voice Monkey keys on the relay means the board holds no extra credentials.

### D19. The wake-up alarm is a single audio file

**Decision.** The relay concatenates a 30-second escalating alarm MP3 with the speech MP3 and plays them as one announcement. After it finishes, the board triggers an Alexa Routine through Voice Monkey that shuffles a music playlist until the user says "Alexa, stop".

**Why.** Two separate announcements would leave a gap and could be reordered. MP3 frames can be concatenated directly when the encoding matches, so the alarm was encoded at the same rate and channel layout as Azure's output (24 kHz mono), without ID3 or Xing headers that would confuse the duration. The board computes the length from the byte count and starts the music when the speech ends. Voice Monkey's announce endpoint has no volume control, so the alarm itself carries the loudness.

---

### D17a. Spotting visitors by listening for DHCP, not by asking the router

**Context.** The owner wants to know when an unwelcome visitor who already has the Wi-Fi password is back. The visitor's phone address is not known in advance, and the router (an ISP model) offers no API or notification for new devices.

**Decision.** The board listens for the DHCP requests that every device broadcasts when it joins and alerts on Discord about any device it does not know. The usual devices are learned only from network sweeps during the first day, never from a join, so there is no silent window. A press watches a device, which then alerts on every arrival and when it leaves.

**Why.** It needs nothing from the router, works for a phone whose address is unknown, and the request usually carries the device's name (Samsung phones send their model, such as "Galaxy-S24-Ultra"). Android keeps one private MAC address per network by default, so the same phone keeps the same address on every visit.

**Also considered.** Polling the router's device list (no API, and it would need the router password on the board). Sniffing Wi-Fi probe requests in promiscuous mode (phones randomize the address in probes, and it would cost RAM the board does not have). Changing the Wi-Fi password, which keeps the visitor off the network but also makes their phone invisible to this check; that choice is left to the user.

## Telephony (PC)

### D20. Telnyx over the home landline

**Decision.** Phone calls use a Telnyx number through TeXML. The home landline was evaluated and rejected.

**Why.** The landline plan charges per whole minute to mobiles and would have needed an adapter box or SIP credentials plus a separate speech stack. Telnyx provides a local number, programmable calls and speech recognition for a small fixed monthly cost.

### D21. Local speech recognition as a fallback

**Decision.** The provider's recognizer answers first. When it hears nothing, has low confidence, or returns something that does not fit the question, the PC re-reads the caller's audio with Whisper (large-v3-turbo, int8 on CPU), fed only the voiced segments found by Silero VAD.

**Why.** Telephone audio is 8 kHz and the user switches between Greek and English. Trimming silence reduces Whisper's latency from about 6 seconds to under 1 second, which keeps the call conversational. The model loads while the phone rings and unloads after inactivity.
