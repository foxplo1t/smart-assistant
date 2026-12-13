#include "console.h"

#include <Arduino.h>

#include <mutex>

#include "briefing.h"
#include "echo.h"
#include "home.h"
#include "mail.h"
#include "mime.h"
#include "ota.h"
#include "profile.h"
#include "relay_proto.h"
#include "news.h"
#include "school.h"
#include "store.h"

#ifndef FW_VERSION
#define FW_VERSION "dev"
#endif

namespace console {

volatile bool reconnectRequested = false;
static StatusFn statusFn = nullptr;
static ActionFn inboxFn = nullptr;
static const size_t MAX_LINE = 4096;  // a SET of the travel profile (base64) is the longest
static std::mutex outMu;  // the mail loop and the relay task both write

struct Port {
  Stream* stream;
  std::string buf;
  bool overflow;
};

#if ARDUINO_USB_CDC_ON_BOOT
static Port ports[] = {{&Serial, {}, false}, {&Serial0, {}, false}};  // chip's USB port + UART port
#else
static Port ports[] = {{&Serial, {}, false}};
#endif

void begin() {
  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT
  Serial0.begin(115200);
#endif
}

void setStatusProvider(StatusFn fn) { statusFn = fn; }
void setInboxProvider(ActionFn fn) { inboxFn = fn; }

void emit(const std::string& json) {
  std::lock_guard<std::mutex> lock(outMu);
  for (auto& p : ports) {
#if ARDUINO_USB_CDC_ON_BOOT
    // No PC listening on the chip's USB port (e.g. PC switched off): skip it,
    // so a write can never stall the mail loop.
    if (p.stream == &Serial && !Serial) continue;
#endif
    p.stream->write((const uint8_t*)json.data(), json.size());
    p.stream->write((const uint8_t*)"\n", 1);
  }
}

void log(const std::string& msg) {
  emit("{\"evt\":\"log\",\"msg\":\"" + mime::jsonEscape(mime::truncateUtf8(msg, 300)) + "\"}");
}

void error(const char* where, const std::string& msg) {
  emit(std::string("{\"evt\":\"error\",\"where\":\"") + where + "\",\"msg\":\"" +
       mime::jsonEscape(mime::truncateUtf8(msg, 300)) + "\"}");
}

static void reply(const char* cmd, const std::string& extra = "") {
  emit(std::string("{\"evt\":\"ok\",\"cmd\":\"") + cmd + "\"" + extra + "}");
}

static void handle(const std::string& line) {
  size_t sp = line.find(' ');
  std::string cmd = line.substr(0, sp);
  std::string rest = sp == std::string::npos ? "" : line.substr(sp + 1);

  if (cmd == "PING") {
    emit("{\"evt\":\"pong\",\"fw\":\"" FW_VERSION "\"}");
  } else if (cmd == "STATUS") {
    if (statusFn) emit(statusFn());
  } else if (cmd == "SET") {
    size_t sp2 = rest.find(' ');
    std::string key = rest.substr(0, sp2), b64 = sp2 == std::string::npos ? "" : rest.substr(sp2 + 1), value;
    if (!store::isSettingKey(key.c_str())) {
      error("set", "unknown setting");
    } else if (!mime::base64Decode(b64, value) || value.find('\0') != std::string::npos) {
      error("set", "value is not valid base64");
    } else if (!store::setSetting(key.c_str(), value)) {
      error("set", "could not save to flash");
    } else {
      reply("set", ",\"key\":\"" + key + "\"");
      reconnectRequested = true;
    }
  } else if (cmd == "CLEAR") {
    store::clearSettings();
    reply("clear");
    reconnectRequested = true;
  } else if (cmd == "MUTED") {
    std::string out = "{\"evt\":\"muted\",\"list\":[";
    auto items = relayproto::listItems(store::getSetting("muted"));
    for (size_t i = 0; i < items.size(); i++) out += (i ? ",\"" : "\"") + mime::jsonEscape(items[i]) + "\"";
    emit(out + "]}");
  } else if (cmd == "MUTE" || cmd == "UNMUTE") {
    std::string addr, list = store::getSetting("muted");
    if (!mime::base64Decode(rest, addr) || addr.find('@') == std::string::npos || addr.size() > 200 ||
        addr.find(',') != std::string::npos || addr.find(char(13)) != std::string::npos || addr.find(char(10)) != std::string::npos) {
      error("command", "give one email address");
    } else if (cmd == "UNMUTE" && !relayproto::listHas(list, addr)) {
      error("command", "that address isn't muted");
    } else {
      std::string next = cmd == "MUTE" ? relayproto::listAdd(list, addr) : relayproto::listRemove(list, addr);
      if (next.size() > 1900 || !store::setSetting("muted", next))
        error("command", "could not save the muted list");
      else
        reply(cmd == "MUTE" ? "mute" : "unmute");
    }
  } else if (cmd == "DRAFT") {
    size_t sp2 = rest.find(' ');
    uint32_t uid = (uint32_t)strtoul(rest.substr(0, sp2).c_str(), nullptr, 10);
    std::string notes;
    if (uid == 0) {
      error("command", "give the email's number (uid)");
    } else if (sp2 != std::string::npos && (!mime::base64Decode(rest.substr(sp2 + 1), notes) || notes.size() > 2000)) {
      error("command", "the notes are not valid base64 (or too long)");
    } else if (!mail::requestDraft(uid, notes, 0)) {
      error("command", "too many drafts are waiting");
    } else {
      reply("draft", ",\"uid\":" + std::to_string(uid));
    }
  } else if (cmd == "PROFILE") {
    // PROFILE BEGIN <bytes> | DATA <base64> | END <sha256 hex> | CLEAR   (the about-me notes)
    size_t sp2 = rest.find(' ');
    std::string sub = rest.substr(0, sp2), arg = sp2 == std::string::npos ? "" : rest.substr(sp2 + 1);
    std::string why, bytes;
    bool ok = false;
    if (sub == "BEGIN") ok = profile::uploadBegin((size_t)strtoul(arg.c_str(), nullptr, 10), why);
    else if (sub == "DATA") ok = mime::base64Decode(arg, bytes) ? profile::uploadChunk(bytes, why) : (why = "bad base64", false);
    else if (sub == "END") ok = profile::uploadEnd(arg, why);
    else if (sub == "CLEAR") ok = profile::clear() || (why = "couldn't delete it", false);
    else why = "PROFILE BEGIN|DATA|END|CLEAR";
    if (ok) reply("profile", ",\"step\":\"" + sub + "\",\"bytes\":" + std::to_string(profile::size()));
    else error("profile", why);
  } else if (cmd == "BRIEF") {
    briefing::request(0);
    reply("brief");
  } else if (cmd == "CAL") {
    // CAL: the schedule section the drafts get; CAL REFRESH: read the calendar again first.
    if (rest == "REFRESH") {
      briefing::requestRefresh();
      reply("cal", ",\"refresh\":true");
    } else {
      emit("{\"evt\":\"calendar\",\"note\":\"" + mime::jsonEscape(briefing::scheduleNote()) + "\"}");
    }
  } else if (cmd == "SCHOOL") {
    // SCHOOL: the kept calendar changes. SCHOOL TEST <base64 of subject, new line, text>: check a
    // made-up university email. SCHOOL APPLY|SKIP|UNDO <id>: the same as the Discord buttons.
    size_t sp2 = rest.find(' ');
    std::string sub = rest.substr(0, sp2), arg = sp2 == std::string::npos ? "" : rest.substr(sp2 + 1);
    if (sub.empty()) {
      emit(school::listJson());
    } else if (sub == "TEST" || sub == "PERSONAL") {  // PERSONAL: as if from ordinary Gmail
      std::string text;
      if (!mime::base64Decode(arg, text) || text.empty() || text.size() > 6000) {
        error("command", "give the email as base64 (subject, a new line, then the text)");
      } else {
        size_t nl = text.find('\n');
        school::Mail m;
        m.fromName = "Test (USB)";
        m.fromAddr = sub == "TEST" ? "test@ihu.gr" : "test@example.com";
        m.personal = sub == "PERSONAL";
        m.subject = text.substr(0, nl);
        m.text = nl == std::string::npos ? "" : text.substr(nl + 1);
        school::offer(m);
        reply("school", ",\"test\":true");
      }
    } else if (sub == "APPLY" || sub == "SKIP" || sub == "UNDO") {
      school::requestPress(sub == "APPLY" ? "calok" : sub == "SKIP" ? "calno" : "calundo", arg);
      reply("school", ",\"press\":\"" + mime::jsonEscape(sub) + "\"");
    } else {
      error("command", "SCHOOL, SCHOOL TEST <base64>, SCHOOL APPLY|SKIP|UNDO <id>");
    }
  } else if (cmd == "HOME") {
    // HOME DEBUG [ip]: the ARP table, and what asking that address does (home.h).
    size_t sp2 = rest.find(' ');
    std::string sub = rest.substr(0, sp2), arg = sp2 == std::string::npos ? "" : rest.substr(sp2 + 1);
    if (sub == "DEBUG") emit(home::debug(arg));
    else error("command", "HOME DEBUG [ip]");
  } else if (cmd == "ECHO") {
    // ECHO SAY <base64 text>: say it on the Echo now (home and hours not checked).
    // ECHO ALARM: play the wake-up alarm now (as if it were the briefing time). ECHO STOP: stop it.
    size_t sp2 = rest.find(' ');
    std::string sub = rest.substr(0, sp2), arg = sp2 == std::string::npos ? "" : rest.substr(sp2 + 1);
    std::string text;
    if (sub == "SAY" && mime::base64Decode(arg, text) && !text.empty() && text.size() <= 2000) {
      if (echo::test(text)) reply("echo", ",\"queued\":true");
      else error("command", "the Echo is off (no echo hours set: python manage.py esp provision)");
    } else if (sub == "ALARM") {
      if (!echo::enabled()) error("command", "the Echo is off (no echo hours set: python manage.py esp provision)");
      else {
        briefing::requestAlarm();
        reply("echo", ",\"alarm\":true");
      }
    } else if (sub == "STOP") {
      reply("echo", std::string(",\"stopped\":") + (echo::stopAlarm() ? "true" : "false"));
    } else {
      error("command", "ECHO SAY <base64>, ECHO ALARM, ECHO STOP");
    }
  } else if (cmd == "NEWS") {
    // NEWS: posts seen lately and exams found. NEWS POLL: read the site now. NEWS CHECK <post id>:
    // run the calendar check on that post now. NEWS EXAMS <base64 of "Subject;Subject">: your subjects.
    size_t sp2 = rest.find(' ');
    std::string sub = rest.substr(0, sp2), arg = sp2 == std::string::npos ? "" : rest.substr(sp2 + 1);
    if (sub.empty()) {
      emit(news::listJson());
    } else if (sub == "POLL") {
      news::requestPoll();
      reply("news", ",\"poll\":true");
    } else if (sub == "CHECK" && !arg.empty() && arg.size() < 10 && arg.find_first_not_of("0123456789") == std::string::npos) {
      news::requestCheck(atol(arg.c_str()));
      reply("news", ",\"check\":" + arg);
    } else if (sub == "EXAMS") {
      std::string list;
      if (!mime::base64Decode(arg, list) || list.size() > 1500) {
        error("command", "give the subjects as base64 of \"Subject;Subject\"");
      } else if (!store::setSetting("exams", list)) {
        error("command", "couldn't save the subjects");
      } else {
        news::requestPoll();
        reply("news", ",\"subjects\":" + std::to_string(news::subjectsOf(list).size()));
      }
    } else {
      error("command", "NEWS, NEWS POLL, NEWS CHECK <id>, NEWS EXAMS <base64>");
    }
  } else if (cmd == "OTA") {
    ota::requestCheck(0);
    reply("ota");
  } else if (cmd == "TIDY") {
    if (mail::requestTidy(0)) reply("tidy");
    else error("console", "too many jobs waiting; try again in a minute");
  } else if (cmd == "INBOX") {
    if (inboxFn) inboxFn();
  } else if (cmd == "RECONNECT") {
    reply("reconnect");
    reconnectRequested = true;
  } else if (cmd == "REBOOT") {
    reply("reboot");
    delay(200);
    ESP.restart();
  } else if (!cmd.empty()) {
    // Echo only a short, cleaned command name - never the rest of the line.
    error("command", "unknown command: " + mime::jsonEscape(mime::truncateUtf8(cmd, 16)));
  }
}

void poll() {
  for (auto& p : ports) {
    while (p.stream->available() > 0) {
      int c = p.stream->read();
      if (c < 0) break;
      if (c == '\n' || c == '\r') {
        if (!p.overflow && !p.buf.empty()) handle(p.buf);
        p.buf.clear();
        p.overflow = false;
      } else if (p.buf.size() < MAX_LINE) {
        p.buf += (char)c;
      } else {
        p.overflow = true;  // drop over-long lines entirely
      }
    }
  }
}

}  // namespace console
