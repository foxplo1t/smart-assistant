#include "news.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>

#include "json_lite.h"
#include "mime.h"

#ifdef ARDUINO
#include <Arduino.h>
#include <LittleFS.h>
#include <esp_attr.h>
#include <time.h>

#include <atomic>
#include <deque>
#include <mutex>
#include <new>
#include <stdexcept>

#include "briefing.h"
#include "console.h"
#include "crash.h"
#include "health.h"
#include "relay_link.h"
#include "school.h"
#include "store.h"
#endif

namespace news {

// ---- text ------------------------------------------------------------------------------------

static void putUtf8(std::string& o, unsigned long cp) {
  if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return;
  if (cp < 0x80) {
    o += (char)cp;
  } else if (cp < 0x800) {
    o += (char)(0xC0 | (cp >> 6));
    o += (char)(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    o += (char)(0xE0 | (cp >> 12));
    o += (char)(0x80 | ((cp >> 6) & 0x3F));
    o += (char)(0x80 | (cp & 0x3F));
  } else {
    o += (char)(0xF0 | (cp >> 18));
    o += (char)(0x80 | ((cp >> 12) & 0x3F));
    o += (char)(0x80 | ((cp >> 6) & 0x3F));
    o += (char)(0x80 | (cp & 0x3F));
  }
}

static std::string lowerAscii(std::string s) {
  for (auto& c : s) c = (char)tolower((unsigned char)c);
  return s;
}

// The tag's name in lower case: "p", "/p", "br", "a" ...
static std::string tagName(const std::string& html, size_t lt) {
  size_t i = lt + 1, j = i;
  if (j < html.size() && html[j] == '/') j++;
  while (j < html.size() && (isalnum((unsigned char)html[j]))) j++;
  return lowerAscii(html.substr(i, j - i));
}

std::string preview(const std::string& text, const std::string& title, size_t maxBytes) {
  // One paragraph: line breaks and runs of spaces become single spaces.
  std::string s;
  for (char c : text) {
    if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    if (c == ' ' && (s.empty() || s.back() == ' ')) continue;
    s += c;
  }
  while (!s.empty() && s.back() == ' ') s.pop_back();
  // The post often starts with its own title: don't say it twice.
  if (!title.empty() && s.compare(0, title.size(), title) == 0) {
    s.erase(0, title.size());
    size_t a = s.find_first_not_of(" .:-");
    s.erase(0, a == std::string::npos ? s.size() : a);
  }
  // WordPress's own cut ("[…]", "[...]") and a trailing "..." go.
  for (const char* tail : {"[\xE2\x80\xA6]", "[...]", "\xE2\x80\xA6", "..."}) {
    size_t n = strlen(tail);
    if (s.size() >= n && s.compare(s.size() - n, n, tail) == 0) {
      s.erase(s.size() - n);
      while (!s.empty() && s.back() == ' ') s.pop_back();
    }
  }
  if (s.size() <= maxBytes) return s;
  std::string cut = mime::truncateUtf8(s, maxBytes);
  // End at the last full sentence if that keeps at least half; else at a word, with an ellipsis.
  size_t end = std::string::npos;
  for (size_t i = 0; i + 1 < cut.size(); i++)
    if ((cut[i] == '.' || cut[i] == '!' || cut[i] == '?' || cut[i] == ';') && cut[i + 1] == ' ') end = i + 1;
  if (end != std::string::npos && end >= maxBytes / 2) return cut.substr(0, end);
  size_t sp = cut.rfind(' ');
  if (sp != std::string::npos && sp >= maxBytes / 2) cut.erase(sp);
  while (!cut.empty() && strchr(" ,:-", cut.back())) cut.pop_back();
  return cut + "\xE2\x80\xA6";
}

std::string htmlText(const std::string& html, size_t maxBytes) {
  std::string o;
  for (size_t i = 0; i < html.size() && o.size() < maxBytes + 8;) {
    char c = html[i];
    if (c == '<') {
      size_t gt = html.find('>', i);
      if (gt == std::string::npos) break;
      std::string t = tagName(html, i);
      if (t == "script" || t == "style") {
        size_t close = html.find("</" + t, gt);
        gt = close == std::string::npos ? html.size() - 1 : html.find('>', close);
        if (gt == std::string::npos) break;
      } else if (t == "br" || t == "/p" || t == "/div" || t == "/li" || t == "/tr" || t == "/h1" || t == "/h2" ||
                 t == "/h3" || t == "/h4") {
        o += '\n';
      } else if (t == "/td" || t == "/th") {
        o += ' ';
      }
      i = gt + 1;
      continue;
    }
    if (c == '&') {
      size_t semi = html.find(';', i);
      if (semi != std::string::npos && semi - i <= 10) {
        std::string e = html.substr(i + 1, semi - i - 1);
        bool done = true;
        if (e == "amp") o += '&';
        else if (e == "lt") o += '<';
        else if (e == "gt") o += '>';
        else if (e == "quot") o += '"';
        else if (e == "apos") o += '\'';
        else if (e == "nbsp") o += ' ';
        else if (e.size() > 1 && e[0] == '#' && (e[1] == 'x' || e[1] == 'X')) putUtf8(o, strtoul(e.c_str() + 2, nullptr, 16));
        else if (e.size() > 1 && e[0] == '#') putUtf8(o, strtoul(e.c_str() + 1, nullptr, 10));
        else done = false;
        if (done) {
          i = semi + 1;
          continue;
        }
      }
    }
    o += c == '\r' || c == '\t' || c == '\n' ? ' ' : c;  // in HTML a new line is just a space
    i++;
  }
  // Tidy: no-break spaces become spaces; runs of spaces and blank lines shrink.
  std::string t;
  for (size_t i = 0; i < o.size(); i++) {
    if ((unsigned char)o[i] == 0xC2 && i + 1 < o.size() && (unsigned char)o[i + 1] == 0xA0) {
      o[i + 1] = ' ';
      continue;
    }
    char c = o[i];
    if (c == ' ' && (t.empty() || t.back() == ' ' || t.back() == '\n')) continue;
    if (c == '\n') {
      while (!t.empty() && t.back() == ' ') t.pop_back();
      if (t.empty() || (t.size() >= 2 && t[t.size() - 1] == '\n' && t[t.size() - 2] == '\n')) continue;
    }
    t += c;
  }
  while (!t.empty() && (t.back() == ' ' || t.back() == '\n')) t.pop_back();
  return mime::truncateUtf8(t, maxBytes);
}

std::vector<std::string> pdfLinks(const std::string& html) {
  std::vector<std::string> v;
  for (size_t at = 0; v.size() < 2 && (at = html.find("href=", at)) != std::string::npos;) {
    at += 5;
    if (at >= html.size()) break;
    char q = html[at];
    if (q != '"' && q != '\'') continue;
    size_t end = html.find(q, at + 1);
    if (end == std::string::npos) break;
    std::string u = html.substr(at + 1, end - at - 1);
    at = end;
    std::string lu = lowerAscii(u);
    bool site = lu.rfind("https://www.ict.ihu.gr/", 0) == 0 || lu.rfind("https://ict.ihu.gr/", 0) == 0;
    if (!site || lu.size() < 5 || lu.compare(lu.size() - 4, 4, ".pdf") != 0) continue;
    if (u.find_first_of(" \"<>\\") != std::string::npos) continue;
    if (std::find(v.begin(), v.end(), u) == v.end()) v.push_back(u);
  }
  return v;
}

bool aboutTimetable(const std::string& title, const std::string& text) {
  static const char* const WORDS[] = {"ΠΡΟΓΡΑΜΜΑ ΜΑΘΗΜΑΤΩΝ", "Πρόγραμμα μαθημάτων", "πρόγραμμα μαθημάτων",
                                      "Πρόγραμμα Μαθημάτων", "ΩΡΟΛΟΓΙΟ", "Ωρολόγιο", "ωρολόγιο",
                                      "ΑΝΑΠΛΗΡΩΣ", "Αναπληρώσ", "αναπληρώσ", "ΑΝΑΠΛΗΡΩΣΗ", "Αναπλήρωσ", "αναπλήρωσ",
                                      "ΕΡΓΑΣΤΗΡΙ", "Εργαστήρι", "εργαστήρι"};
  std::string s = title + "\n" + text.substr(0, 1500);
  for (const char* w : WORDS)
    if (s.find(w) != std::string::npos) return true;
  return false;
}

uint32_t hashOf(const std::string& s) {
  uint32_t h = 2166136261u;
  for (unsigned char c : s) {
    h ^= c;
    h *= 16777619u;
  }
  return h;
}

// ---- posts -----------------------------------------------------------------------------------

static bool postOf(const json::Value& v, Post& p) {
  if (v.type != json::Value::Obj) return false;
  const json::Value* id = v.get("id");
  if (!id || id->type != json::Value::Num || id->n <= 0) return false;
  p = Post();
  p.id = (long)id->n;
  p.date = v.str("date_gmt");
  p.modified = v.str("modified_gmt");
  p.link = v.str("link");
  if (const json::Value* t = v.get("title")) p.title = htmlText(t->str("rendered"), 300);
  if (const json::Value* e = v.get("excerpt")) p.excerpt = htmlText(e->str("rendered"), 600);
  return !p.modified.empty();
}

bool parsePosts(const std::string& json, std::vector<Post>& out) {
  out.clear();
  json::Value v;
  if (!json::parse(json, v)) return false;
  if (v.type == json::Value::Obj) {  // one post
    Post p;
    if (!postOf(v, p)) return false;
    out.push_back(p);
    return true;
  }
  if (v.type != json::Value::Arr) return false;
  for (const auto& it : v.arr) {
    Post p;
    if (postOf(it, p)) out.push_back(p);
  }
  return true;
}

bool parseContent(const std::string& json, std::string& html) {
  json::Value v;
  html.clear();
  if (!json::parse(json, v) || v.type != json::Value::Obj) return false;
  const json::Value* c = v.get("content");
  if (!c) return false;
  html = c->str("rendered");
  return true;
}

// ---- exams -----------------------------------------------------------------------------------

void EvtsFilter::feed(const char* data, size_t n, std::string& out) {
  static const std::string START = "var evts = ", END = "];";
  if (phase_ == 2) return;
  pend_.append(data, n);
  if (phase_ == 0) {
    size_t p = pend_.find(START);
    if (p == std::string::npos) {
      if (pend_.size() > START.size()) pend_.erase(0, pend_.size() - (START.size() - 1));
      return;
    }
    pend_.erase(0, p + START.size());
    phase_ = 1;
  }
  size_t e = pend_.find(END);
  if (e == std::string::npos) {
    size_t keep = std::min(pend_.size(), END.size() - 1);
    out.append(pend_, 0, pend_.size() - keep);
    pend_.erase(0, pend_.size() - keep);
    return;
  }
  out.append(pend_, 0, e + 1);  // up to and with the ']'
  pend_.clear();
  phase_ = 2;
}

void EvtsFilter::finish(std::string&) { pend_.clear(); }

// When a post last changed for us: its last edit, or its publication if later. A post written
// earlier and scheduled keeps its old edit time when it goes up (seen 2026-12-11: written 20:11,
// published 08:30), so the edit time alone could fall behind the watermark and the post be missed.
const std::string& changedAt(const Post& p) { return p.date > p.modified ? p.date : p.modified; }

long long isoTime(const std::string& s) {
  // 2026-01-19T09:00:00+02:00 (the seconds and the zone may be missing; no zone = Greek time)
  if (s.size() < 16 || s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':') return 0;
  int y = atoi(s.substr(0, 4).c_str()), mo = atoi(s.substr(5, 2).c_str()), d = atoi(s.substr(8, 2).c_str());
  int h = atoi(s.substr(11, 2).c_str()), mi = atoi(s.substr(14, 2).c_str()), sec = 0;
  size_t z = 16;
  if (s.size() >= 19 && s[16] == ':') {
    sec = atoi(s.substr(17, 2).c_str());
    z = 19;
    if (z < s.size() && s[z] == '.') {  // fractions of a second: 09:00:00.000Z
      z++;
      while (z < s.size() && isdigit((unsigned char)s[z])) z++;
    }
  }
  if (!cal::validDate(y, mo, d) || h > 23 || mi > 59 || sec > 59) return 0;
  if (z >= s.size()) return cal::fromLocal(y, mo, d, h, mi) + sec;
  int off = 0;
  if (s[z] == '+' || s[z] == '-') {
    if (s.size() < z + 6 || s[z + 3] != ':') return 0;
    off = atoi(s.substr(z + 1, 2).c_str()) * 3600 + atoi(s.substr(z + 4, 2).c_str()) * 60;
    if (s[z] == '-') off = -off;
  } else if (s[z] != 'Z') {
    return 0;
  }
  char b[24];
  snprintf(b, sizeof(b), "X:%04d%02d%02dT%02d%02d%02dZ", y, mo, d, h, mi, sec);
  long long t = 0;
  bool isDate = false;
  if (!cal::lineTime(b, t, isDate)) return 0;
  return t - off;
}

// The top-level {...} items of a JSON array, as (start, length) spans (strings and escapes
// respected). False if the text isn't an array or is cut off.
static bool arrayObjects(const std::string& s, std::vector<std::pair<size_t, size_t>>& spans) {
  size_t i = s.find_first_not_of(" \t\r\n");
  if (i == std::string::npos || s[i] != '[') return false;
  int depth = 0;
  bool inStr = false, esc = false;
  size_t start = 0;
  for (; i < s.size(); i++) {
    char c = s[i];
    if (inStr) {
      if (esc) esc = false;
      else if (c == '\\') esc = true;
      else if (c == '"') inStr = false;
      continue;
    }
    if (c == '"') inStr = true;
    else if (c == '[' || c == '{') {
      if (depth == 1 && c == '{') start = i;
      depth++;
    } else if (c == ']' || c == '}') {
      depth--;
      if (depth == 1 && c == '}') spans.push_back({start, i - start + 1});
      if (depth == 0) return true;
    }
  }
  return false;
}

bool parseExams(const std::string& evtsJson, std::vector<Exam>& out) {
  out.clear();
  std::vector<std::pair<size_t, size_t>> spans;
  if (!arrayObjects(evtsJson, spans)) return false;
  for (const auto& sp : spans) {
    json::Value it;  // one event's parse tree at a time: the whole list's didn't fit beside TLS
    if (!json::parse(evtsJson.substr(sp.first, sp.second), it) || it.type != json::Value::Obj) continue;
    Exam e;
    const json::Value* x = it.get("extendedProps");
    e.subject = htmlText(x ? x->str("title") : it.str("title"), 200);
    if (x) {
      e.desc = htmlText(x->str("desc"), 300);
      e.semester = x->str("semester");
    }
    e.start = isoTime(it.str("start"));
    e.end = isoTime(it.str("end"));
    if (e.subject.empty() || !e.start) continue;
    if (e.end <= e.start || e.end - e.start > 12 * 3600) e.end = e.start + 2 * 3600;
    out.push_back(e);
  }
  return true;
}

static std::string trim(const std::string& s) {
  size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
  return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::vector<std::string> subjectsOf(const std::string& setting) {
  std::vector<std::string> v;
  size_t a = 0;
  for (;;) {
    size_t b = setting.find(';', a);
    std::string s = trim(setting.substr(a, b == std::string::npos ? std::string::npos : b - a));
    if (!s.empty()) v.push_back(s);
    if (b == std::string::npos) break;
    a = b + 1;
  }
  return v;
}

bool wanted(const Exam& e, const std::vector<std::string>& subjects) {
  if (std::find(subjects.begin(), subjects.end(), e.subject) == subjects.end()) return false;
  // "(ΠΣ ΤΕΙ)" alone is the old programme's exam; yours says "ΠΣ Πανεπιστημίου", or names none.
  return e.desc.find("ΠΣ Πανεπιστημίου") != std::string::npos || e.desc.find("ΠΣ") == std::string::npos;
}

std::string examRoom(const std::string& desc) {
  std::string d = trim(desc);
  if (!d.empty() && d[0] == '(') {  // skip the programme part, brackets inside it included
    int depth = 0;
    size_t i = 0;
    for (; i < d.size(); i++) {
      if (d[i] == '(') depth++;
      else if (d[i] == ')' && --depth == 0) break;
    }
    d = i < d.size() ? trim(d.substr(i + 1)) : "";
  }
  std::string o;
  for (char c : d)
    if (!(c == ' ' && !o.empty() && o.back() == ' ')) o += c;
  return mime::truncateUtf8(o, 80);
}

// ---- on the board ----------------------------------------------------------------------------

#ifdef ARDUINO

static const char* SITE = "https://www.ict.ihu.gr";
static const char* LIST_PATH =
    "/wp-json/wp/v2/posts?per_page=8&orderby=modified&_fields=id,date_gmt,modified_gmt,link,title,excerpt";
static const char* EXAM_PATH = "/exam_period/";
static const char* STATE_FILE = "/news.json";
static const long long POSTS_EVERY = 30 * 60, EXAMS_EVERY = 6 * 3600, RETRY = 20 * 60;
static const size_t PER_POLL = 3;    // posts handled per poll (the rest next time)
static const size_t KEEP_POSTS = 40;  // posts remembered (to tell an edit from a new one)

struct Seen {
  long id;
  uint32_t hash;  // 0: seen in the list only, text unknown
};
struct Known {  // an exam proposed to you
  std::string subject, room, rec;
  long long start, end;
};

static std::mutex mu;  // guards the fields below
static bool loaded = false;
static std::string watermark;  // the newest modified_gmt handled
static std::vector<Seen> seen;
static std::vector<Known> known;
static std::deque<std::pair<long long, std::string>> lately;  // (when, "New: title")
static long long postsAt = 0, examsAt = 0;  // last poll (success or not)
static long long nextPosts = 0, nextExams = 0;
// After running out of memory on the site, leave it alone for a while (6 h, 12 h, then a day).
// Kept in RTC memory across the restart that follows: before, every start read the site again,
// ran out again and restarted, about every 15 minutes.
static const uint32_t OOM_MAGIC = 0x4e4f4f4d;  // "NOOM"
RTC_NOINIT_ATTR static uint32_t oomMagic;
RTC_NOINIT_ATTR static long long oomUntil;
RTC_NOINIT_ATTR static int32_t oomCount;
static size_t postsSeen = 0, examsFound = 0;
static std::string postsErr, examsErr;
static std::atomic<bool> wantPoll{false};
static const char* step = "";  // what the poll was doing (named in an out-of-memory error)
static std::atomic<long> wantCheck{0};

static void load() {
  if (loaded) return;
  loaded = true;
  File f = LittleFS.open(STATE_FILE, "r");
  if (!f) return;
  size_t size = std::min<size_t>(f.size(), 16 * 1024);
  std::string s(size, '\0');
  size_t got = size ? f.read((uint8_t*)&s[0], size) : 0;
  f.close();
  s.resize(got);
  json::Value v;
  if (!json::parse(s, v) || v.type != json::Value::Obj) return;
  watermark = v.str("mod");
  if (const json::Value* a = v.get("posts"))
    for (const auto& p : a->arr) seen.push_back({p.num("id"), (uint32_t)(unsigned long)p.num("h")});
  if (const json::Value* a = v.get("exams"))
    for (const auto& e : a->arr)
      known.push_back({e.str("s"), e.str("rm"), e.str("rec"), (long long)e.num("st"), (long long)e.num("en")});
}

static void save() {
  std::string s = "{\"mod\":\"" + mime::jsonEscape(watermark) + "\",\"posts\":[";
  for (size_t i = 0; i < seen.size(); i++)
    s += std::string(i ? "," : "") + "{\"id\":" + std::to_string(seen[i].id) + ",\"h\":" + std::to_string(seen[i].hash) + "}";
  s += "],\"exams\":[";
  for (size_t i = 0; i < known.size(); i++)
    s += std::string(i ? "," : "") + "{\"s\":\"" + mime::jsonEscape(known[i].subject) + "\",\"rm\":\"" +
         mime::jsonEscape(known[i].room) + "\",\"rec\":\"" + mime::jsonEscape(known[i].rec) +
         "\",\"st\":" + std::to_string(known[i].start) + ",\"en\":" + std::to_string(known[i].end) + "}";
  s += "]}";
  File f = LittleFS.open(STATE_FILE, "w");
  if (!f) return;
  f.write((const uint8_t*)s.data(), s.size());
  f.close();
}

static int get(const std::string& path, std::string& reply, size_t cap, std::string& err,
               cal::StreamFilter* filter = nullptr, size_t reserve = 0) {
  briefing::Dav d;
  d.method = "GET";
  d.url = std::string(SITE) + path;
  d.auth = false;  // never send the iCloud password to the department site
  d.filter = filter;
  d.http10 = true;  // the site answers in chunks, which the board's HTTP client reads badly
  d.reserve = reserve;
  return briefing::dav(d, reply, cap, err);
}

static std::string why(int code, const std::string& err) {
  return code < 0 ? err : "the site answered HTTP " + std::to_string(code);
}

static void remember(long id, uint32_t hash) {
  for (auto& s : seen)
    if (s.id == id) {
      s.hash = hash;
      return;
    }
  seen.push_back({id, hash});
  if (seen.size() > KEEP_POSTS) seen.erase(seen.begin());
}

static const Seen* findSeen(long id) {
  for (const auto& s : seen)
    if (s.id == id) return &s;
  return nullptr;
}

static std::string hex8(uint32_t h) {
  char b[12];
  snprintf(b, sizeof(b), "%08lx", (unsigned long)h);
  return b;
}

// One post: Discord, then the calendar check. forced: even if its text didn't change.
static void handle(const Post& p, bool forced) {
  step = "a post";
  std::string reply, err, html;
  int code = get("/wp-json/wp/v2/posts/" + std::to_string(p.id) + "?_fields=content", reply, 64 * 1024, err);
  if (code != 200 || !parseContent(reply, html)) html.clear();
  reply.clear();
  reply.shrink_to_fit();
  uint32_t h = hashOf(html.empty() ? p.title + p.excerpt : html);
  if (h == 0) h = 1;
  bool updated;
  {
    std::lock_guard<std::mutex> l(mu);
    const Seen* before = findSeen(p.id);
    if (before && before->hash == h && !forced) return;  // a save that changed nothing in the text
    updated = before != nullptr;
  }
  std::string text = html.empty() ? p.excerpt : htmlText(html, 6000);
  std::vector<std::string> pdfs = aboutTimetable(p.title, text) ? pdfLinks(html) : std::vector<std::string>();
  html.clear();
  html.shrink_to_fit();

  // The card: the post's title (opens it), a short preview that ends at a sentence, the time it
  // was posted, and an Open button; no raw address.
  std::vector<std::string> lines;
  std::string pv = preview(text.empty() ? p.excerpt : text, p.title, 600);  // about 300 Greek letters
  if (!pv.empty()) lines.push_back(pv);
  relayproto::Extra x;
  x.color = "teal";
  x.silent = true;
  x.sourceName = updated ? "Updated on ict.ihu.gr" : "New on ict.ihu.gr";
  x.sourceUrl = "https://www.ict.ihu.gr/";
  bool linkOk = p.link.compare(0, 8, "https://") == 0 && p.link.size() <= 512;
  if (linkOk) x.url = p.link;
  const std::string& when = updated ? changedAt(p) : p.date;
  if (when.size() == 19) x.time = when + "Z";
  if (!pdfs.empty()) x.fields.push_back({"Timetable", "Checking the PDF against your calendar"});
  std::vector<relayproto::Button> buttons;
  if (linkOk) buttons.push_back({"", "Open the post", "", p.link});
  relay::notify("n" + std::to_string(p.id) + "-" + hex8(h), p.title.empty() ? "Department post" : p.title, lines,
                buttons, x);
  {
    std::lock_guard<std::mutex> l(mu);
    remember(p.id, h);
    lately.push_back({(long long)time(nullptr), std::string(updated ? "Updated: " : "New: ") + p.title});
    while (lately.size() > 12) lately.pop_front();
    postsSeen++;
  }
  school::Mail m;
  m.fromName = "ict.ihu.gr";
  m.subject = p.title;
  m.date = changedAt(p) + " UTC" + (updated ? " (edited)" : "");
  m.text = text + "\n\nLink: " + p.link;
  m.docs = pdfs;
  m.post = true;
  school::offer(m);
  console::emit("{\"evt\":\"news\",\"did\":\"post\",\"id\":" + std::to_string(p.id) + ",\"pdfs\":" +
                std::to_string(pdfs.size()) + "}");
}

static bool pollPosts() {
  crash::doing("reading the department site's news");
  step = "the post list";
  std::string reply, err;
  int code = get(LIST_PATH, reply, 48 * 1024, err);
  std::vector<Post> posts;
  if (code != 200 || !parsePosts(reply, posts)) {
    std::lock_guard<std::mutex> l(mu);
    postsErr = code == 200 ? "the site's post list didn't read" : why(code, err);
    return false;
  }
  reply.clear();
  reply.shrink_to_fit();
  std::sort(posts.begin(), posts.end(), [](const Post& a, const Post& b) { return changedAt(a) < changedAt(b); });
  bool first;
  {
    std::lock_guard<std::mutex> l(mu);
    postsErr.clear();
    first = watermark.empty();
    if (first) {  // start from here: what's already up isn't news
      for (const auto& p : posts) {
        remember(p.id, 0);
        if (changedAt(p) > watermark) watermark = changedAt(p);
      }
      save();
    }
  }
  if (first) {
    relayproto::Extra x;
    x.color = "grey";
    x.silent = true;
    relay::notify("nstart", "Following the department site",
                  {"New and edited posts on www.ict.ihu.gr will show up here.",
                   "If one changes a class, lab or the weekly timetable, you get Apply / Skip buttons as with "
                   "university email."},
                  {}, x);
    return true;
  }
  size_t done = 0;
  for (const auto& p : posts) {
    std::string mark;
    {
      std::lock_guard<std::mutex> l(mu);
      mark = watermark;
    }
    if (changedAt(p) <= mark) continue;
    if (done++ >= PER_POLL) break;
    handle(p, false);
    std::lock_guard<std::mutex> l(mu);
    watermark = changedAt(p);
    save();
  }
  return true;
}

static bool pollExams() {
  std::vector<std::string> subjects = subjectsOf(store::getSetting("exams"));
  if (subjects.empty()) {
    std::lock_guard<std::mutex> l(mu);
    examsErr = "no subjects set (python manage.py esp exams set ...)";
    return true;
  }
  crash::doing("reading the department's exam schedule");
  step = "the exam schedule";
  std::string reply, err;
  EvtsFilter f;
  // The event list is about 35 KB (65 exams, December 2026): grown piece by piece next to the
  // site's TLS session, it ran out of memory with 143 KB free.
  int code = get(EXAM_PATH, reply, 64 * 1024, err, &f, 48 * 1024);
  std::vector<Exam> exams;
  if (code != 200 || !parseExams(reply, exams)) {
    std::lock_guard<std::mutex> l(mu);
    examsErr = code == 200 ? "the exam page had no exam list" : why(code, err);
    return false;
  }
  reply.clear();
  reply.shrink_to_fit();
  long long now = time(nullptr);
  size_t mine = 0;
  for (const auto& e : exams) {
    if (!wanted(e, subjects) || e.start < now) continue;
    mine++;
    std::string room = examRoom(e.desc);
    Known* k = nullptr;
    {
      std::lock_guard<std::mutex> l(mu);
      for (auto& x : known)
        if (x.subject == e.subject) k = &x;
      if (k && k->start == e.start && k->end == e.end && k->room == room) continue;  // as proposed already
    }
    school::Change c;
    std::string id;
    school::Record r;
    std::string why = "www.ict.ihu.gr/exam_period: " + e.subject + " " + e.desc;
    if (k && !k->rec.empty() && school::recordOf(k->rec, r) && r.state == 'a' && !r.newHref.empty() &&
        r.c.op == "add") {  // you added the old date: move that event
      c.op = "move";
      c.target = {r.newUid, r.newHref, r.c.title, r.c.room, r.c.start, r.c.end, false, false};
      c.start = e.start;
      c.end = e.end;
      c.room = room;
    } else {
      c.op = "add";
      c.title = "Εξέταση: " + e.subject;
      c.room = room;
      c.start = e.start;
      c.end = e.end;
    }
    c.why = mime::truncateUtf8(why, 280);
    id = school::propose(c, std::string("Exam schedule") + (k ? " (changed)" : ""), "ict.ihu.gr", true);
    std::lock_guard<std::mutex> l(mu);
    if (k) *k = {e.subject, room, id, e.start, e.end};
    else known.push_back({e.subject, room, id, e.start, e.end});
  }
  std::lock_guard<std::mutex> l(mu);
  known.erase(std::remove_if(known.begin(), known.end(), [&](const Known& k) { return k.end < now - 30 * 86400LL; }),
              known.end());
  examsFound = mine;
  examsErr.clear();
  save();
  return true;
}

static void checkNow(long id) {
  crash::doing("reading a department post");
  std::string reply, err;
  int code = get("/wp-json/wp/v2/posts/" + std::to_string(id) +
                     "?_fields=id,date_gmt,modified_gmt,link,title,excerpt",
                 reply, 16 * 1024, err);
  std::vector<Post> posts;
  if (code != 200 || !parsePosts(reply, posts) || posts.empty()) {
    console::error("news", "couldn't read post " + std::to_string(id) + " (" + why(code, err) + ")");
    return;
  }
  handle(posts[0], true);
}

void tick(void (*freeLink)()) {
  long long now = time(nullptr);
  {
    std::lock_guard<std::mutex> l(mu);
    load();
    if (!nextPosts) {  // after a start: soon, but not in the first minutes
      nextPosts = now + 90;
      nextExams = now + 240;
    }
  }
  if (oomMagic == OOM_MAGIC && now < oomUntil) {
    nextPosts = std::max(nextPosts, oomUntil);
    nextExams = std::max(nextExams, oomUntil);
  }
  long check = wantCheck.exchange(0);
  bool poll = wantPoll.exchange(false);
  if (poll) {  // asked for: read the posts now and the exams right after, even during a back-off
    oomUntil = 0;
    nextPosts = nextExams = now;
  }
  try {
    if (check > 0) {
      freeLink();
      checkNow(check);
    } else if (now >= nextPosts) {
      freeLink();
      bool ok = pollPosts();
      if (ok && oomMagic == OOM_MAGIC) oomCount = 0;
      postsAt = now;
      nextPosts = now + (ok ? POSTS_EVERY : RETRY);
    } else if (now >= nextExams && !store::getSetting("cal_user").empty()) {
      freeLink();
      bool ok = pollExams();
      examsAt = now;
      nextExams = now + (ok ? EXAMS_EVERY : RETRY);
    }
  } catch (const std::bad_alloc&) {
    std::lock_guard<std::mutex> l(mu);
    if (oomMagic != OOM_MAGIC || oomCount < 0 || oomCount > 3) oomCount = 0;
    oomMagic = OOM_MAGIC;
    if (oomCount < 3) oomCount++;
    long long wait = (6 * 3600LL) << (oomCount - 1);  // 6 h, 12 h, 24 h
    oomUntil = now + wait;
    std::string what = *step ? step : "the department site";
    postsErr = "ran out of memory reading " + what + "; next try in " + std::to_string(wait / 3600) + " h";
    nextPosts = oomUntil;
    nextExams = std::max(nextExams, oomUntil);
    // Named in `esp status` after the restart, with the largest free block when it happened.
    std::string why = "out of memory reading " + what + " (free block " +
                      std::to_string(health::largestBlock() / 1024) + " KB)";
    console::error("news", postsErr + " (largest free block " + std::to_string(health::largestBlock()) + " bytes)");
    health::requestRestart(why.c_str());
  }
}

void requestPoll() { wantPoll = true; }

void requestCheck(long id) { wantCheck = id; }

std::vector<std::string> recent(int hours) {
  long long since = (long long)time(nullptr) - hours * 3600LL;
  std::lock_guard<std::mutex> l(mu);
  std::vector<std::string> v;
  for (const auto& it : lately)
    if (it.first >= since) v.push_back(it.second);
  return v;
}

std::string listJson() {
  std::lock_guard<std::mutex> l(mu);
  load();
  std::string s = "{\"evt\":\"news\",\"lately\":[";
  for (size_t i = 0; i < lately.size(); i++)
    s += std::string(i ? "," : "") + "{\"at\":" + std::to_string(lately[i].first) + ",\"text\":\"" +
         mime::jsonEscape(lately[i].second) + "\"}";
  s += "],\"exams\":[";
  for (size_t i = 0; i < known.size(); i++)
    s += std::string(i ? "," : "") + "{\"subject\":\"" + mime::jsonEscape(known[i].subject) + "\",\"start\":" +
         std::to_string(known[i].start) + ",\"end\":" + std::to_string(known[i].end) + ",\"room\":\"" +
         mime::jsonEscape(known[i].room) + "\",\"rec\":\"" + mime::jsonEscape(known[i].rec) + "\"}";
  s += "],\"subjects\":[";
  std::vector<std::string> subs = subjectsOf(store::getSetting("exams"));
  for (size_t i = 0; i < subs.size(); i++) s += std::string(i ? "," : "") + "\"" + mime::jsonEscape(subs[i]) + "\"";
  return s + "]}";
}

std::string statusFields() {
  std::lock_guard<std::mutex> l(mu);
  std::string s = ",\"news\":{\"posts_at\":" + std::to_string(postsAt) + ",\"exams_at\":" + std::to_string(examsAt) +
                  ",\"posts\":" + std::to_string(postsSeen) + ",\"exams\":" + std::to_string(examsFound) +
                  ",\"following\":" + (watermark.empty() ? "false" : "true");
  if (!postsErr.empty()) s += ",\"err\":\"" + mime::jsonEscape(postsErr) + "\"";
  if (!examsErr.empty()) s += ",\"exam_err\":\"" + mime::jsonEscape(examsErr) + "\"";
  return s + "}";
}

#endif

}  // namespace news
