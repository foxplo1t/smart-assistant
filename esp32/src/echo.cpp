#include "echo.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "mime.h"

#ifdef ARDUINO
#include <Arduino.h>
#include <time.h>

#include <deque>
#include <mutex>

#include "briefing.h"
#include "console.h"
#include "home.h"
#include "relay_link.h"
#include "store.h"
#endif

namespace echo {

// ---- Greek for listening -----------------------------------------------------------

static const char* const UNITS[] = {"μηδέν", "ένα", "δύο", "τρία", "τέσσερα", "πέντε", "έξι", "επτά", "οκτώ", "εννιά"};
static const char* const UNITS_F[] = {"μηδέν", "μία", "δύο", "τρεις", "τέσσερις", "πέντε", "έξι", "επτά", "οκτώ", "εννιά"};
static const char* const TEENS[] = {"δέκα",      "έντεκα",    "δώδεκα",   "δεκατρία", "δεκατέσσερα",
                                    "δεκαπέντε", "δεκαέξι",   "δεκαεπτά", "δεκαοκτώ", "δεκαεννιά"};
static const char* const TENS[] = {"", "", "είκοσι", "τριάντα", "σαράντα", "πενήντα", "εξήντα", "εβδομήντα", "ογδόντα", "ενενήντα"};
static const char* const DAYS[] = {"την Κυριακή", "τη Δευτέρα", "την Τρίτη", "την Τετάρτη",
                                   "την Πέμπτη",  "την Παρασκευή", "το Σάββατο"};
static const char* const MONTHS[] = {"Ιανουαρίου", "Φεβρουαρίου", "Μαρτίου",   "Απριλίου", "Μαΐου",     "Ιουνίου",
                                     "Ιουλίου",    "Αυγούστου",   "Σεπτεμβρίου", "Οκτωβρίου", "Νοεμβρίου", "Δεκεμβρίου"};

std::string number(int n, bool feminine) {
  if (n < 0 || n > 99) return std::to_string(n);
  if (n < 10) return (feminine ? UNITS_F : UNITS)[n];
  if (n < 20) {
    if (feminine && n == 13) return "δεκατρείς";
    if (feminine && n == 14) return "δεκατέσσερις";
    return TEENS[n - 10];
  }
  std::string s = TENS[n / 10];
  if (n % 10) s += std::string(" ") + (feminine ? UNITS_F : UNITS)[n % 10];
  return s;
}

static std::string hourWord(int h) {
  h = ((h % 24) + 24) % 24;
  int h12 = h % 12 == 0 ? 12 : h % 12;
  return number(h12, true);
}

static const char* period(int h, int mi) {
  h = ((h % 24) + 24) % 24;
  if (h == 0) return mi == 0 ? "τα μεσάνυχτα" : "μετά τα μεσάνυχτα";
  if (h < 5) return "τα ξημερώματα";
  if (h < 12) return "το πρωί";
  if (h < 15) return "το μεσημέρι";
  if (h < 20) return "το απόγευμα";
  return "το βράδυ";
}

std::string timeWords(int h, int mi) {
  if (mi == 0) return hourWord(h) + " " + period(h, 0);
  if (mi == 15) return hourWord(h) + " και τέταρτο " + period(h, mi);
  if (mi == 30) return hourWord(h) + " και μισή " + period(h, mi);
  if (mi == 45) return hourWord(h + 1) + " παρά τέταρτο " + period(h + 1, 0);
  if (mi < 30) return hourWord(h) + " και " + number(mi, false) + " " + period(h, mi);
  return hourWord(h + 1) + " παρά " + number(60 - mi, false) + " " + period(h + 1, 0);
}

static std::string at(const std::string& words) {
  return (words.compare(0, strlen("μία"), "μία") == 0 ? "στη " : "στις ") + words;
}

std::string atTime(long long t) {
  cal::Local l = cal::local(t);
  return at(timeWords(l.h, l.mi));
}

std::string dayWords(long long t, long long now) {
  long long a = cal::dayStart(t), b = cal::dayStart(now);
  long diff = (long)((a - b + (a >= b ? 43200 : -43200)) / 86400);  // whole days, across summer time
  if (diff == 0) return "σήμερα";
  if (diff == 1) return "αύριο";
  if (diff == 2) return "μεθαύριο";
  if (diff == -1) return "χθες";
  cal::Local l = cal::local(t);
  return std::string(DAYS[l.wday]) + " " + (l.d == 1 ? std::string("πρώτη") : number(l.d, true)) + " " +
         MONTHS[l.mo - 1];
}

bool hasGreek(const std::string& s) {
  for (size_t i = 0; i + 1 < s.size(); i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == 0xCE || c == 0xCF) return true;  // U+0380..U+03FF
    if (c == 0xE1 && (unsigned char)s[i + 1] >= 0xBC && (unsigned char)s[i + 1] <= 0xBF) return true;  // polytonic
  }
  return false;
}

static bool hasLatin(const std::string& s) {
  for (char c : s)
    if (isalpha((unsigned char)c)) return true;
  return false;
}

// "HH:MM" at s[i] (1-2 hour digits)? Sets h, mi and the length.
static bool timeAt(const std::string& s, size_t i, int& h, int& mi, size_t& len) {
  if (i > 0 && (isdigit((unsigned char)s[i - 1]) || s[i - 1] == ':')) return false;
  size_t j = i;
  while (j < s.size() && j - i < 2 && isdigit((unsigned char)s[j])) j++;
  if (j == i || j + 2 >= s.size() || s[j] != ':' || !isdigit((unsigned char)s[j + 1]) ||
      !isdigit((unsigned char)s[j + 2]))
    return false;
  if (j + 3 < s.size() && isdigit((unsigned char)s[j + 3])) return false;
  h = atoi(s.substr(i, j - i).c_str());
  mi = atoi(s.substr(j + 1, 2).c_str());
  if (h > 23 || mi > 59) return false;
  len = j + 3 - i;
  return true;
}

static std::string speakableAs(const std::string& in, bool greek) {
  // Words that are links or addresses go first.
  std::string s;
  size_t i = 0;
  while (i < in.size()) {
    size_t end = in.find_first_of(" \t\r\n", i);
    if (end == std::string::npos) end = in.size();
    std::string w = in.substr(i, end - i);
    std::string lw = w;
    for (auto& c : lw) c = (char)tolower((unsigned char)c);
    bool drop = lw.find("http://") != std::string::npos || lw.find("https://") != std::string::npos ||
                lw.compare(0, 4, "www.") == 0 || w.find('@') != std::string::npos;
    if (!drop) s += w;
    s += ' ';
    i = end + 1;
  }
  std::string out;
  for (size_t k = 0; k < s.size();) {
    int h = 0, mi = 0, h2 = 0, mi2 = 0;
    size_t len = 0, len2 = 0;
    if (greek && isdigit((unsigned char)s[k]) && timeAt(s, k, h, mi, len)) {
      size_t dash = k + len;
      if (dash < s.size() && s[dash] == '-' && timeAt(s, dash + 1, h2, mi2, len2)) {
        out += "από " + timeWords(h, mi) + " έως " + timeWords(h2, mi2);
        k = dash + 1 + len2;
      } else {
        out += timeWords(h, mi);
        k += len;
      }
      continue;
    }
    unsigned char c = (unsigned char)s[k];
    if (c == 0xE2 && k + 2 < s.size() && (unsigned char)s[k + 1] == 0x86 && (unsigned char)s[k + 2] == 0x92) {  // →
      out += greek ? " προς " : " to ";
      k += 3;
      continue;
    }
    if (c == 0xC2 && k + 1 < s.size() && ((unsigned char)s[k + 1] == 0xAB || (unsigned char)s[k + 1] == 0xBB)) {  // « »
      out += ' ';
      k += 2;
      continue;
    }
    if (c == '&') {
      out += greek ? " και " : " and ";
    } else if (c == '%') {
      out += greek ? " τοις εκατό" : " percent";
    } else if (strchr("|()[]{}*_#<>\"/\\~^=`", c) || c < 0x20) {
      out += ' ';
    } else {
      out += (char)c;
    }
    k++;
  }
  // One space at a time, none at the ends.
  std::string tidy;
  for (char c : out) {
    if (c == ' ' && (tidy.empty() || tidy.back() == ' ')) continue;
    tidy += c;
  }
  while (!tidy.empty() && tidy.back() == ' ') tidy.pop_back();
  return tidy;
}

std::string speakable(const std::string& s) { return speakableAs(s, true); }

Part part(const std::string& text) {
  bool greek = hasGreek(text) || !hasLatin(text);
  return {greek ? "el" : "en", speakableAs(text, greek)};
}

// ---- what is said --------------------------------------------------------------------

static void add(std::vector<Part>& v, const std::string& text) {
  Part p = part(text);
  if (!p.text.empty()) v.push_back(p);
}

std::vector<Part> emailParts(const std::string& fromName, const std::string& summary) {
  std::vector<Part> v = {{"el", "Επείγον μήνυμα από"}};
  add(v, fromName.empty() ? "άγνωστο αποστολέα." : fromName + ".");
  add(v, summary);
  return v;
}

std::vector<Part> reminderParts(const cal::Event& e, long long now) {
  long mins = (long)((e.start - now + 30) / 60);
  std::string when = mins >= 25 && mins <= 35 ? "Σε μισή ώρα" : mins >= 55 && mins <= 65 ? "Σε μία ώρα"
                     : mins == 1 ? "Σε ένα λεπτό" : "Σε " + number((int)mins, false) + " λεπτά";
  std::vector<Part> v = {{"el", when + ", " + atTime(e.start) + ":"}};
  add(v, e.title + ".");
  if (!e.location.empty()) add(v, e.location + ".");
  return v;
}

std::vector<Part> wakeParts(long long now, size_t eventsToday) {
  cal::Local l = cal::local(now);
  std::string s = "Καλημέρα! Είναι " + timeWords(l.h, l.mi) + ". ";
  if (eventsToday == 0) s += "Δεν έχεις τίποτα στο ημερολόγιο σήμερα.";
  else if (eventsToday == 1) s += "Έχεις ένα πράγμα στο ημερολόγιο σήμερα.";
  else s += "Έχεις " + number((int)eventsToday, false) + " πράγματα στο ημερολόγιο σήμερα.";
  s += " Η ενημέρωση είναι στο Ντίσκορντ.";
  return {{"el", s}};
}

// ---- when ----------------------------------------------------------------------------

static bool hm(const std::string& s, int& m) {
  int h = 0, mi = 0;
  size_t len = 0;
  std::string t = s;
  while (!t.empty() && t[0] == ' ') t.erase(0, 1);
  while (!t.empty() && t.back() == ' ') t.pop_back();
  if (!timeAt(t, 0, h, mi, len) || len != t.size()) return false;
  m = h * 60 + mi;
  return true;
}

bool parseHours(const std::string& s, Hours& h) {
  size_t dash = s.find('-');
  if (dash == std::string::npos) return false;
  Hours x;
  if (!hm(s.substr(0, dash), x.from) || !hm(s.substr(dash + 1), x.to) || x.from == x.to) return false;
  h = x;
  return true;
}

bool inHours(const Hours& h, int m) {
  if (h.from < h.to) return m >= h.from && m < h.to;
  return m >= h.from || m < h.to;  // across midnight
}

std::string body(const std::string& id, long long made, bool alarm, const std::vector<Part>& parts, bool first) {
  std::string s = "{\"id\":\"" + mime::jsonEscape(id) + "\",\"made\":" + std::to_string(made) +
                  ",\"alarm\":" + (alarm ? "true" : "false") + (first ? ",\"first\":true" : "") + ",\"parts\":[";
  for (size_t i = 0; i < parts.size(); i++)
    s += std::string(i ? "," : "") + "{\"lang\":\"" + (parts[i].lang == "en" ? "en" : "el") + "\",\"text\":\"" +
         mime::jsonEscape(mime::truncateUtf8(parts[i].text, 2000)) + "\"}";
  return s + "]}";
}

std::string musicBody(const std::string& id, long long made) {
  return "{\"id\":\"" + mime::jsonEscape(id) + "\",\"made\":" + std::to_string(made) + ",\"music\":true}";
}

// ---- on the board --------------------------------------------------------------------

#ifdef ARDUINO

static const long long LEAD_S = 30 * 60;      // event reminders
static const long long ALARM_AGAIN_S = 5 * 60;
static const int ALARM_PLAYS = 3;
static const size_t REMINDED_MAX = 60;

static std::mutex mu;  // guards the fields below
static unsigned long said = 0, skipped = 0, counter = 0;
static std::string lastSkip, lastError;
static bool alarmOn = false;
static int alarmPlays = 0;
static long long alarmNext = 0;
static long long musicAt = 0;  // when to start the wake-up music (0: not planned)
static std::string alarmDay;
static std::vector<Part> alarmParts;
static std::deque<std::string> reminded;  // relay task only

bool active() {
  std::lock_guard<std::mutex> l(mu);
  return alarmOn || musicAt != 0;
}

bool enabled() {
  Hours h;
  return parseHours(store::getSetting("echo"), h);
}

static std::string nextId() {
  std::lock_guard<std::mutex> l(mu);
  return "s" + std::to_string(++counter) + "-" + std::to_string((long)(time(nullptr) % 100000));
}

static void skip(const std::string& why) {
  std::lock_guard<std::mutex> l(mu);
  skipped++;
  lastSkip = why;
}

static void send(const std::vector<Part>& parts, bool alarm, bool first = false) {
  if (parts.empty()) return;
  std::string id = nextId();
  relay::say(id, body(id, time(nullptr), alarm, parts, first));
  std::lock_guard<std::mutex> l(mu);
  said++;
}

static bool now_inHours() {
  Hours h;
  if (!parseHours(store::getSetting("echo"), h)) return false;
  cal::Local l = cal::local(time(nullptr));
  return inHours(h, l.h * 60 + l.mi);
}

void say(const std::string& why, const std::vector<Part>& parts, bool anyHour) {
  if (!enabled() || parts.empty()) return;
  if (!home::atHome()) return skip(why + ": away");
  if (!anyHour && !now_inHours()) return skip(why + ": outside your hours");
  send(parts, false);
}

bool alarmWanted() { return enabled() && home::atHome(); }

void startAlarm(const std::string& day, const std::vector<Part>& parts) {
  if (!alarmWanted() || parts.empty()) return;
  {
    std::lock_guard<std::mutex> l(mu);
    alarmOn = true;
    alarmPlays = 1;
    alarmNext = time(nullptr) + ALARM_AGAIN_S;
    alarmDay = day;
    alarmParts = parts;
    musicAt = 0;
  }
  send(parts, true, true);
  console::emit("{\"evt\":\"echo\",\"did\":\"alarm\"}");
}

bool stopAlarm() {
  std::lock_guard<std::mutex> l(mu);
  bool was = alarmOn;
  alarmOn = false;
  alarmParts.clear();
  return was;
}

bool test(const std::string& text) {
  if (!enabled()) return false;
  std::vector<Part> v;
  add(v, text);
  if (v.empty()) return false;
  send(v, false);
  return true;
}

void tick() {
  long long now = time(nullptr);
  if (now < 1700000000 || !enabled()) return;
  // The wake-up music, once the alarm and the briefing have played.
  bool music = false;
  {
    std::lock_guard<std::mutex> l(mu);
    if (musicAt && now >= musicAt) {
      musicAt = 0;
      music = true;
    }
  }
  if (music) {
    std::string id = nextId();
    relay::say(id, musicBody(id, time(nullptr)));
    console::emit("{\"evt\":\"echo\",\"did\":\"music\"}");
  }

  // The alarm again, until "I'm up" (or you've left).
  std::vector<Part> again;
  {
    std::lock_guard<std::mutex> l(mu);
    if (alarmOn && now >= alarmNext) {
      if (alarmPlays >= ALARM_PLAYS) {
        alarmOn = false;
      } else {
        alarmPlays++;
        alarmNext = now + ALARM_AGAIN_S;
        again = alarmParts;
      }
    }
  }
  if (!again.empty()) {
    if (home::atHome()) send(again, true);
    else stopAlarm();
  }

  // Reminders before timed events (once a minute is enough).
  static long long lastLook = 0;
  if (now - lastLook < 60) return;
  lastLook = now;
  for (const auto& e : briefing::eventsBetween(now + 5 * 60, now + LEAD_S)) {
    if (e.allDay || cal::isWakeEvent(e) || e.start <= now) continue;
    std::string key = e.uid + "@" + std::to_string(e.start);
    bool done = false;
    for (const auto& k : reminded)
      if (k == key) done = true;
    if (done) continue;
    if (!home::atHome() || !now_inHours()) continue;  // maybe later, if you get home before it
    reminded.push_back(key);
    if (reminded.size() > REMINDED_MAX) reminded.pop_front();
    send(reminderParts(e, now), false);
  }
}

void result(bool ok, const std::string& err, long musicAfter) {
  std::lock_guard<std::mutex> l(mu);
  lastError = ok ? "" : mime::truncateUtf8(err, 160);
  if (ok && musicAfter > 0 && musicAfter < 15 * 60) {
    // The music keeps going until you say "Alexa, stop": the alarm doesn't come back over it.
    musicAt = time(nullptr) + musicAfter;
    alarmOn = false;
  }
  if (!ok) console::error("echo", err);
}

std::string statusFields() {
  std::string hours = store::getSetting("echo");
  Hours h;
  bool on = parseHours(hours, h);
  std::lock_guard<std::mutex> l(mu);
  std::string s = ",\"echo\":{\"on\":" + std::string(on ? "true" : "false");
  if (on) s += ",\"hours\":\"" + mime::jsonEscape(hours) + "\"";
  s += ",\"said\":" + std::to_string(said) + ",\"skipped\":" + std::to_string(skipped);
  if (alarmOn) s += ",\"alarm\":true";
  if (!lastSkip.empty()) s += ",\"last_skip\":\"" + mime::jsonEscape(lastSkip) + "\"";
  if (!lastError.empty()) s += ",\"err\":\"" + mime::jsonEscape(lastError) + "\"";
  return s + "}";
}

#endif

}  // namespace echo
