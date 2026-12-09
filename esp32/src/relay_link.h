// The board's link to the Discord relay on the hosting (relay/README.md).
//
// A background task that:
//   - sends urgent alerts and the 09:00 / 18:00 summaries to send.php,
//     holding them in a queue while the relay can't be reached;
//   - long-polls poll.php for button presses, text boxes and slash commands
//     ("Draft reply", "Redo with notes", "Mute sender", "Undo", /pause, /resume,
//     /tidy, /update, /briefing)
//     and acts on them (drafts are handed to the mail loop: mail::requestDraft).
// The summaries are written by Sonnet when the AI is on, else built in code.
// The morning briefing (briefing.h) runs in this task too.
#pragma once
#include <stdint.h>

#include <string>
#include <vector>

#include "relay_proto.h"

namespace relay {

// Start the background task (once, from setup()).
void begin();

// Called by the mail code after each email is reported. uid: the email's ref (accounts.h).
// job: a job or paid-work offer; posted at once (green) even when it isn't urgent.
// debt: about a debt, loan, guarantee or legal claim; posted at once (red), never read on the Echo.
// drafted: a reply draft was saved in Gmail. account: the address it came to, shown on the alert
// when more than one Gmail account is checked ("" = don't show).
void noteEmail(uint32_t uid, const std::string& fromName, const std::string& addr, const std::string& subject,
               const std::string& category, const std::string& summary, bool vip, bool drafted,
               const std::string& account = "", bool job = false, bool debt = false);

// Queue a Discord message (dropped if the relay isn't set up). A message id
// that is already waiting isn't queued twice.
void notify(const std::string& id, const std::string& title, const std::vector<std::string>& lines,
            const std::vector<relayproto::Button>& buttons = {}, const relayproto::Extra& extra = {});

// Queue an announcement for the Echo (say.php; body from echo::body). Dropped if it can't be said
// within 9 minutes.
void say(const std::string& id, const std::string& body);

// Ask for a phone call with a short spoken alert, for alerts that can't wait. The relay only
// keeps it (call.php); the PC's call server collects it and phones the owner, so there is no
// call while the PC is off, and Discord says so under the alert. Dropped after 9 minutes.
void call(const std::string& id, const std::string& text);

// Change a message sent earlier with notify() (same id): new title, lines,
// color and buttons (none = the buttons go away). Sender, fields and the quote
// stay unless dropQuote. Does nothing if the relay no longer knows the message.
void edit(const std::string& id, const std::string& title, const std::vector<std::string>& lines,
          const std::string& color, bool dropQuote = false, const std::vector<relayproto::Button>& buttons = {});

// Remember which address an inbox email came from, for its "Mute sender" button.
void rememberSender(uint32_t uid, const std::string& addr);

// The emails waiting for the next summary (a copy), for the morning briefing.
std::vector<relayproto::DigestItem> digestSnapshot();

// The relay's https base address (settings, or the default).
std::string baseUrl();

// Extra STATUS fields: ,"relay":"off|waiting|ok|unreachable|rejected","outbox":N,"paused":bool,"muted":N
std::string statusFields();

}  // namespace relay
