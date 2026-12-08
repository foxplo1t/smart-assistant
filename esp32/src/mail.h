// Gmail over IMAP: connect, wait with IDLE, sort and report each new email. Up to three accounts
// (accounts.h): the main one with IDLE, the others checked every few minutes, one at a time.
#pragma once
#include <stdint.h>

#include <string>

namespace mail {

// Runs one Gmail session for `account` (0 = the main one). The main session keeps running while
// healthy (servicing USB too) and returns when the connection drops, a reconnect is requested, or
// another account is due for a check (handedOver()). Another account's session checks for new mail,
// does the jobs waiting on it, and returns.
void runSession(int account);
// The last main session ended on purpose, so another account could be checked: no back-off.
bool handedOver();
// The extra account to check now (1..), or -1 if none is due.
int dueAccount();
// The settings changed (esp provision): read which accounts are set up and check them all soon.
void settingsChanged();

// Load what must survive a restart (the drafts Send can still send). Call once from setup().
void begin();

const char* stateName();
// Nothing in hand that a restart would lose: not fetching, drafting or sending, and no queued jobs.
bool quiet();
uint32_t lastUid();         // of the main account
bool lastLoginRejected();  // Gmail said the main account's password was wrong: back off longer
// Extra STATUS fields about the other accounts: ,"accounts":[{"n":2,"user":"a***@gmail.com",...}]
std::string accountsStatus();

// Extra STATUS fields about sorting: ,"ai":"on|no_key|key_rejected","sorted":N,...
std::string aiStatusFields();

// Ask for a reply draft of the inbox email `uid` (its ref, accounts.h). notes: what to say (may be
// empty). seq: the relay event to answer on Discord, 0 if asked over USB.
// Safe from any task; the mail loop does the work between IDLEs. False if too
// many are waiting.
bool requestDraft(uint32_t uid, const std::string& notes, long seq);

// The Send button on a reply draft, in two presses: armSend() for "Send"
// (true and the details for the "Send this reply?" question, false if the
// board doesn't know that draft), then requestSend() for "Yes, send" within 10
// minutes. The mail loop then sends the draft exactly as saved in Gmail Drafts,
// only to the person it answers, and deletes the draft. Safe from any task.
// askId: the relay id of the "Send this reply?" message, so it can be edited
// once answered. prevAsk: an older open question for the same draft (to retire).
struct SendInfo {
  std::string to, name, subject, prevAsk;
};
bool armSend(const std::string& token, const std::string& askId, SendInfo& info);
enum class SendAsk { Queued, Unknown, NotArmed, AlreadyQueued, Busy };
SendAsk requestSend(const std::string& token, long seq, std::string& askId);
// Returns the open question's relay id ("" if none).
std::string cancelSend(const std::string& token);

// Remove duplicate board drafts from Gmail Drafts, in every account (the newest per conversation
// stays; your own drafts are never touched). seq: relay event to answer.
bool requestTidy(long seq);

// "Don't reply": the board's unsent draft for that email goes from Gmail Drafts
// (exact UID only, so a draft you edited in Gmail stays) and its Discord message
// is marked. Finds the draft by token, or else by the inbox email's uid.
// Unknown: no such draft (already sent, replaced or expired). Safe from any task.
enum class SkipAsk { Queued, Unknown, Sending, Busy };
SkipAsk requestSkip(const std::string& token, uint32_t inboxUid, long seq);

// Re-send the last (up to 30) sorted emails as inbox_item events, then inbox_end.
void emitRecent();

}  // namespace mail
