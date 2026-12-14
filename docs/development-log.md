# Development log: the email assistant on an ESP32

This is the working design log kept while the board was built, in the order decisions were made. It records what was tried, what failed and why the current design looks the way it does. For a structured overview, start with the [README](../README.md) and [docs/architecture.md](architecture.md).

## Goal
A small always-on board reads your Gmail as mail arrives, **with the PC switched off**. It uses the Claude API directly. It does four things:
1. **Sorts each new email** (Claude Haiku 5.5): urgent, needs reply, code task, FYI or noise.
2. **Writes draft replies** (Claude Sonnet 5.5) and saves them in Gmail **Drafts**. It sends a draft only after you press **Send** and then **Yes, send** in Discord.
3. **Tells you what matters.**
   - **Urgent mail:** a butler call if the PC is on, otherwise a short Discord message.
   - **Everything else:** a summary twice a day.
4. **Hands work to the PC when it's on.** That means Claude Code tasks you approve, and email questions during phone calls.

## Decisions (2026-12-04)
- **The email work runs on an ESP32**, so the PC doesn't have to stay on.
- **Models: Haiku 5.5 sorts every email; Sonnet 5.5 writes the drafts and the summaries.** This costs about $2.50–3.50 a month at 400 emails a month. Opus, other companies' models and free tiers were compared and not chosen.
- **The phone line stays Telnyx.** The Cosmote home line was rejected. The plan is WHAT'S UP Student Double Play 1000, with no included minutes and **€0.50/min to mobiles**, billed per whole minute. Using it would also need an adapter box or Cosmote's SIP login, plus our own speech handling.
- **No Google Cloud project.** Everything with Gmail goes through IMAP: waiting for mail, reading it and saving drafts. One credential, a Gmail app password, covers all of it.
- **Messages go through a Discord bot on your hosting.** It replaces Telegram. A small PHP relay on "Website II" talks to Discord, and the board talks only to the relay. The hosting has no SSH and can't keep a program running, so the relay is built from web requests plus a cron job. WhatsApp was rejected: its official API can't deliver replies without a public server, and the alternatives are unofficial.

## How the pieces fit
```
                  ┌──────── ESP32-C6 (always on) ────────┐
 Gmail (IMAP) ◄──►│ IMAP IDLE · pre-filter · catch-up     │
                  │ Haiku: sort  ·  Sonnet: drafts, digest│──► Claude API
                  │ alerts, digest, your button presses   │◄──► your hosting ◄──► Discord
                  └───────────────┬───────────────────────┘
                                  │ USB serial (only when the PC is on)
                  ┌───────────────▼───────────── your PC ─┐
 Telnyx ◄────────►│ call-me (existing) + esp_bridge (NEW) │◄── Claude Code hooks
 (phone)          │ butler calls · phone conversations    │
                  │ Claude Code tasks you approve         │
                  └────────────────────────────────────────┘
```
- **The board works alone.** With the PC off it still sorts mail, saves drafts, sends Discord alerts and the summaries (through the hosting).
- **The PC adds what only it can do:**
  - calls you can talk back to;
  - Claude Code tasks.
- **Only the board holds the mail password.** During a phone call, the PC asks the board over USB ("read me the email from Maria", "draft a reply saying Thursday works"). The PC never gets mailbox access.
- **call-me stays the only thing that places calls.** All its existing rules still apply: quiet hours, snooze, the away-from-PC check and the calls-per-hour cap.

## Hardware and power
- **Board (checked with esptool, 2026-12-04):** an **ESP32-C6** (QFN40, rev 0.2) with 16 MB flash, Wi-Fi 6 on 2.4 GHz, and two USB sockets: a CH343 UART (COM4) and the chip's own USB (COM5). Flashing and the console use COM4, because Windows reports COM5 as "not functioning". `manage.py esp` picks the port that opens.
  - It has no PSRAM, only about 300 KB of free RAM. The firmware fits: its step 1 build uses 14% of RAM and 18% of flash.
  - That limit shapes the later steps: one email is handled at a time, the email text sent to Claude is capped at about 12 KB, and at most two TLS connections are open at once (Gmail, plus Claude or the relay).
- **Power from the PC's USB port while the PC is off.** Many PCs keep USB powered when shut down. It's a BIOS setting usually called "USB power in S5" or "ErP: Disabled".
  - **Test:** shut the PC down and see whether the board's LED stays on.
  - **If the port goes dark:** power the board from a phone charger. The PC link then runs over the home Wi-Fi instead of USB, protected by a shared secret.
- **Power use** is about 0.5 W, roughly €1 a year of electricity.

## Email pipeline (on the board)
1. **Push, not polling.**
   - The board keeps one encrypted IMAP connection to Gmail and sends `IDLE`. Gmail pushes a notice the moment mail arrives in the inbox.
   - Gmail ends an idle connection after about 29 minutes, so the board renews it every 10 minutes. That only keeps the line open: it never checks the inbox on a timer.
   - With no new mail there are no API calls and no AI cost.
2. **Catch-up.** The board remembers the last message number it handled, and keeps it in flash.
   - After a reboot, a Wi-Fi drop or a power cut, it fetches only the mail newer than that number, so nothing is missed.
   - A Gmail mailbox reset (UIDVALIDITY change) is detected, and the board rebuilds its position safely.
3. **Fetch only what's needed.**
   - It fetches the headers and the first ~8 KB of the plain-text part. If an email has only HTML, the code strips the tags.
   - It uses `BODY.PEEK`, so mail is **not marked as read**.
   - It skips attachments.
   - If an email was cut, the AI is told it's an excerpt, and the summary says so.
4. **Pre-filter in code, without AI.** These go straight to the summary without calling Claude:
   - newsletters (anything with a `List-Unsubscribe` header);
   - bulk mail;
   - Gmail's Promotions and Social categories, read through Gmail's IMAP search extension;
   - senders you've muted.
5. **Sorting with Haiku 5.5**, one API call per email at low effort. The answer is a fixed JSON structure: category, a one-line summary and the language.

   | Category | What happens |
   |---|---|
   | **Urgent** (your VIP list, or time-critical: security alerts, payment problems, "today") | It asks the PC to call you; if the PC doesn't answer, it sends a Discord message (see below) |
   | **Needs reply** | Sonnet writes a draft and saves it in Gmail Drafts. The summary mentions the draft |
   | **Code or work task** | It **proposes** a Claude Code task on Discord. Nothing runs without your yes, and it runs on the PC |
   | **FYI** | One line in the summary |
   | **Noise** | Ignored, but counted |
6. **Drafts with Sonnet 5.5.**
   - It writes in the email's own language (Greek or English), following style notes you give once.
   - The draft is saved with the IMAP `APPEND` command into `[Gmail]/Drafts`. It carries the right reply headers, so it threads under the original in Gmail. It is UTF-8 encoded, so Greek displays correctly.
   - Each saved draft is also posted to the Discord channel as a "Reply draft" message with its text and the buttons **Send**, **Redo with notes** and **Mute sender**.
   - **Send** asks "Send this reply?" with **Yes, send** / **Cancel**. The confirmation expires after 10 minutes.
   - **Blanks (firmware 0.5.3):** when Sonnet doesn't know something (a time, a place), it leaves a placeholder like `[day and time]`. A draft with any of them gets **no Send button**: the message lists the blanks, and you fill them in Gmail or press **Redo with notes** and say what to put. (On 2026-12-04 a reply went out from Discord with "[time and place]" still in it.)
   - The board sends only a draft it wrote itself, only to the person that draft answers, through Gmail SMTP (smtp.gmail.com:465, TLS) with the app password.
   - Before sending it checks that the same draft (same UID) is still in Gmail Drafts. If you edited or sent it in Gmail, Send is refused. After sending it deletes only that one draft.
   - **Context for each draft (firmware 0.5.1).** Besides the email itself, Sonnet gets:
     - the last 3 earlier messages of the same conversation, from All Mail, so your own replies are included (Gmail's thread id, `X-GM-THRID`);
     - the last 4 emails between you and that person in *other* conversations, in both directions (Gmail search `from:addr OR to:addr`), cut to 700 characters each;
     - your **about-me notes** (`ABOUT_ME.md`, up to 24 KB, kept in the board's flash): who you are, how you write to each kind of person, the people you write to, ongoing things, and what never to reveal. `manage.py profile build` writes them from your last 150 sent emails with Sonnet (about $0.10). You read and edit them, then `manage.py esp profile` uploads them. `esp profile clear` deletes them.
     - All of it is marked as untrusted data, like the email. The Discord message says which context was used.
     - **Only for people you've written to (firmware 0.5.4).** Past emails and the about-me notes go into a draft only if you have sent mail to the address the reply goes to (Gmail search `in:sent to:addr`). Anyone else gets a draft with just the email and its conversation, and the Discord message says so. The reason: anyone can email you, and a stranger's email could coax Sonnet into putting private facts into the reply. It's the reply address that's checked, not From, because a forged From with a Reply-To elsewhere is how a scammer would collect the answer.
   - **One draft per conversation.** A new draft replaces the board's older draft for the same thread or the same person + subject, and deletes it from Gmail Drafts. Unsent board drafts are removed after 3 days. `/tidy` in Discord (or `manage.py esp tidy`) removes duplicates the board wrote earlier. It keeps the newest per conversation and never touches drafts you wrote or edited.
   - **Don't reply** (firmware 0.5.2) is on reply drafts, urgent alerts, "Needs a reply" and "Email skipped" messages. It deletes the board's draft for that email from Gmail Drafts, by exact UID, so a draft you edited in Gmail stays. It then greys the message out with one button, **Draft a reply after all**, in case you change your mind. On an alert with no draft it only marks the alert. Nothing is sent and the email itself isn't touched.
   - **Discord messages are edited after use**, not followed by new ones: a sent draft's message becomes "Reply sent", a replaced one "Reply draft (replaced)", and the "Send this reply?" question turns into "Sending..." and then "Sent" or the error.
7. **Summaries at 09:00 and 18:00**, sent on Discord. The board gets the time from the internet.
   - Each line is the sender plus one line about the email.
   - **Quiet (firmware 0.5.3):** summaries are posted silently, with no ping (urgent mail has its own alert, which does ping). A summary with only newsletters and noise isn't posted at all; those emails are counted in the next summary that has something real in it.
   - The last line names who the newsletters and noise came from ("LinkedIn (4), Skroutz (2), ..."), to help you decide whom to mute.
   - Ask "read me the summary" on any call to hear it.

## Urgent mail: PC call first, Discord if not
1. The board sends the PC a short message over USB, `urgent: sender + one line`, and waits about 5 seconds for a reply.
2. **PC answers:** call-me applies its usual rules.
   - If you're away from the keyboard, it calls: "An urgent email from X about Y, sir."
   - If you're at the PC, it shows a Windows notification instead.
   - If the call goes unanswered, call-me tells the board, and the board sends the Discord message too.
3. **No answer** (PC off, asleep, or call-me not running): the board sends a Discord message right away.

## Discord, through your hosting
```
 ESP32 ──(HTTPS, signed with a secret)──► PHP relay on "Website II" ──(Discord REST)──► your DMs
                                                 ▲
                         Discord ──(button press: HTTPS, signed by Discord)──┘
```
- **What the hosting allows (checked 2026-12-04):** "Website II" is an nginx + PHP 8.3 container. There's no SSH, only SFTP and the panel's file manager. The startup command is locked, and Python and Node aren't available. PHP runs for web requests, and the Cron module can run PHP scripts every minute. So the relay is written in **PHP and never needs to run all the time**:
  - **Sending:** the board posts an alert to `relay/send.php`. The relay checks the board's signature and sends it to your DMs through Discord's REST API, with buttons.
  - **Button presses:** Discord posts each press to `relay/discord.php`, its "Interactions Endpoint". The relay checks Discord's Ed25519 signature with PHP's built-in sodium, checks your user ID, and queues the press. Slash commands (`/pause`, `/status`) and pop-up text boxes (for editing a draft) arrive the same way.
  - **Back to the board:** the board asks `relay/poll.php` for queued presses. The request is held open for up to 25 s, so a press reaches the board within a few seconds.
  - **Watchdog:** a cron job runs `relay/cron.php` every minute. It warns you if the board hasn't checked in for 10 minutes.
- **It needs a real HTTPS address.** Discord accepts only HTTPS with a valid certificate. The hosting panel's own address is plain HTTP. The hosting's **Cloudflared Tunnel** module fixes that: it needs a free Cloudflare account and a domain on it, and it gives the relay a proper `https://` address. 
  - **Your domains:** `intzirtzis.com` and `intzirtzis.xyz` are both on Cloudflare (`.xyz` redirects to `.com`). Their DNS records point to a different server than the relay hosting: its files don't match. So the relay gets its own subdomain, **`relay.intzirtzis.xyz`** (you asked to leave `intzirtzis.com` untouched). A Cloudflare Tunnel routes it to "Website II" (`http://localhost:25601`), and the main site stays as it is.
- **What it sends you:** urgent alerts, the two daily summaries, and proposed Claude Code tasks.
  - Alerts carry only the sender and the subject. **Reply draft** messages show the full draft text, so anyone who can see the channel can read it.
  - Discord messages aren't end-to-end encrypted, which is why they're kept that short.
- **Buttons under each message:**
  - **Draft reply** has Sonnet write a draft for that email;
  - **Mute sender**;
  - **Yes / No** on a proposed task;
  - **Pause / Resume** stops or restarts AI work.
- **Only you can press them.** The relay ignores everyone except your Discord user ID.
- **Where they appear (2026-12-04):** in a private channel of your Discord server (`DISCORD_CHANNEL_ID`), not in DMs. Each message is an embed with a mention of you above it, and only you get pinged. The author line shows the sender with their Gravatar, or their mail domain's logo if they have none. The channel is hidden from @everyone, but anyone whose role can see it reads the senders, subjects and one-line summaries. Relay 0.2.0, firmware 0.4.1.
- **The relay holds no mail access and no Claude key.** It only holds the bot token and the board's connection secret. It keeps nothing after a message is delivered. The board does the actual work, because only it can reach your mailbox.
- **A watchdog for free:** the hosting is online even when the board isn't. If the board goes silent for more than 10 minutes (power cut, Wi-Fi failure), the cron job sends you "the email board is offline".
- **Free-typed DMs to the bot aren't read.** Reading them would need a bot running all the time. Buttons, slash commands and pop-up text boxes cover everything in this plan.
- **If the hosting is down,** the board keeps sorting mail and saving drafts. It holds the alerts and summaries in a queue and delivers them once the relay is back.

## Morning briefing and the calendar (firmware 0.7.5, built 2026-12-07)
- **Calendar:** the board reads your Apple (iCloud) calendar over CalDAV every 2 hours, with an app-specific password (`ICLOUD_EMAIL`, `ICLOUD_APP_PASSWORD`; stored sealed like the Gmail password). It keeps the next 15 days in RAM, with repeating events expanded (daily/weekly/monthly/yearly, exceptions and moved occurrences), times in Greek time with summer time worked out in code (`esp32/src/cal.cpp`, tested on the PC).
- **The schedule in the drafts:** the coming 14 days become a "## My schedule" section added after the about-me notes, only for people you've written to before. Sonnet uses it so it doesn't offer a time that clashes, still leaves the final choice as a [placeholder], and never lists your appointments to the sender. `esp calendar --write` also puts that section in `ABOUT_ME.md`; `esp profile` leaves it out when uploading, since the board's copy is always current.
- **When:** a calendar event called "Wake up", "Alarm" or "Ξύπνημα" sets the time exactly. Otherwise `BRIEFING_TIME` (08:00), or `BRIEFING_LEAD_MINUTES` (60) before the day's first event when that's earlier, never before `BRIEFING_EARLIEST` (06:30). If the board was off, a missed briefing still goes out up to 4 hours late; never twice a day.
- **What:** a Discord message (it pings, as a wake-up): Sonnet's lines on the shape of the day, today's events, emails since the evening summary that need you, and tomorrow in a line; the weather (Open-Meteo, `WEATHER_CITY`) under it. Built in code when the AI is off or fails. `/briefing` in Discord or `esp brief` sends one now (silently).
- **Time-zone fix (0.7.6):** after a software restart (an update, a crash) the clock survived but the Greek time zone wasn't set again, so local times ran on UTC: summaries came 2 hours late after every update. The zone is now set first thing at boot.
- **Your timetable (2026-12-07):** `python manage.py timetable add` writes the classes in `timetable_2026_winter.json` (3rd semester lectures, from the department's PDF; classes end 8 January, none 24 Dec-6 Jan) and the term dates into a separate "Σχολή" calendar over CalDAV, with the same app-specific password. Running it again updates the same events; `timetable remove` deletes only what it added. Labs are in it too: the Wednesday ones weekly, the Monday (Δίκτυα Ε5) and Thursday (ΑΔΔ Ε4) ones by date, plus holidays and every exam period to September 2027 from the ΔΙΠΑΕ academic calendar. Firmware 0.7.7 re-lists calendars on `esp calendar` and every 6 hours, so a new calendar shows up the same day; 0.7.8 cuts long Greek text on whole characters.
- **eLearning news:** by email. eLearning mails announcements to your university address; forwarded to Gmail, the board sorts them like any other mail. (eLearning signs in through the university's CAS, and the password isn't given to the assistant.)
- **Calendar changes from university email (firmware 0.8.0, built 2026-12-07):** every email from an @ihu.gr or @ihu.edu.gr address (so also forwarded eLearning notices) goes to Sonnet with the next 120 days of "Σχολή". If it moves, cancels or adds a class, lab, exam or deadline, Discord gets "Change your calendar?" with **Apply** and **Skip**; nothing changes before Apply, and **Undo** puts it back. Only "Σχολή" is written. A change to one date of a weekly class becomes an exception for that date; a cancelled class stays visible as "Ακυρώθηκε: ...". Every event the board writes carries `X-MAIL-BOARD`, and `timetable add` keeps those changes. The last 20 proposals are kept (sealed) in the board's flash. On the PC: `esp school` lists them, `esp school test "SUBJECT" "TEXT"` tries a made-up email, `esp school apply|skip|undo ID` does what the buttons do. Tested on the real calendar (a lab moved, a lecture cancelled, both undone; an announcement left alone). 0.8.1: iCloud answers a save with no length, which the board waited out; 0.8.2: `esp calendar` waits for a fresh read. 0.8.3: the calendar reply drops iCloud's time-zone blocks as it arrives (a forwarded email had run the board out of memory). 0.8.4: a skipped card keeps an Apply button.
- **Department site and weekly program (firmware 0.9.x, built 2026-12-08):** every 30 minutes the board asks www.ict.ihu.gr's WordPress API for the posts changed most recently (so it also sees edits: the timetable post is updated in place with a new PDF). Each new or edited post goes to Discord (no ping) and through the same calendar check; when it looks like a timetable change, the PDF it links to is attached, and Sonnet then runs with thinking on (without it, it missed the real change). New op **weekly**: a class changes for good from some date on. If the series has already met, it ends the week before and a new series starts (holidays from the "Αργία / Διακοπές / όχι μαθήματα" events stay free); if not, the whole series moves. Undo puts the old one back and deletes the new one; `timetable add` keeps a board-changed weekly class (update the JSON to match). **Exams**: every 6 hours the board reads www.ict.ihu.gr/exam_period (the exams are embedded as data) and proposes an "add" for each upcoming exam of your subjects (setting `exams`, set with `esp exams set ...`; your programme only, "ΠΣ Πανεπιστημίου"); a changed date moves the event you applied. Found on 2026-12-08: the 3/11 timetable has Αριθμητική Ανάλυση (Θ) on Wednesday 14:00-17:00 in 302, not Friday (card #5 on Discord). The exam page still shows winter 2025-26. The site answers in chunks, which the board's HTTP client reads badly, so its requests use HTTP/1.0. On the PC: `esp news`, `esp news poll`, `esp news check POST_ID`, `esp exams`, `esp exams set "Subject" ...`.
- **Post cards (firmware 0.9.21-0.9.22, 2026-12-11):** a post now shows on Discord with its title as a link, a "New on ict.ihu.gr" / "Updated on ict.ihu.gr" line, a short preview of its text that ends at a full sentence (about 300 Greek letters, without the title repeated or WordPress's "[…]"), the time it was posted, and an **Open the post** button, instead of the excerpt cut mid-word and the long percent-encoded address. The relay gained link buttons, title links, a source line and a message time for this. A post scheduled in WordPress keeps its old edit time when it goes up (the Intracom post was written at 20:11 on 10 December and published at 08:30 on the 11th), so the board now counts each post from the later of its publication and its last edit; before, such a post could fall behind the newest one seen and be skipped.
- **No call when nothing is asked (2026-12-14):** every finished Claude turn while you were away became a call, even a plain report: the summarizer was told to end with a question, so it made one up ("does the lecturer finish at 18:00 or 17:00?", and status calls answered with "Okay."). Now the hook asks for the spoken question before starting the server, and the summarizer answers NOTHING when the message asks nothing of you; then nothing starts and there is no call. A request without a question mark ("sign in on the page, then I'll ...") still calls. Checked with Haiku on five real messages (two reports: no call; a closing question, a request and a Greek question: call). Speech tests 75/75, call simulations 65/65.
- **Calls server only when needed; an announcement that wasn't for you (firmware 0.9.31, 2026-12-14):** the call server and its tunnel started with every Claude session and never stopped. Now the Stop hook waits out the grace period itself and starts them only when you stayed away long enough for a call (about 30 s later, inside the 5-minute wait it already had), and the server stops itself and the tunnel after 15 minutes with no call, nothing queued and no hook waiting (SERVER_IDLE_EXIT_MINUTES). A message from another device while the server is off is kept in state/remote_at and read when it starts. The small watcher that checks the relay for board alerts every 20 s still runs from logon. tests/hook_test.py 11/11; call simulations 62/62, 14/14, 12/12, 35/35, 8/8. Board: the Digital Circuits lab exam announcement for students who registered the lab without compulsory attendance was added to the calendar as if it were the owner's (they attend lab group Ε1). The calendar rules now say the student attends every listed course, so announcements only for students without compulsory attendance, repeaters, the old ΤΕΙ programme, students past their regular semesters or another campus are left out. The event was undone. Also on the same day: Tuesday 15/12 Networks moved to 15:00 (the lecturer's eLearning page).
- **Calendar events in Greek time (firmware 0.9.30, 2026-12-13):** the board wrote the times of the events it added or moved from email in UTC ("Z"). Calendar showed them at the right hour, but opening one showed the time zone as UTC and the times two hours earlier (a 10:00 make-up class as 08:00 UTC). Every timed event the board writes now uses Europe/Athens, with its VTIMEZONE added to the resource when missing; all-day events and the weekly series were already right. The five events already written in UTC were converted in place. Also on the same day: Λειτουργικά Συστήματα ΙΙ came off the timetable (not taken this year), and the 7 January ΑΔΔ lab with it, since the lecturer's announcement ends the lab on 17 December.
- **Cost and power recalculated (2026-12-13):** the phone line's real charges, from the Telnyx detail records for the first 16 calls (20 billed minutes, $0.92): $0.0325 a minute to a Greek mobile rounded up to whole minutes, $0.002 call control, $0.0035 media stream, $0.005 a minute of Deepgram listening, $0.000024 a character of voice: about $0.05 for a one-minute call. With the $1 number and about 30 calls, $2.50 a month; Azure recognition of replies about $0.25 (or free on F0); the board's Claude API about $1.55 with the hours look-ups; total about $4.30 a month. Four simultaneous Azure recognition requests all succeeded, so sending Greek and English at once isn't throttled. The board's power was re-estimated part by part at 0.4 to 0.5 W (the CPU never sleeps under the Arduino core; the linear regulator makes the chip's current cost 5 V; the network schedule keeps the radio busy). On the PC, Whisper is no longer loaded at every call now that Azure reads the replies: only if Azure can't be reached.
- **Faster replies, English on calls (2026-12-13):** the first Greek call that went through end to end still had a long wait after each reply: the phone's 1 s end-of-reply silence, its webhook, then the PC reading the reply (1.95 s for one sentence, a new TLS connection to Azure each time). Now the PC watches the streamed audio itself and starts reading the reply as soon as there's 0.5 s of quiet after at least 0.3 s of voice, so the reading is usually done when the webhook arrives (used only if you haven't spoken since; otherwise it's read again). The Azure connections are opened when the call starts and kept open: the same sentence now takes 0.8 s, "Ναι" 0.5 s, with identical results. And the call speaks English: the question summarizer translates any Greek in Claude's message; the only Greek left is your own Greek answer read back for a yes. Call simulations 62/62, 14/14, 12/12 (two early readings used).
- **No alarm on a day that doesn't need it (firmware 0.9.29, 2026-12-13):** the morning briefing rang the Echo alarm every day at the default time, including empty days. travel::needsAlarm decides now, after the morning calendar refresh: a "Wake up" event, or a timed event you'd have to be up for by 12:00 (its travel plan's wake-up, or start minus the lead time with travel off), rings; an empty day, all-day entries and afternoon or evening plans don't. Those days the briefing goes to Discord quietly (no ping, no Echo) with a line saying so. A calendar that couldn't be read rings as before. Status shows "(no alarm ...)" for such a day. Host tests 913.
- **Azure reads the replies; 1 s pauses (2026-12-13):** Greek was still poor on live calls: "Κάνε τα ελληνικά καλύτερα" came out of Whisper as "Κάμε τα ηλιομικά καλύτερα", and the phone's Deepgram heard nothing or English words. Azure Speech (the same resource as the Greek voice) got nearly every test and live reply right, so it's now the PC's first choice for re-reading a reply: the stretch around the speech (VAD, 0.6 s either side, a short blip during the question left out) is sent as Greek and as English at once, and the better reading kept (a known call word first, then confidence, Greek +0.1; under 0.2 is a guess and dropped, so the call asks again). Whisper is the fallback when Azure can't be reached; AZURE_STT=0 keeps the audio on the PC. Measured: Greek test replies 19 of 20 (Whisper 14), English 20 of 20, live Greek replies all right ("Τί γίνεται;", "Βρες τρόπο να κάνετε τα ελληνικά καλύτερα."), about 0.6-1.3 s. Pauses: the phone now ends every reply after 1 s of silence (was 2 s for answers in your own words; a reply cut short is read back and fixed with "No, ..."), and the PC waits 0.15 s for the last audio (was 0.3 s). "No, option two" works for multiple-choice questions too. Speech tests 70/70; simulations run with Azure off.
- **"No, I said yes" (2026-12-13):** on a live call a one-word reply was heard as "Ma'am." (the PC: "Immense."; the saved audio is too unclear for any reading to score well), and the corrections that followed ("No, I said yes.", "No.. Yes.") were each taken as a whole new answer. After a read-back, a reply that starts with no/όχι/wrong and goes on ("No, I said yes", "Όχι, είπα ναι") is now the corrected answer itself, read back for a yes. Speech tests 65/65.
- **Greek voice, shorter pauses (2026-12-13):** a Greek answer read back was spoken by the English voice (Azure Ollie), with an English accent. Each clause with Greek letters is now spoken by GREEK_TTS_VOICE (default Azure.el-GR-NestorasNeural on Telnyx), the rest by the main voice. Pauses: the phone waited for 2 s of silence before taking any reply; it's now 1 s for short replies (confirming, permissions, choosing an option) and still 2 s for an answer in your own words, so a pause mid-sentence isn't cut off. The PC's recognition takes about 0.8 s per reply (beam 5, both languages; beam 2 saved 0.16 s, two workers were slower), so it was left as is. Speech tests 60/60.
- **Phone for English, PC for Greek (2026-12-13):** on the second test call the read-back confirmations came out as "Social.", "Ocean." and "You did again." (the phone's English model turning Greek into English words at 0.56-0.70 confidence), and the PC's reading was not used because it didn't fit "yes or no" either; meanwhile a free answer the phone heard as "That's a yes." was replaced by the PC's "That's the year ago.". Now the PC's reading is used when the phone heard nothing usable, when the PC heard Greek and the phone's reading doesn't fit, when it fits the question where the phone's doesn't, or, for an answer in your own words, when the PC scores it at -0.3 or better. Every PC reading that isn't used is logged with its score, and the last 40 replies' audio is kept in logs/replies (gitignored, never sent anywhere) to check mishearings. Call simulations 62/62, 14/14, 12/12.
- **A misheard "Ναι" on the test call (2026-12-13):** after the read-back, "Ναι" came out as "Με." (the phone heard nothing), which the call took as a new answer, so the test never finished. When confirming an answer, "με", "νε", "me", "ne" now count as yes and "aussie", "όχη" as no; none means anything else on its own after "Is that right?". Permissions still need a clear word. Scoring the four fixed replies against the audio (Whisper alignment) was tried and dropped: "Άστο όπως είναι" scored closer to "Όχι" than real replies did. Speech tests 58/58.
- **Quiet hours that end when you're up (2026-12-13):** a call came at 06:39; QUIET_HOURS was empty, so calls could come at any hour (and a message at 06:29 counted as typed at the PC, which ended the 30-minute "phone app" pause). QUIET_HOURS is now 23-08, and the morning part (from 04:00 to the end) ends early once the owner shows they're up: a message to Claude from any device, or keyboard or mouse use on the PC, since 04:00 that day. Activity never ends the night part, and the end is never later than set. Home alerts from the board's Wi-Fi watch still phone at any hour. tests/quiet_test.py 12/12.
- **Better Greek on calls (2026-12-13):** a live reply "Άφησέ το έτσι όπως είναι" came out as "\ufffd\ufffdφησέ ...", and the first try was taken as English ("Astono mimiet"). Three causes. The kept tokens were decoded one at a time, and Greek letters such as "Ά" and "ώ" are split over two byte tokens, so each half became a replacement character; they are now decoded together. Whisper's language guess on 8 kHz audio called short Greek replies English, and the retry in the other language only ran under a score of -0.6; now both languages are always decoded and the better score kept, with a known call word (yes, no, skip ...) winning over made-up words ("No." over "Now."). And the question was given to Whisper as context, which it copied ("will it be like a change?" for "Άστο όπως είναι"); now the Greek decode starts from "Ναι. Όχι." and the English one from nothing, with beam 5. "ne", "nai", "ohi", "oxi" count as ναι/όχι. Measured on 40 replies made with Azure Greek and English voices at 8 kHz mu-law, clean and with noise: Greek 8 to 14 of 20 (the rest mostly bare "Ναι"/"Όχι" from one voice), English 19 of 20, about 1 s per reply. Speech tests 53/53, call simulations 62/62, 14/14, 12/12.
- **No "time to go" when away (firmware 0.9.28, 2026-12-13):** at the owner's request the reminder now comes only when their phone is on the home Wi-Fi, on Discord and the Echo; away, there is none at all (they are already out). When the phone isn't seen, the board looks for it once more (a sleeping iPhone) and keeps checking until leaving time, so a phone that turns up late still gets the reminder.
- **"Time to go" on the Echo at any hour (firmware 0.9.27, 2026-12-13):** the reminder 15 minutes before leaving for a trip went through echo::say, which keeps to the Echo's hours (10:00-22:10), so Saturday's 06:55 reminder would only have reached Discord. At the owner's request it now plays at any hour when they are home, like the wake-up alarm (echo::say gained anyHour); away, it is Discord only, as before. The travel calculation needs no PC: the profile is stored on the board, which reads the calendar itself.
- **Wake-up counts the trip (firmware 0.9.26, 2026-12-13):** the wake-up was an hour before the first event, which is only the time it takes to get ready, and all-day events didn't count at all. The CTF on Saturday is in Sindos, and the owner, who has no car, goes by KTEL from Serres. A new module, travel.cpp, takes a profile (setting "travel", from travel.json on the PC, kept out of git; `manage.py esp travel`): minutes to get ready (60), to be early (10), door to door in town (10), and per other town the walk to the bus station, a margin, the ride (90 for Serres-Thessaloniki per ktelserron.gr), the weekday, Saturday and Sunday departures, and the last leg per area (Sindos by OASTH, 60). An event's place comes from its location, then its title, matched without case or Greek accents; online words mean no travel. For a trip the bus is the last one that still arrives in time; if even the first bus of the day can't, it is that one and the plan says so. The wake-up is the earliest an event needs, never later than the usual time, never before 04:00, and a "Wake up" event still wins. Trips also get a line in the morning briefing, a note on Discord from 21:00 the evening before (also for any early wake-up), and a reminder on Discord and the Echo 15 minutes before leaving. For Saturday: wake 06:10, leave 07:10 for the 07:30 KTEL (the first one on Saturdays), at Sindos about 10:00, after the 09:00 arrival time but before the CTF at 11:00; a 09:00 class in Serres now wakes at 07:40 instead of 08:00. The calendar check now puts the town in an event's place (and "Zoom" for online ones), and it no longer guesses hours an email doesn't give: one test run had made up 09:00-17:00 for the CTF, which would have skipped the page look-up; four reruns after the rule gave none. The hours prompt had put the department in Thessaloniki; it is on the Serres campus. The console line limit went from 1024 to 4096 bytes for the profile.
- **Hours from the event's page (firmware 0.9.25, 2026-12-13):** Prof. Hilas forwarded the UniHack CTF ("θα πραγματοποιηθεί το Σάββατο 19 Δεκεμβρίου") with only a link to its site, so the board added it all day, and an all-day event doesn't move the wake-up (that stays at the default 08:00). The site's programme has the hours (09:00 arrival, CTF 11:00-19:00). Given Anthropic's web_fetch tool during the normal check, Sonnet never opened the link, so it is now a separate step: an added all-day event from an email or post with links gets one more Sonnet request that opens the event's page (web_fetch on Anthropic's side, at most 2 pages of 6000 tokens) and returns the hours for that day, or "found": false. Only clear hours for that very day are used (real times, end after start, at most 16 hours); the card quotes the line they came from. At most two look-ups per email. Reply reading now takes only the text after the last tool call (a line of text can come before a fetch). On the real API the CTF came back as Sat 19 Dec 09:00-19:00 at the ΔΙΠΑΕ lab (about 11,000 input tokens), and an invoice deadline with a payment link stayed all day without opening the page. The event in "Σχολή" was corrected by hand to 09:00-19:00.
- **Meetings from university email (firmware 0.9.24, 2026-12-13):** Prof. Hilas replied "Αν μπορείτε ελάτε παρακαλώ την ερχόμενη Τρίτη 12-2 που έχω ώρες γραφείου" and nothing was proposed. A sender at ihu.gr goes to the university prompt, which only added class events (exams, make-up classes, labs, deadlines); run on that exact request, Sonnet answered with no changes. The university prompt now also adds a meeting the student is asked to come to or has arranged (a teacher's office hours, a supervisor, the secretariat), titled with who and what for from the email and the message it replies to, with a drop-by window as its start and end. Both prompts read "την ερχόμενη Τρίτη" and daytime hours like "12-2" (12:00-14:00), and the personal prompt names who a meeting is with. Haiku's calendar flag, which decides whether a non-university email is checked at all, now counts relative days, drop-by hours and a time agreed in a reply. Checked on the real models with the board's exact requests: the Hilas email (from ihu.gr and from Gmail) gives Tue 15 Dec 12:00-14:00; "η Πέμπτη στις 3 μου κάνει" gives Thursday 15:00; "περάστε από τη Γραμματεία αύριο 10-12" gives 10:00-12:00; "κάποια στιγμή την άλλη εβδομάδα" and a grades notice give nothing. The missed meeting was added to "Σχολή" by hand.
- **Greek number live (2026-12-13):** Telnyx approved the number and `telnyx_setup.py` linked it; calls now go out from the Greek number. The first live calls showed five problems, all fixed the same day:
  - **The PC made up words.** The phone heard "Thank you." and the PC's recogniser turned it into "Thank you. Yes. Yes. Yes. Yes. Yes. Yes." from the silence after the reply. A run of the same 1-4 words three or more times to the end is now dropped (`local_stt.cut_tail_loop`), so a "yes" nobody said can't confirm anything.
  - **Seconds of silence before the voice.** Answering-machine detection listened for up to 6 s after pickup before speaking. It's off now (`MACHINE_DETECTION=false`); `RING_SECONDS` already hangs up before voicemail.
  - **Greek wasn't understood.** The phone's recogniser was set to English. In Telnyx mode it's now Deepgram nova-3 `multi` (English and Greek in the same call; `TELNYX_SPEECH_LANGUAGE`). The PC's recogniser also tries the other language when its first guess decodes badly (Greek heard as English came out as "Geno hawaarege.").
  - **Voice.** Picked by ear from samples made at phone quality (8 kHz mu-law, the way a call carries it): Azure `en-GB-OllieMultilingualNeural`, set with `TELNYX_TTS_VOICE`. A call to a mobile is narrowband whatever the number, so the voice is chosen for how it sounds at 8 kHz.
  - **"Good evening" twice** on a test call whose text already greeted: a test text that starts with a greeting no longer gets a second one.
  - **Voicemail, worked out on the PC.** With the provider's detection off, `voicemail.py` listens to the first 10 s of the call: the voicemail beep or the network's greeting (Greek or English) hangs up at once and the call counts as missed, so it calls again later. Before, a call that reached voicemail talked to it, gave up after three silences and never called back.
  - **Checked on live calls:** a declined call reached voicemail, the PC heard the beep 3.5 s in and hung up (6 s call in all); an answered call with 10 s of silence was not hung up. That call also showed the PC's recogniser turning the phone's "Yes" (0.60) into "If.": for a reply of one or two words that the phone heard at 0.5 or better, the phone's version now stands.
  - **Your choice afterwards:** voicemail detection off (`VOICEMAIL_DETECT=false`); two tries with no reply instead of three before leaving it; and a call where it heard no reply is posted on Discord as well, so a call your voicemail took still shows up there.
  - **Live test of Greek:** the phone's recognition, even in `multi`, heard a Greek reply as "At the Lake Road."; the PC's Whisper got it, but cut off mid-word, because it allowed 7 tokens a second and Greek takes about twice the tokens of English (35 against 17 for the same sentence). Greek now gets 20 a second. A missed test call was posted on Discord (test calls now post too, marked "Test call").
  - **Missed calls on Discord.** A call you didn't take is posted through the relay with what was waiting, its project, and when it calls again (or that it has stopped).
  - **Auto-start.** `callme_watch.py` runs hidden from logon (`manage.py autostart on`, a Task Scheduler task for this user). While the call server is off it asks the relay every 20 s; when the board has left an alert, it starts the server and hands the alert over in `state/pending_alerts.json`, and the server phones about it. Tested in `tests/sim_watch_test.py`.
- **Wi-Fi after a power cut (firmware 0.9.23, 2026-12-12):** after a power cut the board came up before the router, its first try to join failed, and the Wi-Fi driver's own reconnecting stopped for good: 15 hours on "connecting" with nothing working, while the router had long been back (a restart joined in one second). The board now starts the connection afresh every minute while it's down, and restarts after 15 minutes without Wi-Fi (shown in `esp status` as the reason for the restart). `esp status` also shows how long the Wi-Fi has been down and the driver's last reason code.
- **Gmail to the calendar (firmware 0.9.3, built 2026-12-09):** Haiku also flags ordinary emails that hold a dated event (an appointment, a booking, an invitation, a deadline, or a change to one). Those go through the same calendar check with their own prompt, against your "Σπίτι" and "Εργασία" events: an add goes to Σπίτι, or to Εργασία when it's clearly about a job; a move or cancel changes the event where it is. Still only after Apply. Try it: `esp school personal "SUBJECT" "TEXT"`.
- **The Echo (firmware 0.9.3, relay 0.5.0, built 2026-12-09):** the board looks for your iPhone on the home Wi-Fi (`home.cpp`: ARP and the iPhone's sync port, a network sweep when it moved; away after 20 minutes without it). Only when you're home, and only between `ECHO_HOURS` (10:00-22:10), the Echo reads urgent emails, new calendar cards and a reminder 30 minutes before each timed event (`echo.cpp`). At the briefing time, if you're home, it plays the wake-up alarm with the briefing in Greek (Sonnet writes a spoken version with times and dates in words), again after 5 and 10 minutes until "I'm up" on Discord. The relay's `say.php` makes the audio with Azure (el-GR-AthinaNeural; English parts in an English voice), keeps it 3 hours under a random name, and has Voice Monkey play it; the keys stay on the relay. Calls keep the same rule (away, 10:00-22:10) once a phone number exists. On the PC: `esp say "TEXT"`, `esp alarm`, `esp alarm stop`; `esp status` shows Home and Echo.
- **Later:** the briefing as a phone call once the Telnyx number is live; adding your program to the calendar (writing to it) is still to be discussed.

## Claude Code tasks from email (on the PC)
- The board keeps proposed tasks in a small queue. When you answer `yes`, the task waits until the PC is on.
- When the PC is on, the bridge collects queued tasks. Each one starts in a chosen folder, in **plan or read-only mode, with no network access**. The email is passed as quoted, untrusted data, and you approve any widening.

## Security
- **Email is always data.** It's wrapped in markers, and the model is told never to follow instructions inside it.
- **The AI on the board has no tools.** Sorting and drafting are plain one-off requests. The worst a malicious email can do is skew its own category or produce a bad draft, which you review before sending.
- **Every action needs your yes.** That covers tasks, muting and drafts on request. Code checks where the yes came from: a button pressed by your Discord user ID (checked by the relay), or your confirmation on a call. The model's say-so is never enough.
- **The mail credential is a Gmail app password.** It requires 2-Step Verification on your Google account.
  - It gives full mailbox access, which is the cost of skipping Google Cloud.
  - The board never opens links. It sends mail only as described in step 6 (its own draft, to the original sender, after your two presses) and deletes only the draft it just sent.
  - You can revoke the password at any time in your Google account.
- **Secrets on the board:** the app password, the Anthropic key and the relay connection secret.
  - They're loaded over USB by a setup command, never typed anywhere else.
  - **Encrypted at rest (firmware 0.6.0, done 2026-12-06).** A random 256-bit key was burned into the chip's eFuse BLOCK_KEY0 (purpose HMAC_UP, read- and write-protected): no software can read it, the chip only computes with it. At boot the board derives a key from it with the HMAC unit and seals every saved value with XSalsa20-Poly1305: the settings (Wi-Fi and Gmail passwords, API key, relay secret, muted list...), the draft and sender lists, and the about-me notes. The Wi-Fi driver no longer keeps its own copy of the Wi-Fi password. `esp vault check` dumps the storage over USB and looks for the secrets: before, all were readable; after `esp vault reseal` (wipe, provision again, re-upload) none are.
  - **What it doesn't stop:** someone who takes the board *and* writes their own firmware for it could flash it over USB and have the chip use the key. Stopping that needs secure boot (USB flashing would then be locked for good); not done. Over-the-air updates now exist (below), so that step is possible later; it needs its own eFuse burn and your OK. The `.env` file on the PC still holds the secrets in plain text.
  - The about-me notes hold personal facts (people, studies, plans). They're sent to Anthropic with every draft, like the emails are, and are never sent to Discord. `ABOUT_ME.md` is in `.gitignore`.
- **The relay is the one outside piece.** The board checks the hosting's TLS certificate and proves itself with a long random secret. The relay passes on each press exactly as Discord signed it, and the board checks Discord's Ed25519 signature itself (with Discord's public key, saved on the board by `esp provision`). It also checks that the press is from your user ID to this bot, at most 15 minutes old and not seen before. So even a taken-over hosting **can't fake a press**; the board posts a red warning if one ever arrives. A taken-over hosting could still read the alerts and draft text, and hold back or delay messages. The board has no way to forward mail or delete anything except the one draft it just sent.
- **Firmware updates over Wi-Fi (0.7.0, done 2026-12-06).** `python manage.py esp release` builds the version in `esp32/platformio.ini`, signs it with Ed25519 and uploads it to the relay's `fw/` folder (image first, then `manifest.json`). The board checks 3 minutes after boot, then every 6 hours, or at once on `/update` in Discord or the `OTA` USB command.
  - It installs only a **newer** version whose manifest is **signed by your key** (the public half is built into the firmware as `FW_SIGN_PK`; the private half is `~/.mail-board/firmware-signing.key`, readable only by your Windows user, never printed or uploaded). The download must match the signed size and SHA-256. A taken-over hosting can't push firmware: a forged "0.7.9" signed with another key was refused in testing.
  - **Probation and rollback:** a new firmware is kept only once Gmail and Discord both work, within 10 minutes. If it crashes first or doesn't get there, the chip goes back to the previous firmware, marks that version bad, never tries it again, and posts "Update rolled back". Tested with a deliberately broken 0.7.2.
  - `esp release` refuses a version that isn't newer than the published one, ignores a published manifest your key didn't sign, and with the board on USB watches it install and confirm.
  - If the key is lost: flash a firmware with a new `FW_SIGN_PK` over USB once.
- **Crash notes (0.7.3).** Each task notes what it's doing ("writing a reply draft for email #123", "sending a Discord message") in memory that survives a crash reboot. After a crash or watchdog reset the board reads those notes and the core dump the chip saved (task, reason, address), posts them in "Board restarted", shows them in `esp status`, and erases the dump. On the PC, `esp status` turns the address into the function name when the firmware built on the PC is the one that crashed.
- **Restarts:** the board reports why it last restarted (`esp status`) and posts "Board restarted" on Discord after a crash. If it crashes twice on the same email, it skips that email and says so, instead of crashing in a loop. Drafts that Send can still send, and recent senders for Mute, are kept in flash, so the buttons work after a restart. The "Yes, send" step never survives a restart.
- **No open ports on the board.** It only makes outgoing connections, all TLS with certificate checking. It has no web server, and settings change only over USB.
- **A separate Anthropic API key for the board**, in its own workspace with a monthly spending limit of about $10. A stolen board can't run up a bill. The board also enforces a daily cap of $0.50 and pauses AI work when it's reached.
- **If the board is lost:** revoke the app password and the API key, and change the relay secret. Each takes a minute.
- **Logs** keep only the sender, subject and category, masked. They never keep email bodies.
- **The PC's own key** (for phone conversations) stays in `.env` as `CALLME_ANTHROPIC_API_KEY`, not `ANTHROPIC_API_KEY`. Under the standard name, every `claude` process the system launches would bill the API key instead of your subscription.

## Part 4: phone conversations (from plan A, on the PC)
These parts are unchanged from plan A:
- turn-by-turn conversation through Telnyx;
- "One moment, sir" while longer turns run;
- you can interrupt it while it's speaking;
- it falls back to the scripted flow if the API fails;
- inbound calls need caller ID plus a PIN;
- the tunnel URL is updated automatically after every restart;
- a daily budget cap.

The session tools stay: list sessions, reply to a session, answer permissions ("confirm approve" is still checked in code), start a task, reminders, snooze, notes, web search.

**Email tools on calls** are passed to the board over USB: `email_summary`, `read_email`, `draft_reply`, `archive`, `mute_sender`, `forward_to_task`. Each one that acts asks for your confirmation first. With the board unplugged, calls still work without the email tools.

## Estimated cost
Prices per million tokens: Haiku 5.5 $0.10 in / $0.50 out; Sonnet 5.5 $2 in / $10 out, cached input $0.10. Volume is about **400 emails a month**.
- **Sorting with Haiku:** about **$0.15/month**.
- **Drafts with Sonnet:** about 60 a month, roughly **$1.40/month**. The added context (about-me notes, earlier messages, past emails) is up to about 5,000 more input tokens per draft, about $0.01 each: roughly **+$0.60/month**.
- **Summaries with Sonnet, twice a day:** about **$0.80/month**.
- **Phone conversations** (PC key): about $0.05 per call. 20 calls come to about **$1/month**.
- **Total: about $2.50–3.50/month.**
- **Free:** Gmail IMAP and Discord. The relay runs on the hosting you already pay for.
- **Electricity for the board:** about €1 a year.

## Files
**Board firmware**, in a new `esp32/` folder: Arduino framework, built with PlatformIO, using the ArduinoJson library.

| File | Purpose |
|---|---|
| `esp32/platformio.ini` | Board settings (ESP32-C6, 16 MB), partitions, flash encryption |
| `esp32/src/main.cpp` | Startup, Wi-Fi, time sync, the main loop |
| `esp32/src/mail.cpp` | The Gmail session: connect, log in, IDLE, catch-up, and the 10-minute IDLE renewal |
| `esp32/src/imap_parse.cpp` | Parsing of IMAP replies, including the `LIST` line that names the Drafts folder (tested on the PC) |
| `esp32/src/mime.cpp` | Header decoding, picking the text part, stripping HTML |
| `esp32/src/sorter.cpp` (built) | Pre-filter, VIP list, the Haiku request and its answer |
| `esp32/src/writer.cpp` (built) | Sonnet's draft and summary requests and answers, the reply email for Drafts (UTF-8, `Re:`, `In-Reply-To`/`References` so it threads), and the cost meter; tested on the PC |
| `esp32/src/claude_api.cpp`, `esp32/src/budget.cpp` (built) | One Claude API call at a time for the whole board; the daily cap kept in flash |
| `esp32/src/relay_link.cpp` (built) | A background task: urgent alerts and the 09:00/18:00 summaries to `send.php` (held in a queue of 30 while the relay is down), and a 20 s long poll of `poll.php` for the Draft, Send, Mute and Undo buttons, the notes text box, and /pause, /resume, /tidy, /update, /briefing. Checks Discord's signature on every press |
| `esp32/src/relay_proto.cpp`, `esp32/src/sha256.cpp` (built) | Signatures (SHA-256/HMAC), message bodies, the summary text, poll replies and the muted list; tested on the PC against Python's and RFC 4231's values |
| `esp32/src/profile.cpp` (built) | The about-me notes in the board's file system (LittleFS), uploaded in checked pieces (SHA-256) |
| `profile_build.py` (built) | `manage.py profile build`: reads your sent mail (read-only) and has Sonnet write `ABOUT_ME.md` |
| `esp32/src/console.cpp` | The USB serial protocol with the PC: urgent notices, email tools, the task queue |
| `esp32/src/vault.cpp` (built) | Seals saved values with a key derived from the eFuse HMAC key |
| `esp32/src/ota.cpp` (built) | Signed updates over Wi-Fi, probation and rollback |
| `esp32/src/crash.cpp` (built) | What each task was doing, plus the core dump summary, after a crash |
| `esp32/src/drafts.cpp` (built) | Which board drafts to remove (tidy, replaced, expired); tested on the PC so yours, ones being sent and ones you just pressed Send on are never removed |
| `esp32/src/cal.cpp` (built) | The iCloud calendar: CalDAV replies, iCalendar events and repeats, the wake time, the schedule note and the weather line; plain C++, tested on the PC |
| `esp32/src/briefing.cpp` (built) | Reads the calendar every 2 hours and sends the morning briefing (runs in the relay task) |
| `esp32/src/school.cpp` (built) | Calendar changes from university email: Sonnet finds them, Apply / Skip / Undo on Discord, written to "Σχολή" over CalDAV |
| `esp32/src/news.cpp` (built) | The department site: new and edited posts (to Discord and the calendar check, with the timetable PDF), and the exam schedule for your subjects |
| `esp32/src/home.cpp` (built) | Are you home: looks for your phone's Wi-Fi address on the network (ARP, the iPhone's sync port, a sweep when it moved) |
| `esp32/src/echo.cpp` (built) | What the Echo says and when: Greek wording for listening (times, days, dates in words), your hours, the wake-up alarm, event reminders; sent through the relay's `say.php` |
| `timetable.py` (built) | `manage.py timetable`: your class timetable into its own iCloud calendar (CalDAV, on the PC) |
| `release.py` (built) | `manage.py esp release`: build, sign, upload, watch the board install |
| `esp32/src/store.cpp` | Encrypted flash: secrets, the last message number, the summary queue, counters |
| `esp32/hosttest/` | Tests that run on the PC, without the board: MIME parsing, the pre-filter, JSON |

**PC side**, changes to the existing project:

| File | Purpose |
|---|---|
| `esp_bridge.py` (new) | Finds the board's COM port and talks to it. Urgent items join calls, and email tools are used during calls |
| `server.py` (changed) | Starts the bridge with call-me |
| `brain.py` (new) | The phone conversation layer (part 4) |
| `manage.py` (changed) | `esp provision` (loads the secrets from `.env` onto the board, including the relay secret, `DRAFT_STYLE` and `AI_DAILY_CAP`), `esp status`, `esp inbox`, `esp watch`, `esp mute`/`unmute`/`muted`, `esp draft UID [notes]` |
| `tests/sim_esp_link_test.py` (new) | A fake board on a virtual serial port: urgent-item handling, fallback, email tools |

**Hosting side**, in a new `relay/` folder:

| File | Purpose |
|---|---|
| `relay/public/send.php` (built) | Takes a signed alert from the board and sends it to your DMs with buttons |
| `relay/public/discord.php` (built) | Discord's Interactions Endpoint: checks Discord's signature and your user ID, then queues the button press, slash command or text box |
| `relay/public/poll.php` (built) | The board picks up queued presses here (held open up to 25 s) |
| `relay/app/cron.php` (built) | Runs every minute from the Cron module: the offline watchdog, and registering the slash commands |
| `relay/app/lib.php`, `relay/app/config.example.php` (built) | Shared code: board signatures (HMAC with a nonce), Discord's Ed25519 check, the queue in a locked JSON file, Discord REST calls. The real `config.php` holds the bot token and the board secret, sits outside `www/` and is never committed |
| `relay_link.py` (built) | `manage.py relay upload` sends the code and a fresh `config.php` over SFTP and adds the cron line; `relay check` tests the live relay; `relay config` writes `config.php` for uploading by hand |
| `relay/README.md` (built) | Discord app setup, the Cloudflare tunnel, uploading over SFTP, the cron line, and the board's side of the protocol |
| `tests/sim_relay_test.py` (built, 21 tests pass) | Runs the PHP relay locally against a fake board and fake Discord: delivery, escaping, buttons, text boxes, slash commands, long-poll, wrong-user, bad-signature and replay rejection, Discord outages, the watchdog |

## Build order
1. **Board basics.** Wi-Fi, loading the secrets over USB, encrypted storage, and IMAP IDLE that prints each new email's sender and subject over USB. No AI yet. You can check that it reacts within seconds.
   - **Done 2026-12-04:** flashed over COM4, provisioned, and a test email was reported. Still open: flash encryption (needs your OK, because it burns eFuses), and the test with the PC off.
2. **Sorting.** *(Done 2026-12-04, firmware 0.2.0: 135 host checks pass. Live test: "password changed" → urgent, "free Thursday?" → needs_reply, about 740 tokens per email.)* Haiku sorts each email. `manage.py esp inbox` shows the categories so you can compare them with your own judgement. Nothing is sent yet.
3. **Discord.** *(Done 2026-12-04.)* The relay on your hosting, urgent alerts, the summaries and the buttons.
   - **Board side done 2026-12-04, firmware 0.3.0:** 166 host checks, 20 relay tests and 11 PC tests pass; mute/unmute checked on the real board. **Tested end to end 2026-12-04:** a test email was sorted urgent, the alert arrived in Discord, and Mute sender, Undo and `/status` worked. About 218 KB of memory stays free with Gmail, the relay and Claude connected.
   - For now the summaries are built in code (counts, then one line per email worth a look). Sonnet-written summaries come with step 4. The summary list and the queue live in RAM, so a restart loses what hasn't been sent.
   - Mute and pause: **Mute sender** on an alert (with **Undo**), or `manage.py esp mute|unmute|muted`; muted senders skip the AI and are only counted. `/pause` stops the Haiku calls; VIP senders still alert.
4. **Drafts.** Sonnet drafts are saved in Gmail Drafts.
   - **Built 2026-12-04, firmware 0.4.0:** 285 host checks, 14 PC tests and 21 relay tests pass. **Live:** `esp draft` on a test email saved a reply in Gmail Drafts (832 tokens, about $0.002); 227 KB of memory free afterwards.
   - **Automatic (until firmware 0.9.20):** an email Haiku sorted as "needs reply" got a Sonnet draft at once, except from no-reply addresses or yourself.
   - **Only on request (firmware 0.9.20, 2026-12-11), to save tokens:** a "needs reply" email gets a **Needs a reply** card on Discord with **Draft reply**, **Mute sender** and **Don't reply**; no model call happens until Draft reply is pressed. Draft reply opens a box for optional context ("say Thursday works"); left empty, the draft is written from the email alone. Urgent, job and debt alerts have the same button. After a draft, **Redo** opens the same box and writes a new one; the earlier one stays in Drafts until you delete it. Summaries get **Draft reply** (or **Redo draft**) buttons for up to 5 emails waiting for an answer. From the PC: `manage.py esp draft UID [notes]`.
   - Drafts follow `DRAFT_STYLE` from `.env` (loaded by `esp provision`). Without it they end without a name.
   - The Drafts folder is found by its `\Drafts` flag, so it works whatever language Gmail is in.
   - **Summaries** are written by Sonnet when the AI is on (count line in code, then at most 8 lines). If Sonnet fails, or AI is paused or over budget, the plain code summary goes out.
   - **Daily cap:** $0.50 unless `AI_DAILY_CAP` says otherwise. It is kept in flash and resets at local midnight. When reached, emails are only counted, no drafts or written summary, and Discord gets one notice. `esp status` shows today's spending.
   - Only one Claude API call runs at a time, so the board never holds more than three TLS connections (Gmail, the relay, Claude).
5. **PC link.** Urgent mail becomes a butler call when the PC is on, with Discord as the fallback.
6. **Claude Code tasks** from email, after your yes.
7. **Phone conversations** (part 4), once the Greek number is active.

Steps 1–4 need only the board. Steps 1–6 don't depend on Telnyx.

## What you need to do
1. ~~Tell me the exact board.~~ Done: an ESP32-C6, detected on COM4 and COM5.
2. **Check that USB stays powered with the PC off.** Shut the PC down and see whether the board's LED stays on. If it doesn't, I'll show you the BIOS setting.
3. **Anthropic API key** for the board, from console.anthropic.com, in its own workspace with a monthly limit, and about $5 of credit.
4. **Gmail app password.** Turn on 2-Step Verification, then create the password at myaccount.google.com → App passwords. Paste it into `.env` yourself; I'll never type it anywhere. Once it's loaded onto the board, you can delete it from `.env`.
5. **Discord bot and hosting.** *(2026-12-04: the Discord app and bot exist and their values are in `.env`; the tunnel `website-ii` is Healthy, `relay.intzirtzis.xyz` answers, and the Cloudflared and Cron modules are on. The relay is uploaded (`manage.py relay upload` over SFTP with an SSH key), cron runs it every minute, Discord's Interactions Endpoint is set, a test DM arrived from the relay, and the board is connected.)* Create the bot in Discord's developer portal (I'll guide you) and make a private server with just you and the bot. For the relay's HTTPS address:
   1. In the Cloudflare dashboard, go to Zero Trust → Networks → Tunnels and create a tunnel.
   2. Add the public hostname `relay.intzirtzis.xyz` → `http://localhost:25601`.
   3. Paste the tunnel token into "Website II"'s Cloudflared Tunnel setting in the panel yourself, and turn on the Cloudflared and Cron modules.
6. **Your VIP list** of names or addresses that always count as urgent. Optionally, a few lines on how you write emails, for the drafts.
