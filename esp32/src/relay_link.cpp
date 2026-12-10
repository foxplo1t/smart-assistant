#include "relay_link.h"

#include <Arduino.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_random.h>
#include <sodium.h>
#include <stdlib.h>
#include <time.h>

#include <algorithm>
#include <deque>
#include <mutex>
#include <vector>

#include "briefing.h"
#include "budget.h"
#include "certs.h"
#include "console.h"
#include "crash.h"
#include "echo.h"
#include "guard.h"
#include "json_lite.h"
#include "mail.h"
#include "mime.h"
#include "relay_proto.h"
#include "news.h"
#include "health.h"
#include "school.h"
#include "sha256.h"
#include "ota.h"
#include "store.h"
#include "vault.h"
#include "writer.h"

namespace relay {

static const char* DEFAULT_URL = "https://relay.intzirtzis.xyz/relay";
static const char* NS = "relay";             // NVS: last summary slot
static const size_t OUTBOX_MAX = 30;         // messages held while the relay is down
static const size_t DIGEST_MAX = 100;        // emails remembered for the next summary
static const size_t SENDERS_MAX = 60;        // uid -> address, for "Mute sender"
static const size_t SUMMARY_LINES = 8;
static const size_t REDO_BUTTONS = 5;        // "Redo draft" buttons under a summary (Discord allows 5)
static const int POLL_WAIT_S = 20;           // long poll; alerts wait at most this long
static const uint32_t REJECTED_WAIT_MS = 5UL * 60 * 1000;
static const uint32_t MAX_BACKOFF_MS = 5UL * 60 * 1000;
static const long PRESS_MAX_AGE_S = 15 * 60;    // a press queued longer than this is ignored
static const size_t SEEN_MAX = 100;             // Discord interaction ids already acted on
static const uint32_t FORGERY_NOTICE_MS = 60UL * 60 * 1000;

struct Out {
  std::string id, body;
  const char* endpoint = "send";  // or "say": the Echo (echo.h)
  uint32_t until = 0;              // say: millis() after which it's too late to say
};
struct Sender {
  uint32_t uid;
  std::string addr;
};

static std::mutex mu;  // guards everything below
static std::deque<Out> outbox;
static std::vector<relayproto::DigestItem> digest;
static std::deque<Sender> senders;
static const char* linkState = "off";

static WiFiClientSecure* tls = nullptr;
static HTTPClient* http = nullptr;
static const char* pressCheck = "untested";  // Ed25519 self-test: ok | broken
static std::deque<std::string> seen;          // relay task only
static uint32_t lastForgeryNotice = 0;
static bool warnedNoKey = false;

// ---- small helpers ----------------------------------------------------------

static bool timeOk() { return time(nullptr) > 1700000000; }

static void setState(const char* s) {
  std::lock_guard<std::mutex> l(mu);
  linkState = s;
}

static bool configured() { return !store::getSetting("relay_secret").empty(); }

static void enqueueLocked(const std::string& id, const std::string& body, const char* endpoint = "send",
                          uint32_t until = 0) {
  for (const auto& o : outbox)
    if (o.id == id) return;  // already waiting
  if (outbox.size() >= OUTBOX_MAX) outbox.pop_front();
  outbox.push_back({id, body, endpoint, until});
}

static void enqueue(const std::string& id, const std::string& body) {
  std::lock_guard<std::mutex> l(mu);
  enqueueLocked(id, body);
}

// uid -> address list, kept in flash so "Mute sender" works after a restart.
static void saveSendersLocked() {
  std::string s;
  for (const auto& x : senders) s += std::to_string(x.uid) + " " + x.addr + "\n";
  Preferences p;
  if (p.begin(NS, false)) {
    std::string sealed = vault::seal(s);
    p.putBytes("senders", sealed.data(), sealed.size());
    p.end();
  }
}

static void loadSenders() {
  Preferences p;
  if (!p.begin(NS, true)) return;
  size_t n = p.getBytesLength("senders");
  std::string raw(n < 16384 ? n : 0, '\0'), s;
  if (!raw.empty()) p.getBytes("senders", &raw[0], raw.size());
  p.end();
  if (!vault::open(raw, s)) s.clear();
  std::lock_guard<std::mutex> l(mu);
  size_t i = 0;
  while (i < s.size()) {
    size_t nl = s.find('\n', i);
    if (nl == std::string::npos) nl = s.size();
    std::string line = s.substr(i, nl - i);
    size_t sp = line.find(' ');
    uint32_t uid = sp == std::string::npos ? 0 : (uint32_t)strtoul(line.c_str(), nullptr, 10);
    if (uid && sp + 1 < line.size()) senders.push_back({uid, line.substr(sp + 1)});
    i = nl + 1;
  }
  while (senders.size() > SENDERS_MAX) senders.pop_front();
}

static std::string lookupSender(uint32_t uid) {
  std::lock_guard<std::mutex> l(mu);
  for (const auto& s : senders)
    if (s.uid == uid) return s.addr;
  return "";
}

static std::string errorText(const std::string& reply) {
  json::Value v;
  if (json::parse(reply, v)) {
    std::string e = v.str("error");
    if (!e.empty()) return mime::truncateUtf8(e, 120);
  }
  return "";
}

// ---- HTTP --------------------------------------------------------------------

// Signed POST to <relay_url>/<endpoint>.php. Returns the HTTP status, or < 0
// when the request never completed.
std::string baseUrl() {
  std::string base = store::getSetting("relay_url");
  if (base.empty()) base = DEFAULT_URL;
  while (!base.empty() && base.back() == '/') base.pop_back();
  return base;
}

static int post(const char* endpoint, const std::string& body, std::string& reply, uint32_t timeoutMs) {
  reply.clear();
  std::string base = baseUrl();
  if (base.compare(0, 8, "https://") != 0) return -1000;  // never send to plain http
  std::string secret = store::getSetting("relay_secret");

  uint8_t rnd[16];
  esp_fill_random(rnd, sizeof(rnd));
  std::string nonce = crypto::toHex(std::string((const char*)rnd, sizeof(rnd)));
  std::string ts = std::to_string((long long)time(nullptr));
  std::string sig = relayproto::signature(secret, ts, nonce, endpoint, body);
  std::string url = base + "/" + endpoint + ".php";

  http->setReuse(true);  // keep the TLS connection between requests
  http->setConnectTimeout(15000);
  http->setTimeout((uint16_t)std::min<uint32_t>(timeoutMs, 60000));
  if (!http->begin(*tls, url.c_str())) return -1001;
  http->addHeader("Content-Type", "application/json");
  http->addHeader("X-Board-Time", ts.c_str());
  http->addHeader("X-Board-Nonce", nonce.c_str());
  http->addHeader("X-Board-Sig", sig.c_str());
  int code = http->POST((uint8_t*)body.data(), body.size());
  if (code > 0) reply = std::string(http->getString().c_str());
  http->end();
  return code;
}

// ---- outgoing ----------------------------------------------------------------

// Send the oldest queued message. 200 = sent (or dropped as unsendable).
static int sendFront() {
  crash::doing("sending a Discord message");
  Out o;
  {
    std::lock_guard<std::mutex> l(mu);
    if (outbox.empty()) return 200;
    o = outbox.front();
  }
  std::string reply;
  if (strcmp(o.endpoint, "call") == 0) {
    // A phone call: one try (a retry later could ring long after the moment), never blocks the queue.
    bool late = (int32_t)(millis() - o.until) > 0;
    int code = late ? 0 : post(o.endpoint, o.body, reply, 30000);
    if (!late && (code <= 0 || code == 401 || code == 403)) return code <= 0 ? -1 : code;  // relay unreachable: retry
    json::Value v;
    bool ok = code == 200 && json::parse(reply, v) && v.get("ok") && v.get("ok")->type == json::Value::Bool && v.get("ok")->b;
    std::string err = late ? "the relay couldn't be reached in time" : errorText(reply);
    if (err.empty() && !ok) err = "the relay answered " + std::to_string(code);
    console::emit("{\"evt\":\"call\",\"ok\":" + std::string(ok ? "true" : "false") + ",\"err\":\"" + mime::jsonEscape(err) + "\"}");
    std::lock_guard<std::mutex> l(mu);
    if (!outbox.empty() && outbox.front().id == o.id) outbox.pop_front();
    if (!ok)
      enqueueLocked("n" + o.id, relayproto::sendBody("n" + o.id, "Couldn't phone you", {"About the alert above: " + err + "."}, {},
                                                     {"", "", "grey", {}}));
    return 200;
  }
  bool say = strcmp(o.endpoint, "say") == 0;
  if (say && (int32_t)(millis() - o.until) > 0) {  // too late to say it now
    echo::result(false, "an announcement waited too long for the relay; dropped");
    std::lock_guard<std::mutex> l(mu);
    if (!outbox.empty() && outbox.front().id == o.id) outbox.pop_front();
    return 200;
  }
  int code = post(o.endpoint, o.body, reply, say ? 45000 : 30000);
  if (say && code > 0 && code != 401 && code != 403) {
    // Said, or the relay couldn't (Azure, Voice Monkey): never hold Discord messages up behind it.
    json::Value v;
    bool ok = code == 200 && json::parse(reply, v) && v.get("ok") && v.get("ok")->type == json::Value::Bool && v.get("ok")->b;
    std::string err = errorText(reply);
    echo::result(ok, ok ? "" : (err.empty() ? "the relay answered " + std::to_string(code) : err),
                 ok ? v.num("music_after", 0) : 0);
    std::lock_guard<std::mutex> l(mu);
    if (!outbox.empty() && outbox.front().id == o.id) outbox.pop_front();
    return 200;
  }
  bool drop = code == 200;
  if (code >= 400 && code < 500 && code != 401 && code != 403 && code != 408 && code != 429) {
    // The relay will never take this one (bad id, empty...). Don't block the queue on it.
    console::error("relay", "the relay refused a message (" + std::to_string(code) + " " + errorText(reply) + ")");
    drop = true;
  }
  if (drop) {
    std::lock_guard<std::mutex> l(mu);
    if (!outbox.empty() && outbox.front().id == o.id) outbox.pop_front();
    if (code == 200) console::emit("{\"evt\":\"relay_sent\",\"id\":\"" + mime::jsonEscape(o.id) + "\"}");
    return 200;
  }
  return code;
}

static void confirm(long seq, const std::string& title, const std::vector<std::string>& lines,
                    const std::vector<relayproto::Button>& buttons = {}, const relayproto::Extra& extra = {}) {
  // "k<seq>": if the same press is delivered twice, the relay drops the second reply.
  std::string id = "k" + std::to_string(seq);
  enqueue(id, relayproto::sendBody(id, title, lines, buttons, extra));
}

// Local time slot of the latest summary time that has passed: yyyymmdd*10 + 1 (09:00) or 2 (18:00).
static long currentSlot(time_t now) {
  struct tm t;
  localtime_r(&now, &t);
  if (t.tm_hour < 9) {  // before 09:00: yesterday's 18:00
    time_t y = now - 12 * 3600;
    localtime_r(&y, &t);
    return ((t.tm_year + 1900) * 10000L + (t.tm_mon + 1) * 100 + t.tm_mday) * 10 + 2;
  }
  return ((t.tm_year + 1900) * 10000L + (t.tm_mon + 1) * 100 + t.tm_mday) * 10 + (t.tm_hour >= 18 ? 2 : 1);
}

// The summary text: the count line in code, then Sonnet's lines when the AI is
// on; the lines built in code otherwise (or if Sonnet fails).
static std::vector<std::string> summaryText(const std::vector<relayproto::DigestItem>& items, const std::string& when) {
  bool worthAsking = false;
  for (const auto& it : items)
    if (it.cat != "bulk" && it.cat != "noise") worthAsking = true;
  std::string key = store::getSetting("api_key");
  if (worthAsking && !key.empty() && !store::hasSetting("paused") && budget::allowed()) {
    tls->stop();  // close the relay connection first: one TLS link fewer during the call
    std::vector<std::string> lines;
    long tokIn = 0, tokOut = 0;
    std::string note;
    bool ok = writer::writeSummary(key, items, when, SUMMARY_LINES, lines, tokIn, tokOut, note);
    budget::add(true, tokIn, tokOut);
    if (ok) {
      lines.insert(lines.begin(), relayproto::countLine(items));
      std::string quiet = relayproto::quietLine(items);
      if (!quiet.empty()) lines.push_back(quiet);
      return lines;
    }
    console::error("summary", "Sonnet couldn't write the summary (" + note + "); sending the plain one");
  }
  return relayproto::summaryLines(items, SUMMARY_LINES);
}

static void checkSummary() {
  crash::doing("checking whether a summary is due");
  long cur = currentSlot(time(nullptr));
  std::vector<relayproto::DigestItem> items;
  {
    Preferences p;
    if (!p.begin(NS, false)) return;
    long saved = (long)p.getInt("slot", 0);
    if (saved == cur) {
      p.end();
      return;
    }
    if (saved != 0) {  // the very first run only marks the slot
      std::lock_guard<std::mutex> l(mu);
      items.swap(digest);
    }
    p.putInt("slot", (int32_t)cur);
    p.end();
  }
  if (items.empty()) return;
  if (!relayproto::worthPosting(items)) {
    // Only newsletters and noise: no message. They're counted in the next summary
    // that has something real in it.
    std::lock_guard<std::mutex> l(mu);
    digest.insert(digest.begin(), items.begin(), items.end());
    if (digest.size() > DIGEST_MAX) digest.erase(digest.begin(), digest.end() - DIGEST_MAX);
    return;
  }
  std::string when = cur % 10 == 1 ? "09:00" : "18:00";
  std::vector<relayproto::Button> buttons;
  // Newest first: a Draft reply button for each email waiting for an answer (no draft is written
  // until it's pressed), Redo for one that has a draft already.
  for (auto it = items.rbegin(); it != items.rend() && buttons.size() < REDO_BUTTONS; ++it)
    if (it->uid && (it->drafted || it->cat == "needs_reply" || it->cat == "urgent"))
      buttons.push_back({"ask:draft:" + std::to_string(it->uid),
                         std::string(it->drafted ? "Redo draft: " : "Draft reply: ") +
                             mime::truncateUtf8(it->from.empty() ? "email" : it->from, 60),
                         "secondary"});
  std::string id = "s" + std::to_string(cur);
  relayproto::Extra extra;
  extra.silent = true;  // twice a day, no ping: urgent mail has its own alert
  enqueue(id, relayproto::sendBody(id, "Email summary, " + when, summaryText(items, when), buttons, extra));
}

// ---- incoming ----------------------------------------------------------------

static void note(const relayproto::Event& e, const std::string& did) {
  console::emit("{\"evt\":\"relay_event\",\"type\":\"" + mime::jsonEscape(e.type) + "\",\"id\":\"" +
                mime::jsonEscape(e.id.empty() ? e.name : e.id) + "\",\"did\":\"" + mime::jsonEscape(did) + "\"}");
}

static void handleEvent(const relayproto::Event& e) {
  crash::doing("handling a Discord " + e.type + (e.name.empty() ? std::string() : " (" + e.name + ")"));
  if (e.type == "command" && e.name == "update") {
    ota::requestCheck(e.seq);
    confirm(e.seq, "Checking for a firmware update", {"Running " FW_VERSION ". If there's a newer signed version, it's installed and you get a message once it works."},
            {}, {"", "", "grey", {}});
    note(e, "update check");
    return;
  }
  if (e.type == "command" && e.name == "briefing") {
    briefing::request(e.seq);
    note(e, "briefing requested");
    return;
  }
  if (e.type == "command" && e.name == "tidy") {
    if (mail::requestTidy(e.seq)) note(e, "tidy queued");
    else {
      confirm(e.seq, "Can't do that now", {"The board is busy. Try again in a minute."});
      note(e, "busy");
    }
    return;
  }
  if (e.type == "command" && (e.name == "pause" || e.name == "resume")) {
    bool pause = e.name == "pause";
    store::setSetting("paused", pause ? "1" : "");
    if (pause)
      confirm(e.seq, "AI work paused",
              {"New emails are still counted in the summaries, but not sorted.",
               "VIP senders still send an urgent alert. Use /resume to start again."},
              {}, {"", "", "orange", {}});
    else
      confirm(e.seq, "AI work resumed", {"New emails are sorted again."}, {}, {"", "", "green", {}});
    note(e, pause ? "paused" : "resumed");
    return;
  }
  // "Send" on a reply draft, then "Yes, send" or "Cancel".
  if (e.type == "button" && (e.id.compare(0, 5, "send:") == 0 || e.id.compare(0, 8, "sendyes:") == 0 ||
                             e.id.compare(0, 7, "sendno:") == 0)) {
    std::string action = e.id.substr(0, e.id.find(':')), token = e.id.substr(e.id.find(':') + 1);
    if (action == "send") {
      mail::SendInfo info;
      if (!mail::armSend(token, "k" + std::to_string(e.seq), info)) {
        confirm(e.seq, "Can't send that one", {"The board doesn't have that draft any more (already sent, or older than its last 20). Send it from Gmail Drafts."},
                {}, {"", "", "orange", {}});
        note(e, "unknown draft");
        return;
      }
      if (!info.prevAsk.empty())
        relay::edit(info.prevAsk, "Send this reply?", {"Replaced by the newer question below."}, "grey", true);
      confirm(e.seq, "Send this reply?",
              {"It goes out now, exactly as shown in the draft above, and can't be taken back."},
              {{"sendyes:" + token, "Yes, send", "success"}, {"sendno:" + token, "Cancel", "secondary"}},
              {info.name, info.to, "orange", {{"Subject", info.subject}}});
      note(e, "asked to confirm");
      return;
    }
    if (action == "sendno") {
      std::string ask = mail::cancelSend(token);
      // The question itself shows the answer; no new message.
      if (!ask.empty()) relay::edit(ask, "Not sent", {"Cancelled. The draft stays in Gmail Drafts."}, "grey", true);
      else confirm(e.seq, "Not sent", {"The draft stays in Gmail Drafts."}, {}, {"", "", "grey", {}});
      note(e, "cancelled");
      return;
    }
    std::string ask;
    switch (mail::requestSend(token, e.seq, ask)) {
      case mail::SendAsk::Queued:
        // Buttons off at once, so it can't be pressed twice.
        if (!ask.empty()) relay::edit(ask, "Sending...", {"Sending now."}, "orange", true);
        note(e, "sending");
        return;
      case mail::SendAsk::AlreadyQueued: note(e, "already sending"); return;
      case mail::SendAsk::Unknown:
        confirm(e.seq, "Not sent", {"Nothing to send: it was already sent, or it's older than the board's last 20 drafts."}, {},
                {"", "", "grey", {}});
        break;
      case mail::SendAsk::NotArmed:
        confirm(e.seq, "Not sent", {"That question is more than 10 minutes old. Press Send on the draft again."}, {},
                {"", "", "grey", {}});
        break;
      case mail::SendAsk::Busy:
        confirm(e.seq, "Not sent yet", {"The board is busy. Press Yes, send again in a minute."}, {},
                {"", "", "orange", {}});
        break;
    }
    note(e, "refused");
    return;
  }

  // "Don't reply". skip:<token> is on a reply draft; skip:<n|u|x><uid> on an alert
  // about an email (the alert's relay id), which also drops a board draft for it.
  if (e.type == "button" && e.id.compare(0, 5, "skip:") == 0) {
    std::string arg = e.id.substr(5);
    bool alert = arg.size() > 1 && strchr("nux", arg[0]) &&
                 arg.find_first_not_of("0123456789", 1) == std::string::npos;
    uint32_t uid = alert ? (uint32_t)strtoul(arg.c_str() + 1, nullptr, 10) : 0;
    mail::SkipAsk r = mail::requestSkip(alert ? "" : arg, uid, e.seq);
    if (alert) {
      std::vector<std::string> lines = {"You chose not to answer this one."};
      if (r == mail::SkipAsk::Queued) lines.push_back("The board's reply draft for it is being removed from Gmail Drafts.");
      std::vector<relayproto::Button> buttons = {{"ask:draft:" + std::to_string(uid), "Draft a reply after all", "secondary"}};
      if (!lookupSender(uid).empty()) buttons.push_back({"mute:" + std::to_string(uid), "Mute sender", "secondary"});
      relay::edit(arg, "Not replying", lines, "grey", false, buttons);
      note(e, "no reply");
      return;
    }
    switch (r) {
      case mail::SkipAsk::Queued: note(e, "removing draft"); return;  // the draft's message is edited once it's gone
      case mail::SkipAsk::Sending: note(e, "already sending"); return;
      case mail::SkipAsk::Busy:
        confirm(e.seq, "Not yet", {"The board is busy. Press Don't reply again in a minute."}, {}, {"", "", "orange", {}});
        break;
      case mail::SkipAsk::Unknown:
        confirm(e.seq, "Nothing to remove", {"The board no longer has that draft (already sent, replaced or expired)."}, {},
                {"", "", "grey", {}});
        break;
    }
    note(e, "refused");
    return;
  }

  // "I'm up": the wake-up alarm on the Echo stops.
  if (e.type == "button" && e.id.compare(0, 3, "up:") == 0) {
    bool was = echo::stopAlarm();
    confirm(e.seq, was ? "Alarm off" : "The alarm had already stopped",
            {was ? "Have a good day." : "Nothing is playing on the Echo."}, {}, {"", "", was ? "green" : "grey", {}});
    note(e, "alarm off");
    return;
  }

  // Wi-Fi watch: "Watch this device", "It's known", "Stop watching" (guard.h).
  if (e.type == "button" && e.id.compare(0, 5, "wifi:") == 0) {
    guard::press(e.id);
    note(e, "wifi watch");
    return;
  }

  // Calendar changes from university email: Apply, Skip, Undo (done in the relay task by school::tick).
  if (e.type == "button" && (e.id.compare(0, 6, "calok:") == 0 || e.id.compare(0, 6, "calno:") == 0 ||
                             e.id.compare(0, 8, "calundo:") == 0)) {
    size_t colon = e.id.find(':');
    school::requestPress(e.id.substr(0, colon), e.id.substr(colon + 1));
    note(e, "calendar " + e.id.substr(0, colon));
    return;
  }

  // "Draft reply" and "Redo" open a text box for optional context (ask:draft:, may arrive empty);
  // a plain draft: button is from older messages.
  bool askDraft = e.type == "text" && e.id.compare(0, 10, "ask:draft:") == 0;
  if ((e.type == "button" && e.id.compare(0, 6, "draft:") == 0) || askDraft) {
    uint32_t uid = (uint32_t)strtoul(e.id.c_str() + (askDraft ? 10 : 6), nullptr, 10);
    if (!mail::requestDraft(uid, askDraft ? e.text : "", e.seq)) {
      confirm(e.seq, "Can't do that now", {"Too many drafts are waiting. Try again in a minute."});
      note(e, "busy");
    } else {
      note(e, "draft queued");
    }
    return;
  }
  if (e.type == "button") {
    size_t colon = e.id.find(':');
    std::string action = e.id.substr(0, colon);
    uint32_t uid = colon == std::string::npos ? 0 : (uint32_t)strtoul(e.id.c_str() + colon + 1, nullptr, 10);
    if (action == "mute" || action == "unmute") {
      std::string addr = uid ? lookupSender(uid) : "";
      if (addr.empty()) {
        confirm(e.seq, "Can't do that",
                {"The board no longer remembers who sent that email (it keeps the last 60).",
                 "On the PC: python manage.py esp mute <address>"});
        note(e, "unknown sender");
        return;
      }
      std::string list = store::getSetting("muted");
      if (action == "mute") {
        store::setSetting("muted", relayproto::listAdd(list, addr));
        confirm(e.seq, "Sender muted", {"Their emails now skip the AI and are only counted in the summaries."},
                {{"unmute:" + std::to_string(uid), "Undo", "secondary"}}, {"", addr, "grey", {}});
      } else {
        store::setSetting("muted", relayproto::listRemove(list, addr));
        confirm(e.seq, "Sender unmuted", {"Their emails are sorted normally again."}, {}, {"", addr, "green", {}});
      }
      note(e, action == "mute" ? "muted" : "unmuted");
      return;
    }
  }
  note(e, "ignored");
}

// ---- checking presses -------------------------------------------------------------

// RFC 8032 7.1 test 1: the right signature must pass, a changed one must fail.
static bool selfTest() {
  std::string pk, sig;
  relayproto::hexDecode("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", pk, 32);
  relayproto::hexDecode("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b", sig, 64);
  const unsigned char* k = (const unsigned char*)pk.data();
  if (crypto_sign_verify_detached((const unsigned char*)sig.data(), (const unsigned char*)"", 0, k) != 0) return false;
  sig[10] ^= 1;
  return crypto_sign_verify_detached((const unsigned char*)sig.data(), (const unsigned char*)"", 0, k) != 0;
}

enum class Check { Ok, NoKey, Forged, Old, Repeat, Other };

// The press must carry Discord's signature (checked here with Discord's public
// key, so the relay can't make one up), be from the owner to this bot, be at
// most 15 minutes old and not seen before. Its fields are then re-read from
// the signed original.
static Check verifyEvent(relayproto::Event& e, std::string& why) {
  std::string pk, sig;
  if (std::string(pressCheck) != "ok") {
    why = "the signature check failed its self-test";
    return Check::Other;
  }
  if (!relayproto::hexDecode(store::getSetting("discord_pk"), pk, 32)) {
    why = "the board has no Discord public key";
    return Check::NoKey;
  }
  if (e.raw.empty() || !relayproto::hexDecode(e.sig, sig, 64) || e.ts.empty() || e.ts.size() > 12 ||
      e.ts.find_first_not_of("0123456789") != std::string::npos) {
    why = "no Discord signature";
    return Check::Forged;
  }
  std::string msg = e.ts + e.raw;
  if (crypto_sign_verify_detached((const unsigned char*)sig.data(), (const unsigned char*)msg.data(), msg.size(),
                                  (const unsigned char*)pk.data()) != 0) {
    why = "Discord's signature doesn't match";
    return Check::Forged;
  }
  long long ts = atoll(e.ts.c_str()), now = (long long)time(nullptr);
  if (now - ts > PRESS_MAX_AGE_S || ts - now > 120) {
    why = "more than 15 minutes old";
    return Check::Old;
  }
  if (!relayproto::readInteraction(e, store::getSetting("discord_app"), store::getSetting("owner_id"), why))
    return Check::Forged;
  for (const auto& id : seen)
    if (id == e.interaction) {
      why = "already handled";
      return Check::Repeat;
    }
  seen.push_back(e.interaction);
  while (seen.size() > SEEN_MAX) seen.pop_front();
  return Check::Ok;
}

static void rejectEvent(const relayproto::Event& e, Check c, const std::string& why) {
  note(e, "rejected: " + why);
  if (c == Check::Repeat) return;
  console::error("relay", "ignored a Discord press: " + why);
  if (c == Check::Old) {
    confirm(e.seq, "Press ignored", {"That press waited more than 15 minutes (the board was offline). Press it again."},
            {}, {"", "", "grey", {}});
  } else if (c == Check::NoKey || c == Check::Other) {
    if (!warnedNoKey) {
      warnedNoKey = true;
      confirm(e.seq, "Buttons are off",
              {"The board can't check that presses really come from Discord (" + why + ").",
               "On the PC: python manage.py esp provision"},
              {}, {"", "", "orange", {}});
    }
  } else if (millis() - lastForgeryNotice > FORGERY_NOTICE_MS || lastForgeryNotice == 0) {
    lastForgeryNotice = millis();
    confirm(e.seq, "Ignored a press Discord didn't sign",
            {"Reason: " + why + ".",
             "If you didn't just press something, the relay hosting may have been tampered with. Nothing was done."},
            {}, {"", "", "red", {}});
  }
}

// Long poll. Returns the HTTP status (200 = fine).
static int pollOnce(long& ack) {
  crash::doing("waiting for Discord button presses");
  std::string body = "{\"ack\":" + std::to_string(ack) + ",\"wait\":" + std::to_string(POLL_WAIT_S) + "}";
  std::string reply;
  int code = post("poll", body, reply, (POLL_WAIT_S + 15) * 1000UL);
  if (code != 200) return code;
  std::vector<relayproto::Event> evs;
  if (!relayproto::parsePoll(reply, evs)) return -2000;
  // Acknowledge what this batch held (the relay ignores an ack above its own
  // counter, so a reset relay is picked up again).
  long top = 0;
  for (auto& e : evs) {
    std::string why;
    Check c = verifyEvent(e, why);
    if (c == Check::Ok) handleEvent(e);
    else rejectEvent(e, c, why);
    top = std::max(top, e.seq);
  }
  if (top) ack = top;
  return 200;
}

// ---- the task ------------------------------------------------------------------

// Close the kept-alive relay connection (relay task only), so other work can use the RAM.
static void closeLink() {
  if (tls) tls->stop();
}

static void task(void*) {
  pressCheck = sodium_init() >= 0 && selfTest() ? "ok" : "broken";
  if (std::string(pressCheck) != "ok") console::error("relay", "the Ed25519 self-test failed: Discord buttons are off");
  tls = new WiFiClientSecure();
  tls->setCACert(TRUSTED_ROOTS);
  tls->setHandshakeTimeout(20);
  http = new HTTPClient();
  long ack = 0;
  uint32_t backoff = 0;
  int failures = 0;
  bool reportedDown = false;

  for (;;) {
    {
      // A freshly installed firmware is kept once Gmail and the relay both work.
      std::string m = mail::stateName();
      bool gmail = m == "idle" || m == "fetching" || m == "drafting" || m == "sending";
      bool link;
      {
        std::lock_guard<std::mutex> l(mu);
        link = std::string(linkState) == "ok";
      }
      ota::tick(gmail && link);
    }
    if (!configured()) {
      setState("off");
      delay(5000);
      continue;
    }
    if (WiFi.status() != WL_CONNECTED || !timeOk()) {
      setState("waiting");
      delay(2000);
      continue;
    }
    briefing::tick(closeLink);
    echo::tick();
    school::tick(closeLink);
    news::tick(closeLink);
    checkSummary();
    ota::relayTick();  // may restart the board into a new firmware
    {
      bool outboxEmpty;
      {
        std::lock_guard<std::mutex> l(mu);
        outboxEmpty = outbox.empty();
      }
      health::tick(outboxEmpty, school::saveQueue);  // a clean restart when the heap is too broken up
    }
    bool haveOut;
    {
      std::lock_guard<std::mutex> l(mu);
      haveOut = !outbox.empty();
    }
    int code = haveOut ? sendFront() : pollOnce(ack);

    if (code == 200) {
      if (reportedDown) console::emit("{\"evt\":\"relay\",\"state\":\"ok\"}");
      setState("ok");
      failures = 0;
      backoff = 0;
      reportedDown = false;
      continue;
    }
    if (code == 401 || code == 403) {
      setState("rejected");
      console::error("relay", "the relay rejected the board's signature - run relay config, then esp provision");
      reportedDown = true;
      delay(REJECTED_WAIT_MS);
      continue;
    }
    if (++failures == 1) {  // a kept-alive connection the server had closed: retry at once
      delay(1000);
      continue;
    }
    setState("unreachable");
    backoff = backoff == 0 ? 5000 : std::min<uint32_t>(backoff * 2, MAX_BACKOFF_MS);
    if (!reportedDown)
      console::error("relay", code == -1000 ? std::string("the relay URL must start with https://")
                                            : "could not reach the relay (" + std::to_string(code) + "); retrying");
    reportedDown = true;
    delay(backoff);
  }
}

// ---- public --------------------------------------------------------------------

void begin() {
  static bool started = false;
  if (started) return;
  started = true;
  loadSenders();
  xTaskCreate(task, "relay", 16384, nullptr, 1, nullptr);
}

void say(const std::string& id, const std::string& body) {
  if (!configured()) return;
  std::lock_guard<std::mutex> l(mu);
  enqueueLocked(id, body, "say", millis() + 9UL * 60 * 1000);
}

void call(const std::string& id, const std::string& text) {
  if (!configured()) return;
  std::string body = "{\"made\":" + std::to_string((long long)time(nullptr)) + ",\"text\":\"" + mime::jsonEscape(text) + "\"}";
  std::lock_guard<std::mutex> l(mu);
  enqueueLocked(id, body, "call", millis() + 9UL * 60 * 1000);
}

void notify(const std::string& id, const std::string& title, const std::vector<std::string>& lines,
            const std::vector<relayproto::Button>& buttons, const relayproto::Extra& extra) {
  if (!configured()) return;
  enqueue(id, relayproto::sendBody(id, title, lines, buttons, extra));
}

void edit(const std::string& id, const std::string& title, const std::vector<std::string>& lines,
          const std::string& color, bool dropQuote, const std::vector<relayproto::Button>& buttons) {
  if (!configured() || id.empty()) return;
  static uint32_t n = 0;
  std::lock_guard<std::mutex> l(mu);
  // Its own queue key, so it never merges with (or drops) the message it changes.
  enqueueLocked("e" + std::to_string(++n) + ":" + id, relayproto::editBody(id, title, lines, buttons, color, dropQuote));
}

void noteEmail(uint32_t uid, const std::string& fromName, const std::string& addr, const std::string& subject,
               const std::string& category, const std::string& summary, bool vip, bool drafted,
               const std::string& account, bool job, bool debt) {
  bool on = configured();
  std::lock_guard<std::mutex> l(mu);
  if (!addr.empty()) {
    senders.push_back({uid, addr});
    while (senders.size() > SENDERS_MAX) senders.pop_front();
    saveSendersLocked();
  }
  if (digest.size() >= DIGEST_MAX) digest.erase(digest.begin());
  digest.push_back({category, fromName.empty() ? addr : fromName, subject, summary, drafted, uid});

  if (on && (category == "urgent" || job || debt)) {
    std::vector<std::string> lines;
    if (!summary.empty()) lines.push_back(summary);
    std::string u = std::to_string(uid);
    std::vector<relayproto::Button> buttons;
    if (drafted) {
      lines.push_back("A reply draft is saved in Gmail Drafts.");
      buttons.push_back({"ask:draft:" + u, "Redo", "secondary"});
    } else if (!addr.empty()) {
      buttons.push_back({"ask:draft:" + u, "Draft reply", "primary"});
    }
    if (!addr.empty()) {
      buttons.push_back({"mute:" + u, "Mute sender", "secondary"});
      buttons.push_back({"skip:u" + u, "Don't reply", "secondary"});
    }
    std::string id = "u" + std::to_string(uid);
    relayproto::Extra extra{fromName, addr, job && !debt ? "green" : "red",
                            {{"Subject", subject.empty() ? "(none)" : subject}}};
    if (addr.empty()) extra.fields.insert(extra.fields.begin(), {"From", fromName.empty() ? "(unknown)" : fromName});
    if (!account.empty()) extra.fields.push_back({"Account", account});
    std::string title = debt  ? "Email about a debt or legal claim"
                        : job ? (category == "urgent" ? "Urgent: job or work offer" : "Job or work offer")
                              : (vip ? "Urgent email (VIP sender)" : "Urgent email");
    if (debt)
      lines.push_back("Don't reply, pay or sign anything until you've checked who sent it and whether it's really yours.");
    enqueueLocked(id, relayproto::sendBody(id, title, lines, buttons, extra));
  }
}

void rememberSender(uint32_t uid, const std::string& addr) {
  if (addr.empty()) return;
  std::lock_guard<std::mutex> l(mu);
  for (const auto& s : senders)
    if (s.uid == uid) return;
  senders.push_back({uid, addr});
  while (senders.size() > SENDERS_MAX) senders.pop_front();
  saveSendersLocked();
}

std::vector<relayproto::DigestItem> digestSnapshot() {
  std::lock_guard<std::mutex> l(mu);
  return digest;
}

std::string statusFields() {
  bool paused = store::hasSetting("paused");
  size_t muted = relayproto::listItems(store::getSetting("muted")).size();
  std::lock_guard<std::mutex> l(mu);
  return std::string(",\"relay\":\"") + linkState + "\",\"outbox\":" + std::to_string(outbox.size()) +
         ",\"paused\":" + (paused ? "true" : "false") + ",\"muted\":" + std::to_string(muted) +
         ",\"press_check\":\"" + (store::hasSetting("discord_pk") ? pressCheck : "no_key") + "\"";
}

}  // namespace relay
