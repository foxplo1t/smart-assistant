#include "mail.h"

#include <Arduino.h>
#include <Preferences.h>
#include <WiFiClientSecure.h>
#include <esp_random.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

#include "accounts.h"
#include "body.h"
#include "briefing.h"
#include "budget.h"
#include "claude_api.h"
#include "certs.h"
#include "console.h"
#include "crash.h"
#include "drafts.h"
#include "echo.h"
#include "imap_parse.h"
#include "mime.h"
#include "profile.h"
#include "relay_link.h"
#include "vault.h"
#include "relay_proto.h"
#include "school.h"
#include "smtp.h"
#include "sorter.h"
#include "store.h"
#include "writer.h"

namespace mail {

// The about-me notes with the calendar's schedule section after them (either may be empty).
static std::string withSchedule(const std::string& profile, const std::string& schedule) {
  if (schedule.empty()) return profile;
  return profile.empty() ? schedule : profile + "\n\n" + schedule;
}

static const char* HOST = "imap.gmail.com";
static const uint16_t PORT = 993;
static const uint32_t IDLE_RENEW_MS = 10UL * 60 * 1000;  // re-arm IDLE every 10 min (Gmail limit ~29)
static const uint32_t CMD_TIMEOUT_MS = 20000;
static const uint32_t MAX_CATCH_UP = 100;   // after a long outage, report at most the newest 100
static const size_t MAX_LITERAL = 32 * 1024;
static const size_t MAX_RESPONSE = 64 * 1024;
static const uint32_t FETCH_BYTES = 8192;    // first 8 KB of the text part
static const size_t TEXT_MAX = 6000;         // bytes of clean text sent to Haiku
static const size_t RECENT_MAX = 30;
static const size_t JOBS_MAX = 8;            // draft/send requests waiting (Discord buttons, the PC)
static const size_t SENDABLE_MAX = 20;       // reply drafts the Send button can still send
static const uint32_t CONFIRM_MS = 10UL * 60 * 1000;  // "Yes, send" must follow "Send" within this
static const char* HEADER_FIELDS = "FROM SUBJECT DATE LIST-UNSUBSCRIBE LIST-ID PRECEDENCE MESSAGE-ID REFERENCES REPLY-TO";

enum class State { Off, Connecting, LoggingIn, CatchingUp, Idle, Fetching, Drafting, Sending };
static State state = State::Off;
static uint32_t lastUidSeen = 0;
static bool loginRejected = false;
static std::string rejectedKey;            // API key Anthropic refused (RAM only)
static uint32_t sortedCount = 0;
static long tokInTotal = 0, tokOutTotal = 0;
static std::deque<std::string> recent;     // JSON fields of the last sorted emails
static std::string myAddr;                 // the Gmail address: From of the drafts
static std::string myPass;                 // the app password, for sending (RAM; it's in flash anyway)
static std::string draftsBox;              // Gmail's Drafts folder, found with LIST
static std::string allBox;                 // Gmail's All Mail folder (\All), for conversation history
static uint32_t inboxValidity = 0;         // UIDVALIDITY of INBOX in this session
static bool broken = false;                // a mailbox switch failed: the session must restart
static const size_t HISTORY_MAX = 3;       // earlier messages of a conversation given to Sonnet
static const size_t PAST_MAX = 4;          // earlier emails with the same person, other conversations
static const char* BOARD_MARK = "@mail-board.local>";  // in the Message-ID of every draft the board writes
static const long long DRAFT_EXPIRE_S = 3LL * 24 * 3600;  // an untouched, unsent board draft goes after 3 days
static uint32_t lastExpiryCheck[accounts::MAX] = {0};

// More than one account (accounts.h). The session's own state above (myAddr, draftsBox, ...) is
// for the account `cur`; what has to outlive a session is kept per account here.
static const uint32_t POLL_MS = 5UL * 60 * 1000;            // an extra account is checked this often
static const uint32_t REJECTED_POLL_MS = 30UL * 60 * 1000;  // ... or this, after Gmail refused its password
static const uint32_t FAILED_HOLD_MS = 2UL * 60 * 1000;     // after a failed check, a button waits this long
static int cur = 0;            // the account of this session
static bool multi = false;     // more than one account is set up: cards say which one
static bool handover = false;  // the main session ended so another account could be checked
static std::string sessionErr; // the last problem in this session, for the status
static std::atomic<bool> isSetUp[accounts::MAX];  // which accounts are set up (cached: NVS is slow)
struct Account {
  uint32_t nextAt = 0;     // millis() of the next check (extra accounts)
  uint32_t holdUntil = 0;  // after a failed check, waiting buttons don't force one before this
  uint32_t lastUid = 0;    // the last email handled
  long long checkedAt = 0; // unix time of the last good check
  bool rejected = false;   // Gmail refused the app password
  bool told = false;       // ... and Discord was told
  std::string error;       // why the last check failed ("" = it worked)
};
static Account acct[accounts::MAX];

struct Job {
  bool send = false;  // false: write a draft of inbox email `uid`; true: send draft `token`
  bool tidy = false;  // remove duplicate board drafts from Gmail Drafts
  bool skip = false;  // "Don't reply": remove the board's draft `token`
  uint32_t uid = 0;  // the email's ref (accounts.h)
  std::string notes, token;
  long seq = 0;  // relay event to answer, 0 = asked over USB
  int acct = 0;  // the account whose session does it
};
// A reply draft the board saved, which the Send button may send.
struct Sendable {
  std::string token, to, toName, subject;
  std::string thread;  // Gmail conversation (X-GM-THRID): one board draft per conversation
  std::string msgId;   // the Discord "Reply draft" message (relay id), to edit it later
  std::string askId;   // the open "Send this reply?" message, if any (RAM only)
  long long made = 0;  // when the draft was saved (unix time), for expiry
  uint32_t inboxUid = 0;  // the email it answers: its ref (accounts.h)
  uint32_t draftsValidity = 0, draftUid = 0, armedAt = 0;
  bool armed = false, queued = false;
  int acct = 0;  // the account whose Gmail Drafts holds it
};
static std::mutex jobMu;  // guards jobs and sendables
static std::deque<Job> jobs;
static std::deque<Sendable> sendables;

static drafts::Entry entryOf(const Sendable& s) {
  drafts::Entry e;
  e.to = s.to;
  e.subject = s.subject;
  e.thread = s.thread;
  e.inboxUid = s.inboxUid;
  e.validity = s.draftsValidity;
  e.uid = s.draftUid;
  e.made = s.made;
  e.queued = s.queued;
  e.armed = s.armed;
  return e;
}

// Takes the sendables at `pick` (positions, ascending) out of the list. Caller holds jobMu.
static std::vector<Sendable> takeSendablesLocked(const std::vector<size_t>& pick) {
  std::vector<Sendable> out;
  for (size_t k = pick.size(); k-- > 0;) {
    out.insert(out.begin(), sendables[pick[k]]);
    sendables.erase(sendables.begin() + (long)pick[k]);
  }
  return out;
}

// This session's account's drafts: their entries, and their places in `sendables`. Caller holds jobMu.
static std::vector<size_t> mineLocked(std::vector<drafts::Entry>& es) {
  std::vector<size_t> at;
  es.clear();
  for (size_t i = 0; i < sendables.size(); i++)
    if (sendables[i].acct == cur) {
      at.push_back(i);
      es.push_back(entryOf(sendables[i]));
    }
  return at;
}

// Places in `sendables` (ascending) of the entries picked among mineLocked()'s.
static std::vector<size_t> placesOf(const std::vector<size_t>& at, const std::vector<size_t>& pick) {
  std::vector<size_t> out;
  for (size_t k : pick)
    if (k < at.size()) out.push_back(at[k]);
  std::sort(out.begin(), out.end());
  return out;
}

static WiFiClientSecure tls;
static std::string rx;
static uint32_t tagNo = 0;
static std::string lastTagged;  // "OK ..." / "NO ..." of the last finished command (never holds secrets)

const char* stateName() {
  switch (state) {
    case State::Off: return "off";
    case State::Connecting: return "connecting";
    case State::LoggingIn: return "logging_in";
    case State::CatchingUp: return "catching_up";
    case State::Idle: return "idle";
    case State::Fetching: return "fetching";
    case State::Drafting: return "drafting";
    case State::Sending: return "sending";
  }
  return "?";
}
uint32_t lastUid() { return cur == 0 ? lastUidSeen : acct[0].lastUid; }
bool handedOver() { return handover; }

static void readAccounts() {
  int n = 0;
  for (int a = 0; a < accounts::MAX; a++) {
    isSetUp[a] = store::hasSetting(accounts::userKey(a)) && store::hasSetting(accounts::passKey(a));
    if (isSetUp[a]) n++;
  }
  multi = n > 1;
}

// The extra account to check now. Uses the cached settings, so it's cheap enough to ask every second.
static int dueExtra() {
  std::vector<accounts::Slot> slots(accounts::MAX);
  uint32_t now = millis();
  {
    std::lock_guard<std::mutex> l(jobMu);
    for (const auto& j : jobs)
      if (j.acct > 0 && j.acct < accounts::MAX) slots[j.acct].jobs = true;
  }
  for (int a = 1; a < accounts::MAX; a++) {
    slots[a].configured = isSetUp[a];
    slots[a].nextAt = acct[a].nextAt;
    if ((int32_t)(now - acct[a].holdUntil) < 0) slots[a].jobs = false;
  }
  return accounts::nextDue(slots, now);
}

int dueAccount() { return dueExtra(); }

// Jobs that can't be done (the account's login was refused, or it was removed): answered and dropped.
static void dropJobs(int a, const std::string& why) {
  std::vector<Job> gone;
  {
    std::lock_guard<std::mutex> l(jobMu);
    for (auto it = jobs.begin(); it != jobs.end();) {
      if (it->acct == a) {
        gone.push_back(*it);
        it = jobs.erase(it);
      } else {
        ++it;
      }
    }
    for (auto& d : sendables)
      if (d.acct == a) d.queued = d.armed = false;
  }
  for (const auto& j : gone)
    if (j.seq > 0) relay::notify("k" + std::to_string(j.seq), "Not done", {why}, {}, {"", "", "orange", {}});
}

void settingsChanged() {
  readAccounts();
  for (int a = 0; a < accounts::MAX; a++) {
    acct[a].nextAt = millis();
    acct[a].holdUntil = 0;
    acct[a].rejected = acct[a].told = false;
    acct[a].error.clear();
    if (!isSetUp[a]) dropJobs(a, "That Gmail account is no longer set up on the board.");
  }
}

std::string accountsStatus() {
  std::string out;
  long long now = (long long)time(nullptr);
  for (int a = 1; a < accounts::MAX; a++) {
    if (!isSetUp[a]) continue;
    const Account& x = acct[a];
    const char* st = x.rejected ? "rejected" : !x.error.empty() ? "error" : x.checkedAt ? "ok" : "waiting";
    out += std::string(out.empty() ? "" : ",") + "{\"n\":" + std::to_string(a + 1) + ",\"user\":\"" +
           mime::jsonEscape(mime::maskEmail(store::getSetting(accounts::userKey(a)))) + "\",\"state\":\"" + st +
           "\",\"last_uid\":" + std::to_string(x.lastUid);
    if (x.checkedAt && now > x.checkedAt) out += ",\"checked_s\":" + std::to_string(now - x.checkedAt);
    long left = (long)(int32_t)(x.nextAt - millis());
    out += ",\"next_s\":" + std::to_string(left > 0 ? left / 1000 : 0);
    if (!x.error.empty()) out += ",\"err\":\"" + mime::jsonEscape(mime::truncateUtf8(x.error, 160)) + "\"";
    out += "}";
  }
  return out.empty() ? "" : ",\"accounts\":[" + out + "]";
}

bool quiet() {
  if (state == State::Fetching || state == State::Drafting || state == State::Sending) return false;
  std::lock_guard<std::mutex> l(jobMu);
  return jobs.empty();
}

bool requestDraft(uint32_t uid, const std::string& notes, long seq) {
  int a = accounts::of(uid);
  if (a < 0 || !isSetUp[a]) return false;
  std::lock_guard<std::mutex> l(jobMu);
  if (jobs.size() >= JOBS_MAX) return false;
  Job j;
  j.acct = a;
  j.uid = uid;
  j.notes = notes;
  j.seq = seq;
  jobs.push_back(j);
  return true;
}

// The sendable drafts, kept in flash so Send still works after a restart. Only
// where each draft is: the "armed" state (the first press) never survives one.
static std::string oneLine(std::string s) {
  for (auto& c : s)
    if (c == '\t' || c == '\n' || c == '\r') c = ' ';
  return s;
}

static void saveSendablesLocked() {
  std::string s;
  for (const auto& d : sendables)
    s += oneLine(d.token) + "\t" + oneLine(d.to) + "\t" + oneLine(d.toName) + "\t" + oneLine(d.subject) + "\t" +
         std::to_string(d.inboxUid) + "\t" + std::to_string(d.draftsValidity) + "\t" + std::to_string(d.draftUid) +
         "\t" + oneLine(d.thread) + "\t" + oneLine(d.msgId) + "\t" + std::to_string(d.made) + "\t" +
         std::to_string(d.acct) + "\n";
  Preferences p;
  if (p.begin("mail", false)) {
    std::string sealed = vault::seal(s);
    p.putBytes("sendables", sealed.data(), sealed.size());
    p.end();
  }
}

void begin() {
  readAccounts();
  Preferences p;
  if (!p.begin("mail", true)) return;
  size_t n = p.getBytesLength("sendables");
  std::string raw(n < 24576 ? n : 0, '\0'), s;
  if (!raw.empty()) p.getBytes("sendables", &raw[0], raw.size());
  p.end();
  if (!vault::open(raw, s)) s.clear();
  std::lock_guard<std::mutex> l(jobMu);
  size_t i = 0;
  while (i < s.size()) {
    size_t nl = s.find('\n', i);
    if (nl == std::string::npos) nl = s.size();
    std::vector<std::string> f;
    size_t a = i;
    for (size_t k = i; k <= nl; k++)
      if (k == nl || s[k] == '\t') {
        f.push_back(s.substr(a, k - a));
        a = k + 1;
      }
    if ((f.size() == 7 || f.size() == 9 || f.size() == 10 || f.size() == 11) && f[0].size() == 8) {
      Sendable d;
      d.token = f[0];
      d.to = f[1];
      d.toName = f[2];
      d.subject = f[3];
      d.inboxUid = (uint32_t)strtoul(f[4].c_str(), nullptr, 10);
      d.draftsValidity = (uint32_t)strtoul(f[5].c_str(), nullptr, 10);
      d.draftUid = (uint32_t)strtoul(f[6].c_str(), nullptr, 10);
      if (f.size() >= 9) {
        d.thread = f[7];
        d.msgId = f[8];
      }
      if (f.size() >= 10) d.made = atoll(f[9].c_str());
      if (f.size() == 11) d.acct = atoi(f[10].c_str());
      if (d.draftUid && d.draftsValidity && !d.to.empty() && d.acct >= 0 && d.acct < accounts::MAX)
        sendables.push_back(d);
    }
    i = nl + 1;
  }
  while (sendables.size() > SENDABLE_MAX) sendables.pop_front();
}

static Sendable* findSendableLocked(const std::string& token) {
  for (auto& s : sendables)
    if (s.token == token) return &s;
  return nullptr;
}

bool armSend(const std::string& token, const std::string& askId, SendInfo& info) {
  std::lock_guard<std::mutex> l(jobMu);
  Sendable* s = findSendableLocked(token);
  if (!s) return false;
  info = {s->to, s->toName, s->subject, s->askId != askId ? s->askId : ""};
  s->armed = true;
  s->armedAt = millis();
  s->askId = askId;
  return true;
}

SendAsk requestSend(const std::string& token, long seq, std::string& askId) {
  std::lock_guard<std::mutex> l(jobMu);
  Sendable* s = findSendableLocked(token);
  if (!s || !isSetUp[s->acct]) return SendAsk::Unknown;
  askId = s->askId;
  if (s->queued) return SendAsk::AlreadyQueued;
  if (!s->armed || millis() - s->armedAt > CONFIRM_MS) return SendAsk::NotArmed;
  if (jobs.size() >= JOBS_MAX) return SendAsk::Busy;
  s->queued = true;
  Job j;
  j.send = true;
  j.acct = s->acct;
  j.token = token;
  j.seq = seq;
  jobs.push_back(j);
  return SendAsk::Queued;
}

std::string cancelSend(const std::string& token) {
  std::lock_guard<std::mutex> l(jobMu);
  Sendable* s = findSendableLocked(token);
  if (!s) return "";
  s->armed = false;
  std::string ask = s->askId;
  s->askId.clear();
  return ask;
}

bool requestTidy(long seq) {
  std::lock_guard<std::mutex> l(jobMu);
  std::vector<int> which;
  for (int a = 0; a < accounts::MAX; a++)
    if (isSetUp[a]) which.push_back(a);
  if (which.empty() || jobs.size() + which.size() > JOBS_MAX) return false;
  for (int a : which) {  // one per account: each runs in that account's session
    Job j;
    j.tidy = true;
    j.acct = a;
    j.seq = seq;
    jobs.push_back(j);
  }
  return true;
}

SkipAsk requestSkip(const std::string& token, uint32_t inboxUid, long seq) {
  std::lock_guard<std::mutex> l(jobMu);
  Sendable* s = token.empty() ? nullptr : findSendableLocked(token);
  if (!s && inboxUid)
    for (auto& d : sendables)
      if (d.inboxUid == inboxUid) s = &d;  // the newest one for that email
  if (!s || !isSetUp[s->acct]) return SkipAsk::Unknown;
  if (s->queued) return SkipAsk::Sending;  // being sent or removed already
  if (jobs.size() >= JOBS_MAX) return SkipAsk::Busy;
  s->queued = true;  // Send can't start on it any more
  s->armed = false;
  Job j;
  j.skip = true;
  j.acct = s->acct;
  j.token = s->token;
  j.seq = seq;
  jobs.push_back(j);
  return SkipAsk::Queued;
}

// Jobs waiting for this session's account.
static bool jobsWaiting() {
  std::lock_guard<std::mutex> l(jobMu);
  for (const auto& j : jobs)
    if (j.acct == cur) return true;
  return false;
}
bool lastLoginRejected() { return loginRejected; }

// ---- low-level I/O ---------------------------------------------------------

enum ReadResult { READ_OK = 1, READ_TIMEOUT = 0, READ_CLOSED = -1, READ_ABORT = -2 };

static bool pump() {
  int avail = tls.available();
  if (avail <= 0) return false;
  uint8_t buf[512];
  int n = tls.read(buf, std::min(avail, (int)sizeof(buf)));
  if (n > 0) rx.append((const char*)buf, n);
  return n > 0;
}

static ReadResult waitData(uint32_t start, uint32_t timeoutMs) {
  if (pump()) return READ_OK;
  if (!tls.connected()) return READ_CLOSED;
  if (millis() - start >= timeoutMs) return READ_TIMEOUT;
  console::poll();
  if (console::reconnectRequested) return READ_ABORT;
  delay(10);
  return READ_OK;  // nothing yet, keep waiting
}

static ReadResult readLine(std::string& line, uint32_t timeoutMs) {
  uint32_t start = millis();
  for (;;) {
    size_t nl = rx.find("\r\n");
    if (nl != std::string::npos) {
      line = rx.substr(0, nl);
      rx.erase(0, nl + 2);
      return READ_OK;
    }
    if (rx.size() > MAX_LITERAL * 2) return READ_CLOSED;  // runaway line: give up on the connection
    ReadResult r = waitData(start, timeoutMs);
    if (r != READ_OK) return r;
  }
}

static ReadResult readBytes(std::string& out, size_t n, uint32_t timeoutMs) {
  uint32_t start = millis();
  while (rx.size() < n) {
    ReadResult r = waitData(start, timeoutMs);
    if (r != READ_OK) return r;
  }
  out = rx.substr(0, n);
  rx.erase(0, n);
  return READ_OK;
}

static bool writeRaw(const std::string& s) {
  return tls.write((const uint8_t*)s.data(), s.size()) == s.size();
}

static std::string send(const std::string& cmd) {
  std::string tag = "a" + std::to_string(++tagNo);
  return writeRaw(tag + " " + cmd + "\r\n") ? tag : "";
}

// Read until the tagged reply for `tag`; untagged lines go to onLine.
template <typename F>
static bool waitTagged(const std::string& tag, F onLine, bool& ok) {
  std::string line;
  for (;;) {
    ReadResult r = readLine(line, CMD_TIMEOUT_MS);
    if (r != READ_OK) return false;
    if (imap::isTagged(line, tag, ok)) {
      lastTagged = line.substr(std::min(line.size(), tag.size() + 1));
      return true;
    }
    if (line.compare(0, 5, "* BYE") == 0) return false;
    onLine(line);
  }
}

// A full response: the line plus any {n} literals and the lines after them.
static ReadResult readResponse(std::string line, std::string& out) {
  out.clear();
  for (;;) {
    long lit = imap::literalSize(line);
    out += line;
    if (lit < 0) return READ_OK;
    if ((size_t)lit > MAX_LITERAL || out.size() + (size_t)lit > MAX_RESPONSE) return READ_CLOSED;
    out += "\r\n";
    std::string bytes;
    ReadResult r = readBytes(bytes, (size_t)lit, CMD_TIMEOUT_MS);
    if (r != READ_OK) return r;
    out += bytes;
    r = readLine(line, CMD_TIMEOUT_MS);
    if (r != READ_OK) return r;
  }
}

// ---- mail handling ---------------------------------------------------------

// Report a problem, unless the session is ending because new settings arrived.
static void sessionError(const char* where, const std::string& msg) {
  sessionErr = msg;
  if (!console::reconnectRequested) console::error(where, msg);
}

std::string aiStatusFields() {
  std::string key = store::getSetting("api_key");
  const char* ai = key.empty() ? "no_key" : (key == rejectedKey ? "key_rejected" : "on");
  return std::string(",\"ai\":\"") + ai + "\",\"sorted\":" + std::to_string(sortedCount) +
         ",\"tok_in\":" + std::to_string(tokInTotal) + ",\"tok_out\":" + std::to_string(tokOutTotal);
}

void emitRecent() {
  for (const auto& f : recent) console::emit("{\"evt\":\"inbox_item\"," + f + "}");
  console::emit("{\"evt\":\"inbox_end\",\"count\":" + std::to_string(recent.size()) + "}");
}

static void report(uint32_t uid, const sorter::Email& e, const sorter::Result& r, bool drafted) {
  using mime::jsonEscape;
  using mime::truncateUtf8;
  std::string f = "\"uid\":" + std::to_string(uid) +
                  ",\"from\":\"" + jsonEscape(truncateUtf8(e.fromName, 80)) +
                  "\",\"addr\":\"" + jsonEscape(truncateUtf8(e.fromAddr, 120)) +
                  "\",\"subject\":\"" + jsonEscape(truncateUtf8(e.subject, 200)) +
                  "\",\"date\":\"" + jsonEscape(truncateUtf8(e.date, 60)) +
                  "\",\"cat\":\"" + jsonEscape(r.category) + "\",\"by\":\"" + jsonEscape(r.by) +
                  "\",\"summary\":\"" + jsonEscape(truncateUtf8(r.summary, 300)) +
                  "\",\"lang\":\"" + jsonEscape(r.lang) + "\",\"excerpt\":" + (e.excerpt ? "true" : "false") +
                  ",\"drafted\":" + (drafted ? "true" : "false") +
                  ",\"note\":\"" + jsonEscape(truncateUtf8(r.note, 200)) +
                  "\",\"tok_in\":" + std::to_string(r.tokIn) + ",\"tok_out\":" + std::to_string(r.tokOut);
  if (cur > 0) f += ",\"acct\":" + std::to_string(cur + 1);
  console::emit("{\"evt\":\"mail\"," + f + "}");
  recent.push_back(f);
  while (recent.size() > RECENT_MAX) recent.pop_front();
}

// First FETCH_BYTES of one part, still transfer-encoded.
static bool fetchPart(uint32_t uid, const imap::TextPart& part, std::string& raw) {
  std::string tag = send("UID FETCH " + std::to_string(uid) + " (BODY.PEEK[" + part.section + "]<0." +
                         std::to_string(FETCH_BYTES) + ">)");
  if (tag.empty()) return false;
  bool got = false;
  std::string line, full;
  for (;;) {
    if (readLine(line, CMD_TIMEOUT_MS) != READ_OK) return false;
    bool ok;
    if (imap::isTagged(line, tag, ok)) return ok && got;
    if (line.compare(0, 2, "* ") != 0 || line.find("FETCH") == std::string::npos) continue;
    if (readResponse(line, full) != READ_OK) return false;
    imap::Fetch f;
    if (imap::parseFetch(full, f) && f.uid == uid) {
      raw = f.body;
      got = true;
    }
  }
}

// UIDs in [from, to] that Gmail puts under Promotions or Social.
static bool searchTabs(uint32_t from, uint32_t to, std::vector<uint32_t>& out) {
  std::string tag = send("UID SEARCH UID " + std::to_string(from) + ":" + std::to_string(to) +
                         " X-GM-RAW \"category:promotions OR category:social\"");
  bool ok = false;
  if (tag.empty() || !waitTagged(tag, [&](const std::string& l) {
        std::vector<uint32_t> v;
        if (imap::parseSearch(l, v)) out.insert(out.end(), v.begin(), v.end());
      }, ok))
    return false;
  return true;  // a refused search just means no tab info
}

struct Pending {
  uint32_t uid = 0;
  std::string header, thread;
  imap::TextPart part;
  bool hasPart = false;
};

// UID FETCH of the headers and structure of `range` ("123" or "124:*").
static bool fetchItems(const std::string& range, const std::string& items, std::vector<Pending>& found) {
  std::string tag = send("UID FETCH " + range + " " + items);
  if (tag.empty()) return false;
  std::string line, full;
  for (;;) {
    if (readLine(line, CMD_TIMEOUT_MS) != READ_OK) return false;
    bool ok;
    if (imap::isTagged(line, tag, ok)) {
      if (!ok) sessionError("imap", "fetch failed: " + line.substr(tag.size() + 1));
      return ok;
    }
    if (line.compare(0, 2, "* ") != 0 || line.find("FETCH") == std::string::npos) continue;
    if (readResponse(line, full) != READ_OK) return false;
    imap::Fetch f;
    if (!imap::parseFetch(full, f) || f.uid == 0) continue;
    Pending p;
    p.uid = f.uid;
    p.header = f.header;
    p.thread = f.thread;
    p.hasPart = f.hasBodyStructure && imap::findTextPart(f.bodyStructure, p.part);
    found.push_back(std::move(p));
  }
}

static bool fetchMeta(const std::string& range, std::vector<Pending>& found) {
  return fetchItems(range, std::string("(UID X-GM-THRID BODYSTRUCTURE BODY.PEEK[HEADER.FIELDS (") + HEADER_FIELDS + ")])",
                    found);
}

static std::string uidList(const std::vector<uint32_t>& uids) {
  std::string out;
  for (uint32_t u : uids) out += (out.empty() ? "" : ",") + std::to_string(u);
  return out;
}

static void readHeaders(const Pending& m, sorter::Email& e) {
  mime::parseAddress(mime::headerField(m.header, "From"), e.fromName, e.fromAddr);
  e.subject = mime::decodeHeader(mime::headerField(m.header, "Subject"));
  e.date = mime::decodeHeader(mime::headerField(m.header, "Date"));
}

static void readText(const Pending& m, sorter::Email& e) {
  if (!m.hasPart) return;
  std::string raw;
  if (!fetchPart(m.uid, m.part, raw)) return;
  bool cut = false;
  e.text = body::extract(raw, m.part.encoding, m.part.charset, m.part.html, TEXT_MAX, cut);
  e.excerpt = cut || m.part.size > FETCH_BYTES;
}

static writer::Original original(const Pending& m, const sorter::Email& e) {
  writer::Original o;
  o.fromName = e.fromName;
  o.fromAddr = e.fromAddr;
  o.replyTo = mime::headerField(m.header, "Reply-To");
  o.subject = e.subject;
  o.date = e.date;
  o.messageId = mime::headerField(m.header, "Message-ID");
  o.references = mime::headerField(m.header, "References");
  o.text = e.text;
  o.excerpt = e.excerpt;
  o.thread = m.thread;
  return o;
}

static std::string lower(std::string s) {
  for (auto& c : s) c = (char)tolower((unsigned char)c);
  return s;
}

// Card fields, plus which account it's about when there is more than one.
static std::vector<relayproto::Field> withAccount(std::vector<relayproto::Field> fields) {
  if (multi && !myAddr.empty()) fields.push_back({"Account", myAddr});
  return fields;
}

// ---- drafts ------------------------------------------------------------------

// Find the Drafts folder by its \Drafts flag: its name depends on Gmail's language.
static void findDrafts() {
  std::string found, all;
  std::string tag = send("LIST \"\" \"*\"");
  bool ok = false;
  if (!tag.empty())
    waitTagged(tag, [&](const std::string& l) {
      std::string name;
      if (imap::parseListFlag(l, "\\Drafts", name)) found = name;
      if (imap::parseListFlag(l, "\\All", name)) all = name;
    }, ok);
  draftsBox = found.empty() ? "[Gmail]/Drafts" : found;
  allBox = all;  // empty: no conversation history for the drafts
}

static bool openBox(const char* verb, const std::string& box, uint32_t& validity);

// Back to the inbox, read-only, as the session expects. False: the session must restart.
static bool backToInbox() {
  uint32_t v = 0;
  bool ok = openBox("EXAMINE", "INBOX", v) && v == inboxValidity;
  if (!ok) broken = true;
  return ok;
}

// Delete these drafts (by UID) from Gmail Drafts, then go back to the inbox.
// Only exact UIDs: a draft edited in Gmail gets a new UID, so edits are never
// deleted. done: Gmail confirmed the delete.
static void deleteDrafts(uint32_t validity, const std::vector<uint32_t>& uids, bool& done) {
  done = false;
  if (uids.empty()) return;
  uint32_t v = 0;
  if (openBox("SELECT", draftsBox, v) && v == validity) {
    bool ok = false;
    auto ignore = [](const std::string&) {};
    std::string t = send("UID STORE " + uidList(uids) + " +FLAGS.SILENT (\\Deleted)");
    if (!t.empty() && waitTagged(t, ignore, ok) && ok) {
      t = send("UID EXPUNGE " + uidList(uids));  // only these messages
      done = !t.empty() && waitTagged(t, ignore, ok) && ok;
    }
  }
  backToInbox();
}

// Messages from All Mail (so your own sent replies too) as Earlier entries,
// oldest first. skipThread: leave out this conversation; skipId: leave out this
// Message-ID (the email being answered).
static std::vector<writer::Earlier> readEarlier(std::vector<uint32_t> uids, size_t keep, const std::string& skipThread,
                                                const std::string& skipId) {
  std::vector<writer::Earlier> msgs;
  if (uids.empty()) return msgs;
  std::sort(uids.begin(), uids.end());
  if (uids.size() > keep * 2) uids.erase(uids.begin(), uids.end() - keep * 2);  // newest only
  std::vector<Pending> found;
  if (!fetchMeta(uidList(uids), found)) return msgs;
  std::sort(found.begin(), found.end(), [](const Pending& a, const Pending& b) { return a.uid < b.uid; });
  std::vector<const Pending*> chosen;
  for (const auto& m : found) {
    if (!skipThread.empty() && m.thread == skipThread) continue;
    if (!skipId.empty() && writer::cleanMessageId(mime::headerField(m.header, "Message-ID")) == skipId) continue;
    chosen.push_back(&m);
  }
  if (chosen.size() > keep) chosen.erase(chosen.begin(), chosen.end() - keep);
  for (const Pending* m : chosen) {
    sorter::Email e;
    readHeaders(*m, e);
    readText(*m, e);
    writer::Earlier x;
    x.fromName = e.fromName;
    x.fromAddr = e.fromAddr;
    x.date = e.date;
    x.text = e.text;
    x.mine = lower(e.fromAddr) == lower(myAddr);
    msgs.push_back(x);
  }
  return msgs;
}

static bool searchUids(const std::string& criteria, std::vector<uint32_t>& uids) {
  bool ok = false;
  std::string t = send("UID SEARCH " + criteria);
  return !t.empty() && waitTagged(t, [&](const std::string& l) {
           std::vector<uint32_t> found;
           if (imap::parseSearch(l, found)) uids.insert(uids.end(), found.begin(), found.end());
         }, ok) && ok;
}

// Only plain addresses go into a Gmail search.
static bool searchable(const std::string& addr) {
  if (addr.empty() || addr.size() > 120 || addr.find('@') == std::string::npos) return false;
  for (char c : addr)
    if (!isalnum((unsigned char)c) && !strchr("._%+-@", c)) return false;
  return true;
}

// Context for Sonnet from All Mail: the earlier messages of this conversation,
// and the latest emails with the same person from other conversations (both
// directions, so how you usually write to them). Sets o.history and o.past.
//
// Returns whether you have ever sent mail to `to`, the address the draft goes
// to. Only then do past emails and your about-me notes go into the draft:
// anyone can email you, and a stranger's email could coax Sonnet into putting
// private facts in the reply. It's the reply address that counts, not From:
// a forged From with a Reply-To elsewhere is how a reply would be collected.
static bool gatherContext(writer::Original& o, const std::string& to) {
  bool known = lower(to) == lower(myAddr);
  if (allBox.empty()) return known;
  uint32_t v = 0;
  if (openBox("EXAMINE", allBox, v)) {
    std::string self = writer::cleanMessageId(o.messageId);
    std::vector<uint32_t> uids;
    if (!o.thread.empty() && searchUids("X-GM-THRID " + o.thread + " NOT DRAFT", uids) && uids.size() > 1)
      o.history = writer::formatHistory(readEarlier(uids, HISTORY_MAX, "", self));
    uids.clear();
    if (!known && searchable(to) && searchUids("X-GM-RAW \"in:sent to:" + to + "\"", uids) && !uids.empty())
      known = true;
    uids.clear();
    if (known && searchable(o.fromAddr) && lower(o.fromAddr) != lower(myAddr) &&
        searchUids("X-GM-RAW \"from:" + o.fromAddr + " OR to:" + o.fromAddr + "\" NOT DRAFT", uids))
      o.past = writer::formatHistory(readEarlier(uids, PAST_MAX, o.thread, self), 700, 3000);
  }
  backToInbox();
  return known;
}

// A draft that was replaced or removed: its Discord message loses its buttons.
static void retire(const Sendable& old, bool deleted, const char* why) {
  relay::edit(old.msgId, "Reply draft (replaced)",
              {std::string(why) + (deleted ? " This one was removed from Gmail Drafts."
                                           : " This one may still be in Gmail Drafts.")},
              "grey", true);
  if (!old.askId.empty()) relay::edit(old.askId, "Not sent", {"That draft was replaced."}, "grey", true);
}

// IMAP APPEND into Drafts, flagged \Draft. This is the only write the board makes.
static bool appendDraft(const std::string& msg, std::string& err, uint32_t& boxValidity, uint32_t& newUid) {
  boxValidity = newUid = 0;
  if (draftsBox.empty()) findDrafts();
  std::string box = imap::quote(draftsBox);
  std::string tag = box.empty() ? "" : send("APPEND " + box + " (\\Draft) {" + std::to_string(msg.size()) + "}");
  if (tag.empty()) {
    err = "connection lost";
    return false;
  }
  std::string line;
  for (;;) {  // wait for "+ go ahead"
    if (readLine(line, CMD_TIMEOUT_MS) != READ_OK) {
      err = "connection lost";
      return false;
    }
    bool ok;
    if (imap::isTagged(line, tag, ok)) {
      err = mime::truncateUtf8(line.substr(tag.size() + 1), 120);
      return false;
    }
    if (!line.empty() && line[0] == '+') break;
  }
  if (!writeRaw(msg) || !writeRaw("\r\n")) {
    err = "connection lost";
    return false;
  }
  for (;;) {  // the tagged reply carries [APPENDUID <validity> <uid>]: where the draft now is
    if (readLine(line, CMD_TIMEOUT_MS) != READ_OK) {
      err = "connection lost";
      return false;
    }
    bool ok;
    if (imap::isTagged(line, tag, ok)) {
      if (!ok) err = "Gmail refused it";
      else imap::parseAppendUid(line, boxValidity, newUid);
      return ok;
    }
  }
}

static std::string randomHex(size_t bytes) {
  uint8_t b[16];
  bytes = std::min(bytes, sizeof(b));
  esp_fill_random(b, bytes);
  static const char* H = "0123456789abcdef";
  std::string out;
  for (size_t i = 0; i < bytes; i++) {
    out += H[b[i] >> 4];
    out += H[b[i] & 15];
  }
  return out;
}

// Sonnet writes the reply and it is saved in Gmail Drafts. seq > 0: a Discord
// button asked for it, so the answer goes back there too.
static bool makeDraft(uint32_t uid, writer::Original o, const std::string& notes, long seq, bool automatic) {
  State before = state;
  state = State::Drafting;
  crash::doing("writing a reply draft for email #" + std::to_string(uid));
  std::string to, note, subject = writer::replySubject(o.subject), key = store::getSetting("api_key");
  long tokIn = 0, tokOut = 0;
  bool ok = false;
  std::string body, token, msgId;
  std::vector<Sendable> replaced;
  bool replacedDeleted = false;
  bool known = false;  // you've written to the reply address before (gatherContext)
  if (!writer::replyAddress(o, to)) {
    note = "the sender's address can't be replied to";
  } else if (key.empty()) {
    note = "no API key yet";
  } else if (key == rejectedKey) {
    note = "the API key was rejected";
  } else if (store::hasSetting("paused")) {
    note = "AI work is paused (/resume to start again)";
  } else if (!budget::allowed()) {
    note = "today's AI budget is used up";
  } else {
    known = gatherContext(o, to);
    writer::Draft d = writer::writeDraft(key, o, store::getSetting("style"), notes,
                                         known ? withSchedule(profile::load(), briefing::scheduleNote()) : "");
    tokIn = d.tokIn;
    tokOut = d.tokOut;
    tokInTotal += tokIn;
    tokOutTotal += tokOut;
    budget::add(true, tokIn, tokOut);
    if (d.keyRejected) {
      rejectedKey = key;
      console::error("api", "Anthropic rejected the API key - check ESP_ANTHROPIC_API_KEY, then run esp provision");
    }
    if (!d.ok) {
      note = "Sonnet: " + d.note;
    } else {
      time_t now = time(nullptr);
      body = d.body;
      std::string msg = writer::buildReply(myAddr, to, o, d.body, now > 1700000000 ? now : 0, randomHex(8));
      std::string err;
      uint32_t boxValidity = 0, draftUid = 0;
      ok = appendDraft(msg, err, boxValidity, draftUid);
      if (!ok) note = "Gmail didn't save it: " + err;
      if (ok && draftUid) {
        Sendable s;
        s.token = token = randomHex(4);
        s.thread = o.thread;
        s.made = now > 1700000000 ? (long long)now : 0;
        s.msgId = msgId = seq > 0 ? "k" + std::to_string(seq) : "d" + token;
        s.to = to;
        s.toName = lower(to) == lower(o.fromAddr) ? o.fromName : "";
        s.subject = subject;
        s.inboxUid = uid;
        s.draftsValidity = boxValidity;
        s.draftUid = draftUid;
        s.acct = cur;
        std::lock_guard<std::mutex> l(jobMu);
        // One board draft per conversation: the older ones (same thread, same
        // email, or same person and subject) in this account are replaced, unless being sent.
        std::vector<drafts::Entry> es;
        std::vector<size_t> at = mineLocked(es);
        replaced = takeSendablesLocked(placesOf(at, drafts::replacedBy(es, entryOf(s))));
        if (sendables.size() >= SENDABLE_MAX) sendables.pop_front();
        sendables.push_back(s);
        saveSendablesLocked();
      }
    }
  }
  if (!replaced.empty()) {
    std::vector<drafts::Entry> es;
    for (const auto& r : replaced) es.push_back(entryOf(r));
    replacedDeleted = true;
    for (const auto& g : drafts::byValidity(es)) {
      bool done = false;
      deleteDrafts(g.first, g.second, done);
      if (!done) replacedDeleted = false;
      for (const auto& r : replaced)
        if (r.draftsValidity == g.first) retire(r, done, "A newer draft for this conversation replaced it.");
    }
  }
  using mime::jsonEscape;
  console::emit("{\"evt\":\"draft\",\"uid\":" + std::to_string(uid) + ",\"ok\":" + (ok ? "true" : "false") +
                ",\"auto\":" + (automatic ? "true" : "false") + ",\"to\":\"" + jsonEscape(to) +
                "\",\"subject\":\"" + jsonEscape(mime::truncateUtf8(subject, 200)) + "\",\"note\":\"" +
                jsonEscape(mime::truncateUtf8(note, 200)) + "\",\"tok_in\":" + std::to_string(tokIn) +
                ",\"tok_out\":" + std::to_string(tokOut) + ",\"replaced\":" +
                std::to_string(replaced.size()) + ",\"history\":" + (o.history.empty() ? "false" : "true") +
                ",\"past\":" + (o.past.empty() ? "false" : "true") + ",\"known\":" + (known ? "true" : "false") +
                ",\"blanks\":" + std::to_string(writer::blanks(body).size()) + "}");
  // On Discord: the draft itself, with Send / Redo / Mute. The author line shows
  // who the reply goes to, with their picture.
  std::string name = lower(to) == lower(o.fromAddr) ? o.fromName : "";
  std::string u = std::to_string(uid);
  std::vector<std::string> holes = ok ? writer::blanks(body) : std::vector<std::string>();
  if (ok) {
    relay::rememberSender(uid, o.fromAddr);
    std::vector<std::string> lines = {token.empty()
        ? "Saved in Gmail Drafts. Send it from Gmail (Gmail didn't say where it saved it, so Send can't find it)."
        : "Saved in Gmail Drafts. Edit and send it there, or send it from here exactly as shown."};
    if (!holes.empty()) {
      std::string list;
      for (size_t i = 0; i < holes.size(); i++) list += (i ? ", " : "") + holes[i];
      lines[0] = "Saved in Gmail Drafts, with blanks to fill in: " + list +
                 ". Fill them in Gmail and send it there, or press Redo and say what to put.";
    }
    if (!replaced.empty())
      lines.push_back(replacedDeleted ? "It replaces the earlier draft for this conversation (removed from Drafts)."
                                      : "It replaces the earlier draft for this conversation.");
    std::vector<std::string> used;
    if (!o.history.empty()) used.push_back("this conversation");
    if (!o.past.empty()) used.push_back("past emails with them");
    if (known && profile::size() > 0) used.push_back("your about-me notes");
    if (known && !briefing::scheduleNote().empty()) used.push_back("your calendar");
    if (!used.empty()) {
      std::string u2;
      for (size_t i = 0; i < used.size(); i++) u2 += (i ? (i + 1 == used.size() ? " and " : ", ") : "") + used[i];
      lines.push_back("Context used: " + u2 + ".");
    }
    if (!known)
      lines.push_back("You've never written to " + to +
                      ", so your about-me notes and past emails were left out. Check it says nothing it shouldn't.");
    std::vector<relayproto::Button> buttons;
    if (!token.empty() && holes.empty()) buttons.push_back({"send:" + token, "Send", "primary"});
    buttons.push_back({"ask:draft:" + u, "Redo", holes.empty() ? "secondary" : "primary"});
    if (!o.fromAddr.empty()) buttons.push_back({"mute:" + u, "Mute sender", "secondary"});
    if (!token.empty()) buttons.push_back({"skip:" + token, "Don't reply", "secondary"});
    std::string id = !msgId.empty() ? msgId : seq > 0 ? "k" + std::to_string(seq) : "d" + u;
    relay::notify(id, "Reply draft", lines, buttons,
                  {name, to, "green", withAccount({{"Subject", subject}}), body});
  } else if (seq > 0) {
    relay::notify("k" + std::to_string(seq), "No draft saved", {mime::truncateUtf8(note, 300)}, {},
                  {name, to, "orange", withAccount({{"Subject", subject}})});
  } else if (automatic) {
    // It needs a reply but no draft could be made: say so, with the buttons to try again.
    relay::rememberSender(uid, o.fromAddr);
    std::vector<relayproto::Button> buttons = {{"ask:draft:" + u, "Draft reply", "primary"}};
    if (!o.fromAddr.empty()) buttons.push_back({"mute:" + u, "Mute sender", "secondary"});
    buttons.push_back({"skip:n" + u, "Don't reply", "secondary"});
    relay::notify("n" + u, "Needs a reply", {"No draft was saved: " + mime::truncateUtf8(note, 300)}, buttons,
                  {o.fromName, o.fromAddr, "orange", withAccount({{"Subject", o.subject.empty() ? "(none)" : o.subject}})});
  }
  state = before;
  return ok;
}

// SELECT/EXAMINE a mailbox; validity gets its UIDVALIDITY.
static bool openBox(const char* verb, const std::string& box, uint32_t& validity) {
  validity = 0;
  std::string q = box == "INBOX" ? box : imap::quote(box);
  std::string tag = q.empty() ? "" : send(std::string(verb) + " " + q);
  bool ok = false;
  if (tag.empty() ||
      !waitTagged(tag, [&](const std::string& l) { imap::parseCode(l, "UIDVALIDITY", validity); }, ok))
    return false;
  return ok && validity != 0;
}

// "Yes, send": send the saved draft exactly as it is in Gmail Drafts, then
// delete the draft. Returns false only if the Gmail session must restart.
static bool sendJob(const Job& j, uint32_t inboxValidity) {
  crash::doing("sending a reply (Send button)");
  Sendable sd;
  bool have = false;
  {
    std::lock_guard<std::mutex> l(jobMu);
    if (Sendable* s = findSendableLocked(j.token)) {
      sd = *s;
      have = true;
    }
  }
  auto report = [&](bool sent, bool deleted, const std::string& note) {
    using mime::jsonEscape;
    console::emit("{\"evt\":\"sent\",\"ok\":" + std::string(sent ? "true" : "false") + ",\"to\":\"" +
                  jsonEscape(sd.to) + "\",\"subject\":\"" + jsonEscape(mime::truncateUtf8(sd.subject, 200)) +
                  "\",\"note\":\"" + jsonEscape(mime::truncateUtf8(note, 200)) + "\"}");
    if (j.seq <= 0) return;
    std::vector<std::string> lines;
    if (sent) {
      char when[8] = "";
      time_t now = time(nullptr);
      struct tm t;
      if (now > 1700000000 && localtime_r(&now, &t)) strftime(when, sizeof(when), "%H:%M", &t);
      lines.push_back(std::string("Sent") + (when[0] ? std::string(" at ") + when : "") + ". Gmail put it in Sent Mail.");
      lines.push_back(deleted ? "The draft was removed from Drafts." : "The draft copy is still in Drafts; delete it there.");
    } else {
      lines.push_back(note);
    }
    if (sent && !sd.msgId.empty()) {
      // The draft message itself becomes the record of what was sent; no new message.
      relay::edit(sd.msgId, "Reply sent", lines, "green");
      if (!sd.askId.empty()) relay::edit(sd.askId, "Sent", {"Sent. See the message above."}, "green", true);
      return;
    }
    if (!sent && !sd.askId.empty()) relay::edit(sd.askId, "Not sent", {note}, "grey", true);
    relay::notify("k" + std::to_string(j.seq), sent ? "Reply sent" : "Not sent", lines, {},
                  {sd.toName, sd.to, sent ? "green" : "orange", {{"Subject", sd.subject}}});
  };
  if (!have) {
    report(false, false, "Nothing to send: it was already sent, or it's older than the board's last 20 drafts. Send it from Gmail Drafts.");
    return true;
  }

  State before = state;
  state = State::Sending;
  bool sent = false, deleted = false, connection = true;
  std::string err, msg;
  uint32_t validity = 0;
  if (!openBox("SELECT", draftsBox, validity)) {
    err = "couldn't open Gmail Drafts";
  } else if (validity != sd.draftsValidity) {
    err = "Gmail Drafts changed since the draft was saved. Send it from Gmail.";
  } else {
    std::string tag = send("UID FETCH " + std::to_string(sd.draftUid) + " (UID BODY.PEEK[])");
    std::string line, full;
    if (tag.empty()) connection = false;
    while (connection) {
      if (readLine(line, CMD_TIMEOUT_MS) != READ_OK) {
        connection = false;
        break;
      }
      bool ok;
      if (imap::isTagged(line, tag, ok)) break;
      if (line.compare(0, 2, "* ") != 0 || line.find("FETCH") == std::string::npos) continue;
      if (readResponse(line, full) != READ_OK) {
        connection = false;
        break;
      }
      imap::Fetch f;
      if (imap::parseFetch(full, f) && f.uid == sd.draftUid) msg = f.body;
    }
    if (!connection) {
      err = "the connection to Gmail dropped. Press Send again in a minute.";
    } else if (msg.empty()) {
      // Gmail gives an edited draft a new number, so this also catches edits made in Gmail.
      err = "That draft is no longer in Gmail Drafts as it was: it was sent, deleted or edited there. Send it from Gmail.";
    } else {
      time_t now = time(nullptr);
      if (now > 1700000000) msg = writer::refreshDate(msg, now);
      {
        std::lock_guard<std::mutex> l(claude::lock());  // one extra TLS link at a time
        sent = smtp::send(myAddr, myPass, sd.to, msg, err);
      }
      if (!sent) err = "Gmail didn't send it: " + err;
      if (sent) {
        bool ok = false;
        std::string t = send("UID STORE " + std::to_string(sd.draftUid) + " +FLAGS.SILENT (\\Deleted)");
        if (!t.empty() && waitTagged(t, [](const std::string&) {}, ok) && ok) {
          t = send("UID EXPUNGE " + std::to_string(sd.draftUid));  // only this one message
          deleted = !t.empty() && waitTagged(t, [](const std::string&) {}, ok) && ok;
        }
      }
    }
  }
  {
    std::lock_guard<std::mutex> l(jobMu);
    for (auto it = sendables.begin(); it != sendables.end(); ++it)
      if (it->token == sd.token) {
        if (sent) {
          sendables.erase(it);
          saveSendablesLocked();
        } else {
          it->queued = false;
          it->armed = false;
          it->askId.clear();
        }
        break;
      }
  }
  report(sent, deleted, err);
  state = before;
  // Back to the inbox, read-only, as before.
  uint32_t iv = 0;
  return connection && openBox("EXAMINE", "INBOX", iv) && iv == inboxValidity;
}

// Remove duplicate board drafts from Gmail Drafts: per conversation, only the
// newest draft the board wrote stays. Drafts you wrote yourself are never
// touched (they don't carry the board's Message-ID).
static void tidyJob(const Job& j) {
  crash::doing("tidying Gmail Drafts");
  std::string note;
  size_t kept = 0;
  std::vector<uint32_t> del;
  uint32_t v = 0;
  if (!openBox("SELECT", draftsBox, v)) {
    note = "couldn't open Gmail Drafts";
  } else {
    std::vector<uint32_t> uids;
    bool ok = false;
    std::string t = send("UID SEARCH ALL");
    if (t.empty() || !waitTagged(t, [&](const std::string& l) {
          std::vector<uint32_t> found;
          if (imap::parseSearch(l, found)) uids.insert(uids.end(), found.begin(), found.end());
        }, ok) || !ok) {
      note = "couldn't list Gmail Drafts";
    } else if (!uids.empty()) {
      std::vector<Pending> found;
      if (!fetchItems(uidList(uids), "(UID X-GM-THRID BODY.PEEK[HEADER.FIELDS (MESSAGE-ID TO SUBJECT)])", found)) {
        note = "couldn't read Gmail Drafts";
      } else {
        // A board draft goes if a newer draft (the board's or yours) answers the
        // same conversation. Your own drafts always stay.
        std::vector<drafts::InBox> inBox;
        for (const auto& m : found) {
          drafts::InBox d;
          std::string name;
          d.uid = m.uid;
          d.board = mime::headerField(m.header, "Message-ID").find(BOARD_MARK) != std::string::npos;
          d.thread = m.thread;
          mime::parseAddress(mime::headerField(m.header, "To"), name, d.to);
          d.subject = mime::decodeHeader(mime::headerField(m.header, "Subject"));
          inBox.push_back(d);
        }
        del = drafts::duplicates(inBox, kept);
      }
    }
  }
  bool deleted = false;
  if (!del.empty()) {
    deleteDrafts(v, del, deleted);  // also goes back to the inbox
    if (!deleted) note = "Gmail didn't delete them";
  } else {
    backToInbox();
  }
  // Drafts that are gone can't be sent from Discord any more.
  std::vector<Sendable> gone;
  if (deleted) {
    std::lock_guard<std::mutex> l(jobMu);
    for (auto it = sendables.begin(); it != sendables.end();) {
      if (it->acct == cur && std::find(del.begin(), del.end(), it->draftUid) != del.end() && !it->queued) {
        gone.push_back(*it);
        it = sendables.erase(it);
      } else {
        ++it;
      }
    }
    if (!gone.empty()) saveSendablesLocked();
  }
  for (const auto& g : gone) retire(g, true, "Removed as a duplicate: a newer draft for this conversation is kept.");
  size_t removed = deleted ? del.size() : 0;
  console::emit("{\"evt\":\"tidy\",\"ok\":" + std::string(note.empty() ? "true" : "false") + ",\"removed\":" +
                std::to_string(removed) + ",\"kept\":" + std::to_string(kept) + ",\"note\":\"" +
                mime::jsonEscape(note) + "\"}");
  if (j.seq > 0)
    relay::notify("k" + std::to_string(j.seq) + (cur > 0 ? "-" + std::to_string(cur + 1) : ""),
                  std::string(note.empty() ? "Drafts tidied" : "Drafts not tidied") + (multi ? " (" + myAddr + ")" : ""),
                  {note.empty() ? "Removed " + std::to_string(removed) + " duplicate draft(s); kept " +
                                      std::to_string(kept) + " (the newest per conversation)."
                                : note},
                  {}, {"", "", note.empty() ? "green" : "orange", {}});
}

// "Don't reply": remove the board's draft and mark its Discord message, with a
// button in case you change your mind.
static void skipJob(const Job& j) {
  crash::doing("removing a draft (Don't reply)");
  Sendable sd;
  bool have = false;
  {
    std::lock_guard<std::mutex> l(jobMu);
    for (auto it = sendables.begin(); it != sendables.end(); ++it)
      if (it->token == j.token) {
        sd = *it;
        sendables.erase(it);
        saveSendablesLocked();
        have = true;
        break;
      }
  }
  if (!have) return;
  bool deleted = false;
  deleteDrafts(sd.draftsValidity, {sd.draftUid}, deleted);  // also goes back to the inbox
  std::string u = std::to_string(sd.inboxUid);
  relay::edit(sd.msgId, "Not replying",
              {deleted ? "You chose not to answer. The draft was removed from Gmail Drafts."
                       : "You chose not to answer. The draft may still be in Gmail Drafts; delete it there."},
              "grey", true, {{"ask:draft:" + u, "Draft a reply after all", "secondary"}});
  if (!sd.askId.empty()) relay::edit(sd.askId, "Not sent", {"You chose not to answer."}, "grey", true);
  console::emit("{\"evt\":\"noreply\",\"uid\":" + u + ",\"to\":\"" + mime::jsonEscape(sd.to) +
                "\",\"deleted\":" + (deleted ? "true" : "false") + "}");
}

// Board drafts nobody touched or sent for 3 days are removed (exact UID only:
// a draft you edited in Gmail has a new UID and is never removed).
static void expireDrafts() {
  crash::doing("removing expired drafts");
  lastExpiryCheck[cur] = millis();
  long long now = (long long)time(nullptr);
  std::vector<Sendable> old;
  {
    std::lock_guard<std::mutex> l(jobMu);
    std::vector<drafts::Entry> es;
    std::vector<size_t> at = mineLocked(es);
    old = takeSendablesLocked(placesOf(at, drafts::expired(es, now, DRAFT_EXPIRE_S)));
    if (!old.empty()) saveSendablesLocked();
  }
  if (old.empty()) return;
  std::vector<drafts::Entry> es;
  for (const auto& o : old) es.push_back(entryOf(o));
  bool done = true;
  for (const auto& g : drafts::byValidity(es)) {  // every group, so none is forgotten in Gmail
    bool ok = false;
    deleteDrafts(g.first, g.second, ok);
    if (!ok) done = false;
    for (const auto& o : old)
      if (o.draftsValidity == g.first)
        relay::edit(o.msgId, "Reply draft (expired)",
                    {ok ? "Not sent within 3 days, so it was removed from Gmail Drafts." : "Not sent within 3 days."},
                    "grey", true);
  }
  console::emit("{\"evt\":\"expired\",\"count\":" + std::to_string(old.size()) + ",\"ok\":" + (done ? "true" : "false") + "}");
}

// Drafts, sends and tidying asked for from Discord or the PC, one at a time.
static bool runJobs(uint32_t inboxValidity) {
  for (;;) {
    Job j;
    {
      std::lock_guard<std::mutex> l(jobMu);
      auto it = std::find_if(jobs.begin(), jobs.end(), [](const Job& x) { return x.acct == cur; });
      if (it == jobs.end()) return true;
      j = *it;
      jobs.erase(it);
    }
    if (j.send) {
      if (!sendJob(j, inboxValidity)) return false;
      continue;
    }
    if (j.tidy) {
      tidyJob(j);
      if (broken) return false;
      continue;
    }
    if (j.skip) {
      skipJob(j);
      if (broken) return false;
      continue;
    }
    uint32_t imapUid = accounts::uidOf(j.uid);
    std::vector<Pending> found;
    if (!fetchMeta(std::to_string(imapUid), found)) {
      if (j.seq > 0) relay::notify("k" + std::to_string(j.seq), "No draft saved",
                                   {"The connection to Gmail dropped. Press the button again in a minute."});
      return false;
    }
    const Pending* m = nullptr;
    for (const auto& p : found)
      if (p.uid == imapUid) m = &p;
    if (!m) {
      console::emit("{\"evt\":\"draft\",\"uid\":" + std::to_string(j.uid) +
                    ",\"ok\":false,\"auto\":false,\"note\":\"no email with that number in the inbox\"}");
      if (j.seq > 0) relay::notify("k" + std::to_string(j.seq), "No draft saved",
                                   {"That email is no longer in the inbox."});
      continue;
    }
    sorter::Email e;
    readHeaders(*m, e);
    readText(*m, e);
    makeDraft(j.uid, original(*m, e), j.notes, j.seq, false);
    if (broken) return false;
  }
}

// ---- sorting -----------------------------------------------------------------

static void handleOne(const Pending& m, bool inPromoTab) {
  const uint32_t id = accounts::ref(cur, m.uid);  // what Discord and the PC know it by
  crash::doing("sorting email #" + std::to_string(id));
  sorter::Email e;
  readHeaders(m, e);

  sorter::Result r;
  bool muted = relayproto::listHas(store::getSetting("muted"), e.fromAddr);
  bool vip = !muted && sorter::isVip(store::getSetting("vip"), e.fromName, e.fromAddr);
  std::string filtered = muted ? "muted sender" : (vip ? "" : sorter::prefilter(m.header, inPromoTab));
  std::string key = store::getSetting("api_key");
  if (!filtered.empty()) {
    r.category = "bulk";
    r.by = "filter";
    r.note = filtered;
  } else if (store::hasSetting("paused")) {
    r.note = "AI work is paused";
  } else if (key.empty()) {
    r.note = "no API key yet";
  } else if (key == rejectedKey) {
    r.note = "the API key was rejected";
  } else if (!budget::allowed()) {
    r.note = "today's AI budget is used up";
  } else {
    readText(m, e);
    r = sorter::classify(key, e);
    tokInTotal += r.tokIn;
    tokOutTotal += r.tokOut;
    budget::add(false, r.tokIn, r.tokOut);
    if (r.ok) sortedCount++;
    if (r.keyRejected) {
      rejectedKey = key;
      console::error("api", "Anthropic rejected the API key - check ESP_ANTHROPIC_API_KEY, then run esp provision");
    } else if (!r.ok) {
      console::error("api", r.note);
    }
  }

  // "needs reply": no draft yet, to save tokens. Discord gets a Draft reply button, which opens a
  // box for optional context; Sonnet writes the draft only then. Urgent, job and debt emails have
  // their own alert with the same button. Never for no-reply senders or yourself.
  const bool drafted = false;
  if (r.ok && r.category == "needs_reply" && !vip && !muted && !r.job && !r.debt) {
    writer::Original o = original(m, e);
    std::string to;
    if (writer::replyAddress(o, to) && !writer::looksNoReply(to) && lower(to) != lower(myAddr)) {
      std::string u = std::to_string(id);
      relay::rememberSender(id, o.fromAddr);
      std::vector<std::string> lines;
      if (!r.summary.empty()) lines.push_back(r.summary);
      lines.push_back("Press Draft reply to have one written; you can add context first, or leave it empty.");
      relay::notify("n" + u, "Needs a reply", lines,
                    {{"ask:draft:" + u, "Draft reply", "primary"},
                     {"mute:" + u, "Mute sender", "secondary"},
                     {"skip:n" + u, "Don't reply", "secondary"}},
                    {e.fromName, e.fromAddr, "blue", withAccount({{"Subject", e.subject.empty() ? "(none)" : e.subject}})});
    }
  }
  if (vip) {
    r.category = "urgent";
    r.by = r.by == "haiku" ? "vip+haiku" : "vip";
  }
  report(id, e, r, drafted);
  relay::noteEmail(id, e.fromName, e.fromAddr, e.subject, r.category, r.summary, vip, drafted, multi ? myAddr : "",
                   r.ok && r.job && !muted, r.ok && r.debt);
  // Read out on the Echo when you're home (echo.h); never debt or legal emails, which others may hear.
  if (!muted && r.category == "urgent" && !(r.ok && r.debt)) {
    std::string who = e.fromName.empty() ? e.fromAddr.substr(0, e.fromAddr.find('@')) : e.fromName;
    echo::say("urgent email", echo::emailParts(who, r.summary.empty() ? e.subject : r.summary));
  }

  // University email (also eLearning notices): may move, cancel or add a class. Checked in the relay task.
  if (!muted && school::fromSchool(e.fromAddr)) {
    if (e.text.empty()) readText(m, e);
    school::offer({e.fromName, e.fromAddr, e.subject, e.date, e.text});
  } else if (!muted && r.ok && r.calendar && r.category != "noise") {
    // Any other email Haiku saw a date in (a booking, an appointment, a deadline): Sonnet may
    // propose an event for "Σπίτι" or "Εργασία", again only after Apply.
    school::Mail sm{e.fromName, e.fromAddr, e.subject, e.date, e.text};
    sm.personal = true;
    school::offer(sm);
  }
}

// An email the board restarted on twice: report it without the AI.
static void skipOne(const Pending& m) {
  sorter::Email e;
  readHeaders(m, e);
  sorter::Result r;
  r.note = "skipped: the board restarted twice while handling it";
  const uint32_t id = accounts::ref(cur, m.uid);
  report(id, e, r, false);
  relay::noteEmail(id, e.fromName, e.fromAddr, e.subject, "unsorted", "", false, false, multi ? myAddr : "");
  std::string u = std::to_string(id);
  std::vector<relayproto::Button> buttons;
  if (!e.fromAddr.empty()) {
    buttons.push_back({"ask:draft:" + u, "Draft reply", "primary"});
    buttons.push_back({"skip:x" + u, "Don't reply", "secondary"});
  }
  relay::notify("x" + u, "Email skipped",
                {"The board restarted twice while handling this email, so it left it alone.",
                 "Press Draft reply if it needs an answer."},
                buttons, {e.fromName, e.fromAddr, "orange", withAccount({{"Subject", e.subject.empty() ? "(none)" : e.subject}})});
}

// Fetch every message with UID > lastUidSeen, then sort and report them in order.
// Repeats (a few times) for mail that arrived while it was busy.
static bool fetchNew(uint32_t uidValidity) {
  for (int round = 0; round < 5; round++) {
    state = State::Fetching;
    crash::doing("fetching new mail from Gmail");
    std::vector<Pending> found;
    if (!fetchMeta(std::to_string(lastUidSeen + 1) + ":*", found)) return false;
    // "N:*" always returns the newest message even when it's older than N.
    found.erase(std::remove_if(found.begin(), found.end(), [](const Pending& p) { return p.uid <= lastUidSeen; }),
                found.end());
    if (found.empty()) return true;
    std::sort(found.begin(), found.end(), [](const Pending& a, const Pending& b) { return a.uid < b.uid; });

    std::vector<uint32_t> tabs;
    if (!searchTabs(found.front().uid, found.back().uid, tabs)) return false;
    for (const auto& m : found) {
      // Crash-loop guard: if the board died twice while on this email, leave it alone.
      if (store::beginAttempt(accounts::ref(cur, m.uid)) > 2) skipOne(m);
      else handleOne(m, std::find(tabs.begin(), tabs.end(), m.uid) != tabs.end());
      store::endAttempt();
      lastUidSeen = acct[cur].lastUid = m.uid;
      store::savePosition(cur, uidValidity, lastUidSeen);
      if (broken) return false;  // a mailbox switch failed mid-way: the place is saved, reconnect
      if (console::reconnectRequested) return false;
    }
  }
  return true;
}

// IDLE until new mail arrives or it's time to re-arm. Returns false on failure.
static bool idleOnce(bool& newMail) {
  newMail = false;
  std::string tag = send("IDLE");
  if (tag.empty()) return false;
  std::string line;
  for (;;) {  // wait for "+ idling"
    if (readLine(line, CMD_TIMEOUT_MS) != READ_OK) return false;
    uint32_t n;
    if (imap::parseExists(line, n)) newMail = true;
    bool ok;
    if (imap::isTagged(line, tag, ok)) return false;  // IDLE refused
    if (!line.empty() && line[0] == '+') break;
  }
  state = State::Idle;
  crash::doing("waiting for new mail");
  uint32_t start = millis();
  while (!newMail && !jobsWaiting() && dueExtra() < 0 && millis() - start < IDLE_RENEW_MS) {
    ReadResult r = readLine(line, 1000);
    if (r == READ_TIMEOUT) continue;
    if (r != READ_OK) return false;
    uint32_t n;
    if (imap::parseExists(line, n)) newMail = true;
    else if (line.compare(0, 5, "* BYE") == 0) return false;
  }
  if (!writeRaw("DONE\r\n")) return false;
  bool ok = false;
  if (!waitTagged(tag, [&](const std::string& l) { uint32_t n; if (imap::parseExists(l, n)) newMail = true; }, ok))
    return false;
  return ok;
}

// Gmail refused an extra account's app password: say so on Discord once, and answer its buttons.
static void loginRefused(int a, const std::string& user, const std::string& why) {
  acct[a].rejected = true;
  acct[a].nextAt = millis() + REJECTED_POLL_MS;
  std::string n = std::to_string(a + 1);
  dropJobs(a, "Gmail refused the login for " + user + ", so it couldn't be done.");
  if (acct[a].told) return;
  acct[a].told = true;
  relay::notify("g" + n, "Gmail login refused",
                {"Gmail refused the app password for " + user + " (" + mime::truncateUtf8(why, 120) + ").",
                 "Make a new app password for that account at myaccount.google.com/apppasswords, put it in .env as "
                 "GMAIL_APP_PASSWORD_" + n + ", then run: python manage.py esp provision",
                 "The board tries again every 30 minutes."},
                {}, {"", "", "orange", {}});
}

void runSession(int account) {
  if (account < 0 || account >= accounts::MAX) return;
  cur = account;
  handover = false;
  readAccounts();
  const bool poll = account > 0;  // an extra account: check, then hand the connection back
  const std::string user = store::getSetting(accounts::userKey(account));
  const std::string pass = store::getSetting(accounts::passKey(account));
  if (poll) acct[account].nextAt = millis() + POLL_MS;  // the next check, however this one goes
  bool checked = false;  // an extra account's check went all the way through
  sessionErr.clear();
  loginRejected = false;
  myAddr = user;
  myPass = pass;
  draftsBox.clear();
  allBox.clear();
  broken = false;
  rx.clear();
  state = State::Connecting;
  tls.stop();
  if (user.empty() || pass.empty()) {
    state = State::Off;
    return;
  }
  tls.setCACert(TRUSTED_ROOTS);
  tls.setHandshakeTimeout(30);
  if (!tls.connect(HOST, PORT)) {
    char err[120] = {0};
    tls.lastError(err, sizeof(err));
    sessionError("imap", std::string("TLS connection to Gmail failed: ") + err);
    goto done;
  }

  {
    std::string line;
    if (readLine(line, CMD_TIMEOUT_MS) != READ_OK || line.compare(0, 4, "* OK") != 0) {
      sessionError("imap", "no greeting from Gmail");
      goto done;
    }
  }

  {
    state = State::LoggingIn;
    crash::doing("logging in to Gmail");
    bool ok = false;
    std::string qu = imap::quote(user), qp = imap::quote(pass);
    if (qu.empty() || qp.empty()) {
      sessionError("imap", "the Gmail address or app password contains a line break");
      goto done;
    }
    std::string tag = send("LOGIN " + qu + " " + qp);  // never logged
    if (tag.empty() || !waitTagged(tag, [](const std::string&) {}, ok)) {
      sessionError("imap", "connection lost during login");
      goto done;
    }
    if (!ok) {
      // Gmail's reason, e.g. "NO [AUTHENTICATIONFAILED] Invalid credentials (Failure)".
      std::string why = mime::truncateUtf8(lastTagged, 160);
      if (why.find("simultaneous") != std::string::npos || why.find("UNAVAILABLE") != std::string::npos ||
          why.find("Too many") != std::string::npos) {
        // Not the password: connections left open by restarts; Gmail drops them within ~30 min.
        sessionError("login", "Gmail refused for now (" + why + "); retrying");
      } else {
        sessionError("login", "Gmail rejected the login for " + mime::maskEmail(user) + " (" + why +
                                  ") - check the address and app password");
        if (poll) loginRefused(account, user, why);
        else loginRejected = true;
      }
      goto done;
    }
    acct[account].rejected = acct[account].told = false;
  }

  {
    bool ok = false;
    uint32_t uidValidity = 0, uidNext = 0;
    std::string tag = send("EXAMINE INBOX");  // read-only: nothing in the mailbox can change
    if (tag.empty() ||
        !waitTagged(tag, [&](const std::string& l) {
          imap::parseCode(l, "UIDVALIDITY", uidValidity);
          imap::parseCode(l, "UIDNEXT", uidNext);
        }, ok) || !ok) {
      sessionError("imap", "could not open the inbox");
      goto done;
    }
    inboxValidity = uidValidity;

    state = State::CatchingUp;
    uint32_t savedValidity, savedLast;
    store::loadPosition(account, savedValidity, savedLast);
    uint32_t newest = uidNext > 0 ? uidNext - 1 : 0;
    if (savedValidity != uidValidity || savedLast == 0 || savedLast > newest) {
      // First run, or Gmail renumbered the mailbox: start from now, don't replay old mail.
      lastUidSeen = acct[account].lastUid = newest;
      store::savePosition(account, uidValidity, lastUidSeen);
      console::emit("{\"evt\":\"position\",\"reset\":true,\"last_uid\":" + std::to_string(lastUidSeen) +
                    ",\"acct\":" + std::to_string(account + 1) + "}");
    } else {
      lastUidSeen = acct[account].lastUid = savedLast;
      if (newest - lastUidSeen > MAX_CATCH_UP) {
        console::log("missed " + std::to_string(newest - lastUidSeen - MAX_CATCH_UP) +
                     " older emails while offline; reporting the newest " + std::to_string(MAX_CATCH_UP));
        lastUidSeen = newest - MAX_CATCH_UP;
      }
      if (newest > lastUidSeen && !fetchNew(uidValidity)) goto done;
    }

    findDrafts();
    if (poll) {
      // An extra account: the buttons waiting on it, old drafts, then the connection goes back.
      if (!runJobs(uidValidity)) goto done;
      if (millis() - lastExpiryCheck[account] > 3600UL * 1000 || lastExpiryCheck[account] == 0) {
        expireDrafts();
        if (broken) goto done;
      }
      checked = true;
      console::emit("{\"evt\":\"imap\",\"state\":\"checked\",\"acct\":" + std::to_string(account + 1) +
                    ",\"user\":\"" + mime::jsonEscape(mime::maskEmail(user)) + "\"}");
      goto done;
    }

    console::emit("{\"evt\":\"imap\",\"state\":\"idle\",\"user\":\"" + mime::jsonEscape(mime::maskEmail(user)) + "\"}");
    for (;;) {
      bool newMail = false;
      if (!idleOnce(newMail)) break;
      if (newMail && !fetchNew(uidValidity)) break;
      if (jobsWaiting() && (!runJobs(uidValidity) || !fetchNew(uidValidity))) break;
      if (millis() - lastExpiryCheck[0] > 3600UL * 1000 || lastExpiryCheck[0] == 0) {
        expireDrafts();
        if (broken) break;
      }
      if (dueExtra() > 0) {  // another account's turn: log out cleanly, back right after
        handover = true;
        break;
      }
    }
  }

done:
  if (!console::reconnectRequested && tls.connected()) writeRaw("z LOGOUT\r\n");
  tls.stop();
  state = State::Off;
  if (poll) {
    Account& x = acct[account];
    if (checked) {
      x.error.clear();
      x.holdUntil = 0;
      time_t now = time(nullptr);
      x.checkedAt = now > 1700000000 ? (long long)now : 0;
    } else {
      x.error = sessionErr.empty() ? "the connection to Gmail dropped" : sessionErr;
      x.holdUntil = millis() + FAILED_HOLD_MS;  // waiting buttons don't force a retry right away
    }
  }
}

}  // namespace mail
