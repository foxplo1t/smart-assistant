#include "briefing.h"

#include <Arduino.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFiClientSecure.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

#include "budget.h"
#include "echo.h"
#include "health.h"
#include "home.h"
#include "cal.h"
#include "certs.h"
#include "claude_api.h"
#include "console.h"
#include "crash.h"
#include "mime.h"
#include "news.h"
#include "relay_link.h"
#include "store.h"
#include "travel.h"
#include "writer.h"

namespace briefing {

static const char* NS = "brief";                    // NVS: the day of the last briefing
static const char* ICLOUD = "https://caldav.icloud.com/";
static const long long REFRESH_S = 2 * 3600;        // read the calendar this often
static const long long RETRY_S = 20 * 60;           // after a failure
static const long long LIST_S = 6 * 3600;           // re-list the calendars this often (new ones appear)
static const long long FRESH_FOR_BRIEF_S = 3600;    // read again before a briefing if older
static const long long LATE_S = 4 * 3600;           // a missed briefing is still sent this late
static const long long PENDING_S = 60 * 60;         // phone not seen at wake-up: wait this long for it

// The wake-up alarm when your phone wasn't seen at the wake-up time (asleep, or the board had just
// started): it plays as soon as the phone is seen, for up to PENDING_S. Guarded by mu.
static std::string pendingDay;
static std::vector<echo::Part> pendingParts;
static long long pendingUntil = 0;
static const int DAYS_AHEAD = 15;
static const int NOTE_DAYS = 14;
static const size_t NOTE_MAX = 3000;
static const size_t REPLY_MAX = 96 * 1024;          // one CalDAV reply
static const size_t BRIEF_LINES = 8;
static const size_t MAX_CALENDARS = 12;

struct Calendar {
  std::string url, name;
};

static std::mutex mu;  // guards the fields below
static std::vector<cal::Event> events;
static std::string note;
static std::string calState = "off";  // off | ok | auth | error
static std::string calError;
static long long fetchedAt = 0, triedAt = 0;
static size_t calendarCount = 0;
static std::string lastBriefDay;  // yyyymmdd, for STATUS

// Relay task only.
static std::string homeUrl;
static std::vector<Calendar> calendars;
static long long listedAt = 0;
static std::string listedFor;  // the account the cached list belongs to

static std::atomic<long> wantBrief{-1};  // >= 0: send now (the Discord command's seq, or 0)
static std::atomic<bool> wantRefresh{false};
static std::atomic<bool> wantAlarm{false};  // ECHO ALARM over USB: the morning briefing with the alarm, now

// ---- helpers -------------------------------------------------------------------------

static bool timeOk() { return time(nullptr) > 1700000000; }

static long ymd(long long t) {
  time_t tt = (time_t)t;
  struct tm lt;
  localtime_r(&tt, &lt);
  return (lt.tm_year + 1900) * 10000L + (lt.tm_mon + 1) * 100 + lt.tm_mday;
}

static void setCal(const std::string& state, const std::string& err) {
  std::lock_guard<std::mutex> l(mu);
  calState = state;
  calError = mime::truncateUtf8(err, 160);
}

struct Times {
  bool off = false;
  int defaultMin = 8 * 60, leadMin = 60, earliestMin = 6 * 60 + 30;
};

// "08:00,60,06:30" (any part may be left out) or "off".
static Times times() {
  Times t;
  std::string s = store::getSetting("brief");
  if (s == "off") {
    t.off = true;
    return t;
  }
  size_t a = s.find(','), b = a == std::string::npos ? std::string::npos : s.find(',', a + 1);
  t.defaultMin = cal::minutesOf(s.substr(0, a), t.defaultMin);
  if (a != std::string::npos) {
    int lead = atoi(s.substr(a + 1, b == std::string::npos ? std::string::npos : b - a - 1).c_str());
    if (lead >= 0 && lead <= 240) t.leadMin = lead;
  }
  if (b != std::string::npos) t.earliestMin = cal::minutesOf(s.substr(b + 1), t.earliestMin);
  return t;
}

static std::string hhmm(long long t);

// The travel profile (setting "travel"), parsed again only when it changes.
static travel::Profile profile() {
  static std::string seen = "\x01";
  static travel::Profile p;
  std::string s = store::getSetting("travel");
  if (s != seen) {
    seen = s;
    std::string err;
    if (!travel::parse(s, p, err)) console::error("travel", err);
  }
  return p;
}

static long long wakeAt(const travel::Profile& p, long long day, const Times& t, const cal::Event** why = nullptr) {
  return travel::wakeTime(p, day, events, t.defaultMin, t.leadMin, t.earliestMin, why);
}

// A Stream that appends to a std::string, up to a cap (the body is never held twice).
class Sink : public Stream {
 public:
  Sink(std::string& out, size_t cap, cal::StreamFilter* filter = nullptr) : out_(out), cap_(cap), filter_(filter) {}
  size_t write(uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t* b, size_t n) override {
    grow(n);
    if (filter_) {
      size_t before = out_.size();
      filter_->feed((const char*)b, n, out_);
      if (out_.size() > cap_) {
        out_.resize(before);
        full = true;
        return 0;
      }
      return n;
    }
    if (out_.size() + n > cap_) {
      full = true;
      return 0;
    }
    out_.append((const char*)b, n);
    return n;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}
  bool full = false;

 private:
  // Make room for up to n more bytes in steps of about a quarter (at least 2 KB), never past the cap:
  // std::string would double, and a 34 KB reply could then ask for one 64 KB block.
  void grow(size_t n) {
    size_t want = out_.size() + n;
    if (want <= out_.capacity() || out_.size() >= cap_) return;
    size_t next = std::max(want, out_.capacity() + std::max<size_t>(out_.capacity() / 4, 2048));
    out_.reserve(std::min(next, cap_));
  }

  std::string& out_;
  size_t cap_;
  cal::StreamFilter* filter_;
};

// One HTTPS request. Follows up to 3 redirects itself (keeping the method and body).
// Returns the HTTP status or < 0 (err says why). d.url ends as the address that answered.
int dav(Dav& d, std::string& reply, size_t cap, std::string& err) {
  if (d.reserve) reply.reserve(std::min(d.reserve, cap));  // one block, before TLS breaks the heap up
  for (int hop = 0; hop < 4; hop++) {
    reply.clear();
    err.clear();
    d.etag.clear();
    std::lock_guard<std::mutex> one(claude::lock());  // one extra TLS link at a time
    WiFiClientSecure tls;
    tls.setCACert(TRUSTED_ROOTS);
    tls.setHandshakeTimeout(20);
    HTTPClient http;
    http.setConnectTimeout(15000);
    http.setTimeout(30000);
    http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
    if (d.http10) http.useHTTP10(true);
    if (d.url.compare(0, 8, "https://") != 0 || !http.begin(tls, d.url.c_str())) {
      err = "bad address";
      return -1;
    }
    if (d.auth) {
      std::string user = store::getSetting("cal_user"), pass = store::getSetting("cal_pass");
      http.setAuthorization(user.c_str(), pass.c_str());
    }
    if (!d.body.empty()) http.addHeader("Content-Type", d.type);
    if (d.depth) http.addHeader("Depth", d.depth);
    if (!d.ifMatch.empty()) http.addHeader("If-Match", d.ifMatch.c_str());
    if (d.ifNoneMatch) http.addHeader("If-None-Match", "*");
    const char* keep[] = {"Location", "ETag"};
    http.collectHeaders(keep, 2);
    int code = http.sendRequest(d.method, (uint8_t*)d.body.data(), d.body.size());
    if (code == 301 || code == 302 || code == 307 || code == 308) {
      std::string loc = http.header("Location").c_str();
      http.end();
      if (loc.empty()) return code;
      d.url = cal::resolve(d.url, loc);
      continue;
    }
    if (code > 0) {
      d.etag = http.header("ETag").c_str();
      int size = http.getSize();
      if (code == 204 || code == 304 || ((code == 201 || strcmp(d.method, "DELETE") == 0) && size <= 0)) {
        http.end();  // no body (iCloud answers a save without a length: reading would wait for the timeout)
        return code;
      }
      cal::TzFilter tz;
      cal::StreamFilter* filter = d.filter ? d.filter : d.dropTimezones ? &tz : nullptr;
      if (size > 0 && (size_t)size > cap && !filter) {
        err = "reply too big (" + std::to_string(size) + " bytes)";
        http.end();
        return -3;
      }
      if (size > 0 && !filter) reply.reserve(size);
      Sink sink(reply, cap, filter);
      int got = http.writeToStream(&sink);
      if (filter && !sink.full) filter->finish(reply);
      if (sink.full) {
        err = "reply too big";
        code = -3;
      } else if (got < 0 && size != 0) {
        err = "reply cut off (" + std::string(http.errorToString(got).c_str()) + ")";
        code = -4;
      }
    } else {
      err = http.errorToString(code).c_str();
    }
    http.end();
    return code;
  }
  err = "too many redirects";
  return -2;
}

static int fetch(const char* method, std::string& url, const char* depth, const std::string& body, bool auth,
                 std::string& reply, size_t cap, std::string& err) {
  Dav d;
  d.method = method;
  d.url = url;
  d.depth = depth;
  d.body = body;
  d.auth = auth;
  d.dropTimezones = strcmp(method, "REPORT") == 0;  // event lists: the time zones aren't needed
  int code = dav(d, reply, cap, err);
  url = d.url;
  return code;
}

static std::string httpWhy(int code, const std::string& err) {
  return code < 0 ? err : "HTTP " + std::to_string(code);
}

// ---- the calendar -------------------------------------------------------------------

static bool calendarOn();

// Finds the calendar home and the event calendars (cached for a day). False with why.
static bool listCalendars(std::string& why, bool& authFailed) {
  std::string user = store::getSetting("cal_user");
  long long now = time(nullptr);
  if (!calendars.empty() && listedFor == user && now - listedAt < LIST_S) return true;
  std::string reply, err;
  if (homeUrl.empty() || listedFor != user) {
    std::string url = ICLOUD;
    int code = fetch("PROPFIND", url, "0", cal::principalQuery(), true, reply, 16384, err);
    if (code == 401 || code == 403) {
      authFailed = true;
      why = "iCloud refused the address or app-specific password";
      return false;
    }
    std::string principal = code == 207 ? cal::propHref(reply, "current-user-principal") : "";
    if (principal.empty()) {
      why = "couldn't find your iCloud calendar account (" + httpWhy(code, err) + ")";
      return false;
    }
    url = cal::resolve(url, principal);
    code = fetch("PROPFIND", url, "0", cal::homeQuery(), true, reply, 16384, err);
    std::string home = code == 207 ? cal::propHref(reply, "calendar-home-set") : "";
    if (home.empty()) {
      why = "couldn't find your calendars (" + httpWhy(code, err) + ")";
      return false;
    }
    homeUrl = cal::resolve(url, home);
  }
  std::string url = homeUrl;
  int code = fetch("PROPFIND", url, "1", cal::calendarsQuery(), true, reply, 48 * 1024, err);
  if (code == 401 || code == 403) {
    authFailed = true;
    why = "iCloud refused the address or app-specific password";
    return false;
  }
  if (code != 207) {
    homeUrl.clear();
    why = "couldn't list your calendars (" + httpWhy(code, err) + ")";
    return false;
  }
  std::vector<Calendar> found;
  for (const auto& it : cal::parseMultistatus(reply))
    if (it.events && found.size() < MAX_CALENDARS) found.push_back({cal::resolve(url, it.href), it.name});
  calendars.swap(found);
  listedAt = now;
  listedFor = user;
  return true;
}

bool calendarUrl(const std::string& name, std::string& url, std::string& why) {
  if (!calendarOn()) {
    why = "the calendar isn't set up";
    return false;
  }
  for (int pass = 0; pass < 2; pass++) {
    bool authFailed = false;
    if (pass == 1) listedAt = 0;  // not found: maybe it's new, list them again
    if (!listCalendars(why, authFailed)) return false;
    for (const auto& c : calendars)
      if (c.name == name) {
        url = c.url;
        return true;
      }
  }
  why = "there is no calendar called \"" + name + "\"";
  return false;
}

static bool refresh(std::string& why) {
  crash::doing("reading the iCloud calendar");
  bool authFailed = false;
  if (!listCalendars(why, authFailed)) {
    setCal(authFailed ? "auth" : "error", why);
    return false;
  }
  long long now = time(nullptr), from = cal::dayStart(now), to = from;
  for (int i = 0; i < DAYS_AHEAD; i++) to = cal::nextDay(to);
  std::vector<cal::Event> got;
  std::string query = cal::eventsQuery(from, to), reply, err;
  size_t ok = 0;
  std::string firstProblem;
  for (const auto& c : calendars) {
    std::string url = c.url;
    int code = fetch("REPORT", url, "1", query, true, reply, REPLY_MAX, err);
    if (code == 401 || code == 403) {
      why = "iCloud refused the address or app-specific password";
      setCal("auth", why);
      return false;
    }
    if (code != 207) {
      if (firstProblem.empty()) firstProblem = "\"" + c.name + "\": " + httpWhy(code, err);
      if (code == 404) listedAt = 0;  // a calendar went away: list them again next time
      continue;
    }
    for (const auto& it : cal::parseMultistatus(reply))
      if (!it.data.empty()) cal::parseIcs(it.data, from, to, c.name, got);
    reply.clear();
    reply.shrink_to_fit();
    ok++;
  }
  if (!calendars.empty() && ok == 0) {
    why = "couldn't read any calendar (" + firstProblem + ")";
    setCal("error", why);
    return false;
  }
  cal::tidy(got);
  std::string n = cal::scheduleNote(got, now, NOTE_DAYS, NOTE_MAX);
  {
    std::lock_guard<std::mutex> l(mu);
    events.swap(got);
    note = n;
    fetchedAt = now;
    calendarCount = ok;
    calState = "ok";
    calError = firstProblem.empty() ? "" : "skipped " + firstProblem;
  }
  return true;
}

static bool calendarOn() { return !store::getSetting("cal_user").empty() && !store::getSetting("cal_pass").empty(); }

// ---- the briefing -----------------------------------------------------------------------

static std::string weather() {
  std::string wx = store::getSetting("wx");
  size_t comma = wx.find(',');
  if (comma == std::string::npos) return "";
  std::string lat = wx.substr(0, comma), lon = wx.substr(comma + 1);
  size_t c2 = lon.find(',');
  if (c2 != std::string::npos) lon = lon.substr(0, c2);
  if (lat.empty() || lon.empty() || lat.find_first_not_of("0123456789.-") != std::string::npos ||
      lon.find_first_not_of("0123456789.-") != std::string::npos)
    return "";
  std::string url = "https://api.open-meteo.com" + cal::weatherPath(lat, lon), reply, err;
  int code = fetch("GET", url, nullptr, "", false, reply, 8192, err);
  if (code != 200) {
    console::error("briefing", "no weather (" + httpWhy(code, err) + ")");
    return "";
  }
  return cal::weatherLine(reply);
}

// alarm: the morning one (or ECHO ALARM): the Echo plays the wake-up alarm if you're home.
// ifNeeded: the morning one decides after reading the calendar: an empty day (or nothing before the
// afternoon) gets the briefing quietly, no alarm and no ping. A calendar it couldn't read rings.
static void send(long seq, bool manual, void (*freeLink)(), bool alarm, bool ifNeeded = false) {
  crash::doing("writing the morning briefing");
  freeLink();
  long long now = time(nullptr);
  std::string calNote;
  if (calendarOn() && now - fetchedAt > FRESH_FOR_BRIEF_S) {
    std::string why;
    triedAt = now;
    if (!refresh(why)) console::error("calendar", why);
  }
  long long today = cal::dayStart(now);
  writer::Briefing b;
  b.day = cal::dayName(now);
  std::string state, err;
  {
    std::lock_guard<std::mutex> l(mu);
    b.today = cal::dayLines(events, today);
    b.tomorrow = cal::dayLines(events, cal::nextDay(today));
    state = calState;
    err = calError;
    if (ifNeeded && calendarOn() && state == "ok")
      alarm = travel::needsAlarm(profile(), today, events, times().leadMin);
  }
  b.weather = weather();
  b.mail = relay::digestSnapshot();
  b.news = news::recent(24);

  std::vector<std::string> lines;
  std::string spoken;  // the Greek version for the Echo
  std::string key = store::getSetting("api_key");
  if (!key.empty() && !store::hasSetting("paused") && budget::allowed()) {
    long tokIn = 0, tokOut = 0;
    std::string why;
    bool ok = writer::writeBriefing(key, b, BRIEF_LINES, lines, tokIn, tokOut, why, &spoken);
    budget::add(true, tokIn, tokOut);
    if (!ok) {
      console::error("briefing", "Sonnet couldn't write the briefing (" + why + "); sending the plain one");
      lines.clear();
    }
  }
  if (lines.empty()) {
    lines = writer::briefingLines(b, BRIEF_LINES);
    spoken.clear();
  }
  {
    travel::Profile prof = profile();
    std::lock_guard<std::mutex> l(mu);
    for (const auto& tp : travel::trips(prof, today, events)) lines.push_back("Getting there: " + travel::describe(tp.first, tp.second));
  }
  if (!calendarOn())
    lines.push_back("(Calendar not connected: add ICLOUD_EMAIL and ICLOUD_APP_PASSWORD to .env on the PC, then "
                    "run: python manage.py esp provision)");
  else if (state == "auth")
    lines.push_back("(Couldn't read your calendar: iCloud refused the app-specific password. Make a new one at "
                    "account.apple.com, put it in .env, then run: python manage.py esp provision)");
  else if (state == "error")
    lines.push_back("(Couldn't read your calendar just now: " + err + ")");

  relayproto::Extra extra;
  extra.color = "blue";
  if (!b.weather.empty()) extra.fields.push_back({"Weather", b.weather});
  extra.silent = manual || !alarm;  // asked for, or a day with no alarm: no ping. The alarm one pings.
  std::string id = "m" + std::to_string(ymd(now)) +
                   (seq > 0 ? "k" + std::to_string(seq) : manual ? "u" + std::to_string((long)(now % 100000)) : "");
  std::vector<echo::Part> say;
  if (!spoken.empty()) say.push_back({"el", echo::speakable(spoken)});
  else say = echo::wakeParts(now, b.today.size());
  bool ring = alarm && echo::alarmWanted();
  bool wait = alarm && !ring && echo::enabled() && !say.empty();
  if (wait) {
    {
      std::lock_guard<std::mutex> l(mu);
      pendingDay = std::to_string(ymd(now));
      pendingParts = say;
      pendingUntil = now + PENDING_S;
    }
    home::lookNow();
    lines.push_back("(Your phone wasn't seen on the Wi-Fi just now. The Echo plays the wake-up alarm as soon as "
                    "it is, for up to an hour.)");
  }
  std::vector<relayproto::Button> buttons;
  if (!alarm && !manual)
    lines.push_back("(No alarm today: nothing on your calendar needs you up before 12:00. A \"Wake up\" event in "
                    "the calendar sets one.)");
  if (ring) buttons.push_back({"up:" + std::to_string(ymd(now)), "I'm up", "success"});
  relay::notify(id, "Good morning: " + b.day, lines, buttons, extra);
  if (ring) echo::startAlarm(std::to_string(ymd(now)), say);
  else if (manual) echo::say("briefing", say);  // asked for while home: read it out too
  console::emit("{\"evt\":\"briefing\",\"lines\":" + std::to_string(lines.size()) + "}");
}

// The waiting wake-up alarm: play it once the phone is seen (or give up after PENDING_S).
static void firePending(long long now) {
  std::string day;
  std::vector<echo::Part> parts;
  {
    std::lock_guard<std::mutex> l(mu);
    if (!pendingUntil) return;
    if (now > pendingUntil) {
      pendingUntil = 0;
      pendingParts.clear();
      return;
    }
  }
  if (!echo::alarmWanted()) return;
  {
    std::lock_guard<std::mutex> l(mu);
    if (!pendingUntil) return;
    day = pendingDay;
    parts.swap(pendingParts);
    pendingUntil = 0;
  }
  relayproto::Extra extra;
  extra.color = "blue";
  relay::notify("w" + day, "Wake-up alarm",
                {"Your phone is on the Wi-Fi now, so the Echo is playing the wake-up alarm."},
                {{"up:" + day, "I'm up", "success"}}, extra);
  echo::startAlarm(day, parts);
}

bool nearWake() {
  long long now = time(nullptr);
  if (now < 1700000000) return false;
  Times t = times();
  if (t.off) return false;
  travel::Profile prof = profile();
  long long today = cal::dayStart(now);
  std::lock_guard<std::mutex> l(mu);
  if (pendingUntil) return true;
  for (long long d : {today, cal::nextDay(today)})
    if (health::nearWake(now, wakeAt(prof, d, t))) return true;
  return false;
}

// The evening before a trip or an early wake-up: a Discord note with the plan (from 21:00). And on
// the day, 15 minutes before leaving home for a trip, only if you're home: a reminder on Discord
// and the Echo, even outside its usual hours (like the wake-up alarm). Away: none.
static const int EVENING_MIN = 21 * 60;
static const long long LEAVE_NOTICE_S = 15 * 60;

static void travelNotes(const travel::Profile& prof, const Times& t, long long now) {
  if (!prof.on) return;
  long long today = cal::dayStart(now), tomorrow = cal::nextDay(today);
  static long eveningDay = 0;
  long tomorrowYmd = ymd(tomorrow + 12 * 3600);
  if (now >= today + EVENING_MIN * 60LL && eveningDay != tomorrowYmd) {
    std::vector<std::string> lines;
    long long wake;
    const cal::Event* why = nullptr;
    std::string whyTitle;
    {
      std::lock_guard<std::mutex> l(mu);
      wake = wakeAt(prof, tomorrow, t, &why);
      if (why) whyTitle = why->title;
      for (const auto& tp : travel::trips(prof, tomorrow, events)) lines.push_back(travel::describe(tp.first, tp.second));
    }
    eveningDay = tomorrowYmd;
    Preferences p;
    bool sent = false;
    if (p.begin(NS, false)) {
      sent = p.getInt("eve", 0) == (int32_t)tomorrowYmd;
      if (!sent) p.putInt("eve", (int32_t)tomorrowYmd);
      p.end();
    }
    if (!sent && (!lines.empty() || wake < tomorrow + t.defaultMin * 60LL)) {
      long long usual = tomorrow + t.defaultMin * 60LL;
      lines.insert(lines.begin(), "Wake-up tomorrow at " + hhmm(wake) + (whyTitle.empty() ? "" : " (for " + whyTitle + ")") +
                                      (wake < usual ? ", earlier than your usual " + hhmm(usual) : std::string()) + ".");
      relayproto::Extra extra;
      extra.color = "blue";
      relay::notify("e" + std::to_string(tomorrowYmd), "Tomorrow: " + cal::dayName(tomorrow + 12 * 3600), lines, {}, extra);
    }
  }
  static std::vector<std::string> reminded;
  std::vector<std::pair<cal::Event, travel::Plan>> ts;
  {
    std::lock_guard<std::mutex> l(mu);
    ts = travel::trips(prof, today, events);
  }
  for (const auto& tp : ts) {
    const travel::Plan& pl = tp.second;
    if (now < pl.leave - LEAVE_NOTICE_S || now > pl.leave) continue;
    std::string id = "g" + std::to_string((long)(pl.depart / 60)) + tp.first.uid.substr(0, 12);
    if (std::find(reminded.begin(), reminded.end(), id) != reminded.end()) continue;
    if (!home::atHome()) {  // away: already out, no reminder. Look again once: the phone may be asleep.
      static std::string looked;
      if (looked != id) {
        looked = id;
        home::lookNow();
      }
      continue;  // if the phone turns up before leaving time, the reminder still comes
    }
    reminded.push_back(id);
    if (reminded.size() > 20) reminded.erase(reminded.begin());
    relayproto::Extra extra;
    extra.color = "blue";
    relay::notify(id, "Time to get going", {travel::describe(tp.first, pl)}, {}, extra);  // pings, like the alarm
    std::string by = pl.trip->by.empty() ? std::string("λεωφορείο") : pl.trip->by;
    echo::say("leave reminder", {{"el", echo::speakable("Σε λίγο πρέπει να φύγεις για " + pl.trip->name + ". Φύγε στις " +
                                                         hhmm(pl.leave) + ", το " + by + " φεύγει στις " +
                                                         hhmm(pl.depart) + ".")}},
              true);  // like the alarm: also before the Echo's usual hours
  }
}

void tick(void (*freeLink)()) {
  static bool loaded = false;
  if (!loaded) {
    loaded = true;
    Preferences p;
    if (p.begin(NS, true)) {
      long last = (long)p.getInt("day", 0);
      p.end();
      std::lock_guard<std::mutex> l(mu);
      if (last) lastBriefDay = std::to_string(last);
    }
  }
  if (!timeOk()) return;
  long long now = time(nullptr);
  firePending(now);
  bool on = calendarOn();
  if (!on) {
    std::lock_guard<std::mutex> l(mu);
    if (calState != "off") {
      calState = "off";
      events.clear();
      note.clear();
      fetchedAt = 0;
    }
  }
  bool forced = wantRefresh.exchange(false);
  if (forced) listedAt = 0;  // asked for: look for new calendars too
  if (on && (forced || (now - fetchedAt > REFRESH_S && now - triedAt > RETRY_S))) {
    freeLink();
    triedAt = now;
    std::string why;
    if (!refresh(why)) console::error("calendar", why);
  }

  long seq = wantBrief.exchange(-1);
  if (seq >= 0) {
    send(seq, true, freeLink, false);
    return;
  }
  if (wantAlarm.exchange(false)) {
    send(0, true, freeLink, true);
    return;
  }
  Times t = times();
  if (t.off) return;
  travel::Profile prof = profile();
  long long today = cal::dayStart(now), wake;
  {
    std::lock_guard<std::mutex> l(mu);
    wake = wakeAt(prof, today, t);
  }
  travelNotes(prof, t, now);
  long day = ymd(today + 12 * 3600);
  static long lookedDay = 0;
  if (now >= wake - 5 * 60 && now < wake && lookedDay != day) {  // a fresh look for the phone first
    lookedDay = day;
    home::lookNow();
  }
  if (now < wake || now > wake + LATE_S) return;
  Preferences p;
  if (!p.begin(NS, false)) return;
  long last = (long)p.getInt("day", 0);
  if (last == day) {
    p.end();
    return;
  }
  p.putInt("day", (int32_t)day);  // before sending: a crash while writing it doesn't repeat it
  p.end();
  {
    std::lock_guard<std::mutex> l(mu);
    lastBriefDay = std::to_string(day);
  }
  send(0, false, freeLink, true, true);
}

void request(long seq) { wantBrief = seq < 0 ? 0 : seq; }

void requestRefresh() { wantRefresh = true; }

void requestAlarm() { wantAlarm = true; }

std::vector<cal::Event> eventsBetween(long long from, long long to) {
  std::vector<cal::Event> v;
  std::lock_guard<std::mutex> l(mu);
  for (const auto& e : events)
    if (e.start >= from && e.start <= to) v.push_back(e);
  return v;
}

std::string scheduleNote() {
  std::lock_guard<std::mutex> l(mu);
  return calState == "ok" ? note : "";
}

static std::string hhmm(long long t) {
  time_t tt = (time_t)t;
  struct tm lt;
  localtime_r(&tt, &lt);
  char b[8];
  snprintf(b, sizeof(b), "%02d:%02d", lt.tm_hour, lt.tm_min);
  return b;
}

std::string statusFields() {
  Times t = times();
  travel::Profile prof = profile();
  long long now = time(nullptr);
  std::lock_guard<std::mutex> l(mu);
  std::string s = ",\"calendar\":{\"state\":\"" + calState + "\",\"events\":" + std::to_string(events.size()) +
                  ",\"calendars\":" + std::to_string(calendarCount);
  if (fetchedAt) s += ",\"age_min\":" + std::to_string((now - fetchedAt) / 60);
  if (fetchedAt) s += ",\"read_at\":" + std::to_string(fetchedAt);
  if (!calError.empty()) s += ",\"err\":\"" + mime::jsonEscape(calError) + "\"";
  s += "},\"briefing\":{";
  if (t.off) {
    s += "\"off\":true";
  } else if (timeOk()) {
    long long today = cal::dayStart(now), wake = wakeAt(prof, today, t);
    if (now > wake + LATE_S || (!lastBriefDay.empty() && lastBriefDay == std::to_string(ymd(today + 12 * 3600)))) {
      long long next = cal::nextDay(today);
      wake = wakeAt(prof, next, t);
      s += "\"next\":\"tomorrow " + hhmm(wake) + "\"";
      today = next;
    } else {
      s += "\"next\":\"" + std::string(now >= wake ? "now " : "today ") + hhmm(wake) + "\"";
    }
    if (calState == "ok") s += std::string(",\"alarm\":") + (travel::needsAlarm(prof, today, events, t.leadMin) ? "true" : "false");
  } else {
    s += "\"next\":\"(waiting for the time)\"";
  }
  if (!lastBriefDay.empty()) s += ",\"last\":\"" + lastBriefDay + "\"";
  s += "}";
  return s;
}

}  // namespace briefing
