#include "cal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

#include "json_lite.h"

namespace cal {

// ---- dates ------------------------------------------------------------------------

static long long daysFromCivil(long long y, unsigned m, unsigned d) {
  y -= m <= 2;
  const long long era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (long long)doe - 719468;
}

static void civilFromDays(long long z, int& y, int& m, int& d) {
  z += 719468;
  const long long era = (z >= 0 ? z : z - 146096) / 146097;
  const unsigned doe = (unsigned)(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  d = (int)(doy - (153 * mp + 2) / 5 + 1);
  m = (int)(mp < 10 ? mp + 3 : mp - 9);
  y = (int)(yoe + era * 400 + (m <= 2));
}

static int weekday(long long days) {  // 0 = Monday
  long long w = (days + 3) % 7;
  return (int)(w < 0 ? w + 7 : w);
}

static int daysInMonth(int y, int m) {
  static const int n[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
  return m == 2 && leap ? 29 : n[m - 1];
}

// A date-time as written in the file.
struct DT {
  int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
  bool date = false;  // VALUE=DATE: all day
  bool utc = false;   // ends in Z
  long long days() const { return daysFromCivil(y, (unsigned)mo, (unsigned)d); }
};

// The board's zone, worked out here rather than by the C library so it behaves the same
// on the board and in the PC tests: Greece is UTC+2, and UTC+3 in summer time, which in
// the EU runs from 01:00 UTC on the last Sunday of March to 01:00 UTC on the last Sunday
// of October.
static int zoneStdMin = 120;
static bool zoneEuSummer = true;

void setZone(int standardMinutes, bool euSummerTime) {
  zoneStdMin = standardMinutes;
  zoneEuSummer = euSummerTime;
}

static long long lastSunday(int y, int m) {  // day number
  long long last = daysFromCivil(y, (unsigned)m, (unsigned)daysInMonth(y, m));
  return last - (weekday(last) + 1) % 7;
}

static int offsetAt(long long utc) {  // seconds east of UTC
  if (!zoneEuSummer) return zoneStdMin * 60;
  int y, m, d;
  long long day = utc >= 0 ? utc / 86400 : (utc - 86399) / 86400;
  civilFromDays(day, y, m, d);
  long long on = lastSunday(y, 3) * 86400 + 3600, off = lastSunday(y, 10) * 86400 + 3600;
  return (zoneStdMin + (utc >= on && utc < off ? 60 : 0)) * 60;
}

// Local wall-clock fields (any of them may overflow, e.g. day 32) to unix time. In the
// spring-forward gap the hour is read with the winter offset, as mktime does.
static long long localEpoch(int y, int mo, int d, int h, int mi, int s) {
  long long wall = daysFromCivil(y, (unsigned)mo, 1) * 86400 + (long long)(d - 1) * 86400 + h * 3600LL + mi * 60 + s;
  long long t = wall - offsetAt(wall - zoneStdMin * 60);
  return wall - offsetAt(t);
}

struct Wall {
  int y, mo, d, h, mi, s, wday;  // wday: 0 = Sunday
};

static Wall toLocal(long long t) {
  long long w = t + offsetAt(t);
  long long day = w >= 0 ? w / 86400 : (w - 86399) / 86400, rem = w - day * 86400;
  Wall o;
  civilFromDays(day, o.y, o.mo, o.d);
  o.h = (int)(rem / 3600);
  o.mi = (int)(rem / 60 % 60);
  o.s = (int)(rem % 60);
  o.wday = (weekday(day) + 1) % 7;
  return o;
}

static long long epochOf(const DT& t) {
  if (t.utc) return t.days() * 86400 + t.h * 3600 + t.mi * 60 + t.s;
  return localEpoch(t.y, t.mo, t.d, t.date ? 0 : t.h, t.date ? 0 : t.mi, t.date ? 0 : t.s);
}

static bool digits(const std::string& s, size_t at, size_t n, int& out) {
  if (at + n > s.size()) return false;
  out = 0;
  for (size_t i = at; i < at + n; i++) {
    if (s[i] < '0' || s[i] > '9') return false;
    out = out * 10 + (s[i] - '0');
  }
  return true;
}

static bool parseDT(const std::string& v, bool dateParam, DT& t) {
  if (!digits(v, 0, 4, t.y) || !digits(v, 4, 2, t.mo) || !digits(v, 6, 2, t.d)) return false;
  if (t.mo < 1 || t.mo > 12 || t.d < 1 || t.d > 31) return false;
  if (v.size() == 8 || dateParam) {
    t.date = true;
    return true;
  }
  if (v.size() < 15 || v[8] != 'T' || !digits(v, 9, 2, t.h) || !digits(v, 11, 2, t.mi) || !digits(v, 13, 2, t.s))
    return false;
  t.utc = v.size() > 15 && v[15] == 'Z';
  return true;
}

// The same wall-clock time as `t`, read in the board's zone (UTC times converted first).
static DT asLocal(const DT& t) {
  if (!t.utc) return t;
  Wall lt = toLocal(epochOf(t));
  DT o;
  o.y = lt.y;
  o.mo = lt.mo;
  o.d = lt.d;
  o.h = lt.h;
  o.mi = lt.mi;
  o.s = lt.s;
  return o;
}

static long long parseDuration(const std::string& v) {  // P1DT2H30M, PT45M, P2W
  long long total = 0, num = 0;
  bool neg = false, inTime = false;
  for (char c : v) {
    if (c == '-') neg = true;
    else if (c == 'P' || c == '+') continue;
    else if (c == 'T') inTime = true;
    else if (c >= '0' && c <= '9') num = num * 10 + (c - '0');
    else {
      long long unit = c == 'W' ? 604800 : c == 'D' ? 86400 : c == 'H' ? 3600 : c == 'M' ? (inTime ? 60 : 0) : c == 'S' ? 1 : 0;
      total += num * unit;
      num = 0;
    }
  }
  return neg ? -total : total;
}

// ---- iCalendar ----------------------------------------------------------------------

struct Prop {
  std::string name, params, value;
};

static std::vector<std::string> unfold(const std::string& ics) {
  std::vector<std::string> lines;
  size_t i = 0;
  while (i < ics.size()) {
    size_t e = ics.find('\n', i);
    if (e == std::string::npos) e = ics.size();
    std::string l = ics.substr(i, e - i);
    if (!l.empty() && l.back() == '\r') l.pop_back();
    if (!l.empty() && (l[0] == ' ' || l[0] == '\t') && !lines.empty()) lines.back() += l.substr(1);
    else if (!l.empty()) lines.push_back(l);
    i = e + 1;
  }
  return lines;
}

static Prop parseLine(const std::string& l) {
  Prop p;
  bool quoted = false;
  size_t colon = std::string::npos;
  for (size_t i = 0; i < l.size(); i++) {
    if (l[i] == '"') quoted = !quoted;
    if (l[i] == ':' && !quoted) {
      colon = i;
      break;
    }
  }
  if (colon == std::string::npos) return p;
  std::string head = l.substr(0, colon);
  p.value = l.substr(colon + 1);
  size_t semi = head.find(';');
  p.name = head.substr(0, semi);
  if (semi != std::string::npos) p.params = head.substr(semi + 1);
  for (auto& c : p.name) c = (char)toupper((unsigned char)c);
  return p;
}

static std::string unescapeText(const std::string& v) {
  std::string o;
  for (size_t i = 0; i < v.size(); i++) {
    if (v[i] == '\\' && i + 1 < v.size()) {
      char n = v[++i];
      o += (n == 'n' || n == 'N') ? ' ' : n;
    } else {
      o += v[i];
    }
  }
  return o;
}

static bool isDateParam(const std::string& params) { return params.find("VALUE=DATE") != std::string::npos &&
                                                             params.find("VALUE=DATE-TIME") == std::string::npos; }

struct Raw {
  std::vector<Prop> props;
  const Prop* get(const char* n) const {
    for (const auto& p : props)
      if (p.name == n) return &p;
    return nullptr;
  }
};

static std::vector<Raw> vevents(const std::string& ics) {
  std::vector<Raw> out;
  int depth = 0;  // inside VEVENT: 1; inside a VALARM in it: 2
  for (const auto& l : unfold(ics)) {
    Prop p = parseLine(l);
    if (p.name == "BEGIN") {
      if (depth == 0 && p.value == "VEVENT") {
        out.emplace_back();
        depth = 1;
      } else if (depth > 0) {
        depth++;
      }
    } else if (p.name == "END") {
      if (depth > 0) depth--;
    } else if (depth == 1) {
      out.back().props.push_back(p);
    }
  }
  return out;
}

struct Rule {
  std::string freq;
  int interval = 1;
  long count = 0;
  long long until = 0;  // 0 = none
  std::vector<std::pair<int, int>> byday;  // (ordinal or 0, weekday 0 = Monday)
  std::vector<int> bymonthday;
};

static int weekdayCode(const std::string& s) {
  static const char* names[] = {"MO", "TU", "WE", "TH", "FR", "SA", "SU"};
  for (int i = 0; i < 7; i++)
    if (s == names[i]) return i;
  return -1;
}

static Rule parseRule(const std::string& v) {
  Rule r;
  size_t i = 0;
  while (i < v.size()) {
    size_t e = v.find(';', i);
    if (e == std::string::npos) e = v.size();
    std::string part = v.substr(i, e - i);
    i = e + 1;
    size_t eq = part.find('=');
    if (eq == std::string::npos) continue;
    std::string k = part.substr(0, eq), val = part.substr(eq + 1);
    if (k == "FREQ") r.freq = val;
    else if (k == "INTERVAL") r.interval = std::max(1, atoi(val.c_str()));
    else if (k == "COUNT") r.count = atol(val.c_str());
    else if (k == "UNTIL") {
      DT t;
      if (parseDT(val, false, t)) r.until = t.date ? epochOf(t) + 86399 : epochOf(t);
    } else if (k == "BYDAY" || k == "BYMONTHDAY") {
      size_t j = 0;
      while (j <= val.size()) {
        size_t c = val.find(',', j);
        if (c == std::string::npos) c = val.size();
        std::string item = val.substr(j, c - j);
        j = c + 1;
        if (item.empty()) continue;
        if (k == "BYMONTHDAY") {
          r.bymonthday.push_back(atoi(item.c_str()));
          continue;
        }
        int wd = weekdayCode(item.size() >= 2 ? item.substr(item.size() - 2) : item);
        if (wd >= 0) r.byday.push_back({item.size() > 2 ? atoi(item.substr(0, item.size() - 2).c_str()) : 0, wd});
      }
    }
  }
  return r;
}

static void addIfOverlaps(std::vector<Event>& out, const Event& e, long long from, long long to) {
  bool overlaps = e.end > e.start ? (e.start < to && e.end > from) : (e.start >= from && e.start < to);
  if (overlaps) out.push_back(e);
}

// Day numbers (days since 1970) of the occurrences, in order, from the rule.
template <typename Fn>
static void eachDay(const Rule& r, long long firstDay, long long lastDay, Fn emit) {
  int y, m, d;
  civilFromDays(firstDay, y, m, d);
  const int maxSteps = 5000;
  if (r.freq == "DAILY") {
    for (long long day = firstDay, n = 0; day <= lastDay && n < maxSteps; day += r.interval, n++)
      if (!emit(day)) return;
  } else if (r.freq == "WEEKLY") {
    std::vector<int> wds;
    for (const auto& b : r.byday) wds.push_back(b.second);
    if (wds.empty()) wds.push_back(weekday(firstDay));
    std::sort(wds.begin(), wds.end());
    wds.erase(std::unique(wds.begin(), wds.end()), wds.end());
    long long weekStart = firstDay - weekday(firstDay);
    for (long long w = weekStart, n = 0; w <= lastDay && n < maxSteps; w += 7LL * r.interval, n++)
      for (int wd : wds) {
        long long day = w + wd;
        if (day < firstDay || day > lastDay) continue;
        if (!emit(day)) return;
      }
  } else if (r.freq == "MONTHLY") {
    for (int n = 0; n < maxSteps; n++) {
      int mm = m - 1 + n * r.interval;
      int yy = y + mm / 12;
      mm = mm % 12 + 1;
      long long first = daysFromCivil(yy, (unsigned)mm, 1);
      if (first > lastDay) return;
      int len = daysInMonth(yy, mm);
      std::vector<long long> days;
      if (!r.byday.empty()) {
        for (const auto& b : r.byday) {
          std::vector<long long> match;
          for (int dd = 1; dd <= len; dd++)
            if (weekday(first + dd - 1) == b.second) match.push_back(first + dd - 1);
          if (b.first == 0) days.insert(days.end(), match.begin(), match.end());
          else if (b.first > 0 && (size_t)b.first <= match.size()) days.push_back(match[b.first - 1]);
          else if (b.first < 0 && (size_t)(-b.first) <= match.size()) days.push_back(match[match.size() + b.first]);
        }
      } else {
        std::vector<int> mds = r.bymonthday.empty() ? std::vector<int>{d} : r.bymonthday;
        for (int md : mds) {
          int dd = md > 0 ? md : len + md + 1;
          if (dd >= 1 && dd <= len) days.push_back(first + dd - 1);
        }
      }
      std::sort(days.begin(), days.end());
      for (long long day : days)
        if (day >= firstDay && day <= lastDay && !emit(day)) return;
    }
  } else if (r.freq == "YEARLY") {
    for (int n = 0; n < maxSteps; n++) {
      int yy = y + n * r.interval;
      if (d > daysInMonth(yy, m)) continue;  // 29 February in other years
      long long day = daysFromCivil(yy, (unsigned)m, (unsigned)d);
      if (day > lastDay) return;
      if (!emit(day)) return;
    }
  }
}

void parseIcs(const std::string& ics, long long from, long long to, const std::string& calendar,
              std::vector<Event>& out) {
  std::vector<Raw> raws = vevents(ics);
  // Single occurrences that were moved or cancelled: the regular one is skipped.
  std::map<std::string, std::set<long long>> overridden;
  for (const auto& r : raws) {
    const Prop* rid = r.get("RECURRENCE-ID");
    const Prop* uid = r.get("UID");
    DT t;
    if (rid && uid && parseDT(rid->value, isDateParam(rid->params), t)) overridden[uid->value].insert(epochOf(t));
  }
  for (const auto& r : raws) {
    const Prop* ds = r.get("DTSTART");
    DT start;
    if (!ds || !parseDT(ds->value, isDateParam(ds->params), start)) continue;
    const Prop* st = r.get("STATUS");
    if (st && st->value == "CANCELLED") continue;
    Event e;
    e.calendar = calendar;
    if (const Prop* p = r.get("SUMMARY")) e.title = unescapeText(p->value);
    if (const Prop* p = r.get("LOCATION")) e.location = unescapeText(p->value);
    if (const Prop* p = r.get("UID")) e.uid = p->value;
    if (e.title.empty()) e.title = "(no title)";
    e.allDay = start.date;
    e.start = epochOf(start);
    long long dur = 0;
    DT end;
    if (const Prop* de = r.get("DTEND"); de && parseDT(de->value, isDateParam(de->params), end)) {
      dur = epochOf(end) - e.start;
    } else if (const Prop* du = r.get("DURATION")) {
      dur = parseDuration(du->value);
    } else if (e.allDay) {
      dur = 86400;
    }
    if (dur < 0) dur = 0;
    long durDays = e.allDay ? (long)((dur + 43200) / 86400) : 0;  // whole days, robust to DST
    e.end = e.allDay ? localEpoch(start.y, start.mo, start.d + (int)durDays, 0, 0, 0) : e.start + dur;

    const Prop* rr = r.get("RRULE");
    if (!rr || r.get("RECURRENCE-ID")) {
      addIfOverlaps(out, e, from, to);
      continue;
    }
    Rule rule = parseRule(rr->value);
    std::set<long long> skip = overridden.count(e.uid) ? overridden[e.uid] : std::set<long long>();
    for (const auto& p : r.props)
      if (p.name == "EXDATE") {
        size_t i = 0;
        while (i <= p.value.size()) {
          size_t c = p.value.find(',', i);
          if (c == std::string::npos) c = p.value.size();
          DT x;
          if (parseDT(p.value.substr(i, c - i), isDateParam(p.params), x)) skip.insert(epochOf(x));
          i = c + 1;
        }
      }
    // A start written in UTC (ending in Z) repeats at the same UTC time, so across a
    // summer-time change it moves by an hour on the wall clock, as on the phone (RFC 5545).
    const bool utcRule = start.utc && !start.date;
    DT local = utcRule ? start : asLocal(start);
    long long lastDay = daysFromCivil(1970, 1, 1) + (to + 86400 * 2) / 86400;
    long n = 0;
    eachDay(rule, local.days(), lastDay, [&](long long day) {
      int y, m, d;
      civilFromDays(day, y, m, d);
      Event o = e;
      o.start = utcRule      ? day * 86400 + local.h * 3600LL + local.mi * 60 + local.s
                : local.date ? localEpoch(y, m, d, 0, 0, 0)
                             : localEpoch(y, m, d, local.h, local.mi, local.s);
      if (rule.until && o.start > rule.until) return false;
      if (rule.count && n >= rule.count) return false;
      n++;
      if (o.start >= to) return false;
      o.end = local.date ? localEpoch(y, m, d + (int)durDays, 0, 0, 0) : o.start + dur;
      if (!skip.count(o.start)) addIfOverlaps(out, o, from, to);
      return true;
    });
  }
}

void tidy(std::vector<Event>& events) {
  std::stable_sort(events.begin(), events.end(), [](const Event& a, const Event& b) {
    if (a.allDay != b.allDay) return a.allDay;  // all-day first within the same start
    return a.start < b.start;
  });
  std::stable_sort(events.begin(), events.end(), [](const Event& a, const Event& b) { return a.start < b.start; });
  std::vector<Event> out;
  for (const auto& e : events) {
    bool dup = false;
    for (const auto& o : out)
      if (o.start == e.start && o.title == e.title) dup = true;
    if (!dup) out.push_back(e);
  }
  events.swap(out);
}

// ---- CalDAV XML ---------------------------------------------------------------------

struct Tag {
  size_t open = std::string::npos;  // '<' of the start tag
  size_t inner = 0, innerEnd = 0;   // content
  size_t after = 0;                 // just past the end tag
};

// The next element with local name `local` at or after `from` (namespace prefixes ignored).
static Tag findTag(const std::string& x, const char* local, size_t from) {
  Tag t;
  size_t llen = strlen(local);
  for (size_t i = x.find('<', from); i != std::string::npos; i = x.find('<', i + 1)) {
    if (i + 1 >= x.size() || x[i + 1] == '/' || x[i + 1] == '?' || x[i + 1] == '!') continue;
    size_t ne = x.find_first_of(" \t\r\n/>", i + 1);
    if (ne == std::string::npos) return t;
    std::string q = x.substr(i + 1, ne - i - 1);
    size_t colon = q.find(':');
    std::string name = colon == std::string::npos ? q : q.substr(colon + 1);
    if (name.size() != llen || name.compare(0, llen, local) != 0) continue;
    size_t gt = x.find('>', ne);
    if (gt == std::string::npos) return t;
    t.open = i;
    if (x[gt - 1] == '/') {  // <x/>
      t.inner = t.innerEnd = gt;
      t.after = gt + 1;
      return t;
    }
    t.inner = gt + 1;
    std::string close = "</" + q;
    size_t c = x.find(close, t.inner);
    while (c != std::string::npos && c + close.size() < x.size() && x[c + close.size()] != '>' &&
           !isspace((unsigned char)x[c + close.size()]))
      c = x.find(close, c + 1);
    if (c == std::string::npos) {
      t.open = std::string::npos;
      return t;
    }
    t.innerEnd = c;
    t.after = x.find('>', c) + 1;
    return t;
  }
  return t;
}

static std::string inner(const std::string& x, const Tag& t) { return x.substr(t.inner, t.innerEnd - t.inner); }

static std::string unescapeXml(std::string s) {
  size_t cd = s.find("<![CDATA[");
  if (cd != std::string::npos) {
    size_t e = s.find("]]>", cd);
    return s.substr(cd + 9, (e == std::string::npos ? s.size() : e) - cd - 9);
  }
  std::string o;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] != '&') {
      o += s[i];
      continue;
    }
    size_t semi = s.find(';', i);
    if (semi == std::string::npos || semi - i > 10) {
      o += s[i];
      continue;
    }
    std::string ent = s.substr(i + 1, semi - i - 1);
    if (ent == "lt") o += '<';
    else if (ent == "gt") o += '>';
    else if (ent == "amp") o += '&';
    else if (ent == "quot") o += '"';
    else if (ent == "apos") o += '\'';
    else if (!ent.empty() && ent[0] == '#') {
      long cp = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X') ? strtol(ent.c_str() + 2, nullptr, 16)
                                                                    : strtol(ent.c_str() + 1, nullptr, 10);
      if (cp < 0x80) o += (char)cp;
      else if (cp < 0x800) { o += (char)(0xC0 | (cp >> 6)); o += (char)(0x80 | (cp & 0x3F)); }
      else if (cp < 0x10000) { o += (char)(0xE0 | (cp >> 12)); o += (char)(0x80 | ((cp >> 6) & 0x3F)); o += (char)(0x80 | (cp & 0x3F)); }
      else { o += (char)(0xF0 | (cp >> 18)); o += (char)(0x80 | ((cp >> 12) & 0x3F)); o += (char)(0x80 | ((cp >> 6) & 0x3F)); o += (char)(0x80 | (cp & 0x3F)); }
    } else {
      o += s.substr(i, semi - i + 1);
    }
    i = semi;
  }
  return o;
}

static std::string trimmed(const std::string& s) {
  size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
  return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

void TzFilter::feed(const char* data, size_t n, std::string& out) {
  static const std::string BEGIN = "BEGIN:VTIMEZONE", END = "END:VTIMEZONE";
  pend_.append(data, n);
  for (;;) {
    const std::string& mark = skipping_ ? END : BEGIN;
    size_t p = pend_.find(mark);
    if (p == std::string::npos) {
      size_t keep = std::min(pend_.size(), mark.size() - 1);  // may be the start of a mark
      if (!skipping_) out.append(pend_, 0, pend_.size() - keep);
      pend_.erase(0, pend_.size() - keep);
      return;
    }
    if (!skipping_) out.append(pend_, 0, p);
    pend_.erase(0, p + mark.size());
    skipping_ = !skipping_;
  }
}

void TzFilter::finish(std::string& out) {
  if (!skipping_) out += pend_;
  pend_.clear();
  skipping_ = false;
}

std::vector<DavItem> parseMultistatus(const std::string& xml) {
  std::vector<DavItem> out;
  for (Tag r = findTag(xml, "response", 0); r.open != std::string::npos; r = findTag(xml, "response", r.after)) {
    std::string body = inner(xml, r);
    DavItem it;
    Tag h = findTag(body, "href", 0);
    if (h.open != std::string::npos) it.href = trimmed(unescapeXml(inner(body, h)));
    Tag n = findTag(body, "displayname", 0);
    if (n.open != std::string::npos) it.name = trimmed(unescapeXml(inner(body, n)));
    Tag rt = findTag(body, "resourcetype", 0);
    if (rt.open != std::string::npos) it.calendar = findTag(inner(body, rt), "calendar", 0).open != std::string::npos;
    Tag sc = findTag(body, "supported-calendar-component-set", 0);
    std::string comps = sc.open != std::string::npos ? inner(body, sc) : "";
    it.events = it.calendar && (trimmed(comps).empty() || comps.find("VEVENT") != std::string::npos);
    Tag cd = findTag(body, "calendar-data", 0);
    if (cd.open != std::string::npos) it.data = unescapeXml(inner(body, cd));
    out.push_back(it);
  }
  return out;
}

std::string propHref(const std::string& xml, const char* prop) {
  Tag p = findTag(xml, prop, 0);
  if (p.open == std::string::npos) return "";
  std::string in = inner(xml, p);
  Tag h = findTag(in, "href", 0);
  return h.open == std::string::npos ? "" : trimmed(unescapeXml(inner(in, h)));
}

std::string resolve(const std::string& base, const std::string& href) {
  if (href.compare(0, 8, "https://") == 0 || href.compare(0, 7, "http://") == 0) return href;
  size_t scheme = base.find("://");
  size_t pathAt = scheme == std::string::npos ? std::string::npos : base.find('/', scheme + 3);
  std::string origin = pathAt == std::string::npos ? base : base.substr(0, pathAt);
  return origin + (href.empty() || href[0] != '/' ? "/" : "") + href;
}

static const char* XML_HEAD = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>";

std::string principalQuery() {
  return std::string(XML_HEAD) +
         "<d:propfind xmlns:d=\"DAV:\"><d:prop><d:current-user-principal/></d:prop></d:propfind>";
}

std::string homeQuery() {
  return std::string(XML_HEAD) +
         "<d:propfind xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">"
         "<d:prop><c:calendar-home-set/></d:prop></d:propfind>";
}

std::string calendarsQuery() {
  return std::string(XML_HEAD) +
         "<d:propfind xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\"><d:prop>"
         "<d:displayname/><d:resourcetype/><c:supported-calendar-component-set/></d:prop></d:propfind>";
}

std::string utcStamp(long long t) {
  int y, m, d;
  long long days = t / 86400, rem = t % 86400;
  if (rem < 0) {
    rem += 86400;
    days--;
  }
  civilFromDays(days, y, m, d);
  char b[24];
  snprintf(b, sizeof(b), "%04d%02d%02dT%02d%02d%02dZ", y, m, d, (int)(rem / 3600), (int)(rem / 60 % 60),
           (int)(rem % 60));
  return b;
}

std::string eventsQuery(long long from, long long to) {
  return std::string(XML_HEAD) +
         "<c:calendar-query xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">"
         "<d:prop><c:calendar-data/></d:prop><c:filter><c:comp-filter name=\"VCALENDAR\">"
         "<c:comp-filter name=\"VEVENT\"><c:time-range start=\"" + utcStamp(from) + "\" end=\"" + utcStamp(to) +
         "\"/></c:comp-filter></c:comp-filter></c:filter></c:calendar-query>";
}

// ---- for writing events (school.cpp) -------------------------------------------------

Local local(long long t) {
  Wall w = toLocal(t);
  return {w.y, w.mo, w.d, w.h, w.mi, w.wday};
}

long long fromLocal(int y, int mo, int d, int h, int mi) { return localEpoch(y, mo, d, h, mi, 0); }

bool validDate(int y, int mo, int d) { return y >= 1970 && y < 2200 && mo >= 1 && mo <= 12 && d >= 1 && d <= daysInMonth(y, mo); }

std::string localStamp(long long t) {
  Wall w = toLocal(t);
  char b[20];
  snprintf(b, sizeof(b), "%04d%02d%02dT%02d%02d%02d", w.y, w.mo, w.d, w.h, w.mi, w.s);
  return b;
}

std::string dateStamp(long long t) {
  Wall w = toLocal(t);
  char b[12];
  snprintf(b, sizeof(b), "%04d%02d%02d", w.y, w.mo, w.d);
  return b;
}

std::vector<std::string> unfoldLines(const std::string& ics) { return unfold(ics); }

bool lineTime(const std::string& line, long long& t, bool& isDate) {
  Prop p = parseLine(line);
  DT x;
  if (p.name.empty() || !parseDT(p.value, isDateParam(p.params), x)) return false;
  t = epochOf(x);
  isDate = x.date;
  return true;
}

// ---- briefing -----------------------------------------------------------------------

long long dayStart(long long t) {
  Wall lt = toLocal(t);
  return localEpoch(lt.y, lt.mo, lt.d, 0, 0, 0);
}

long long nextDay(long long day) {  // 23, 24 or 25 hours later
  return dayStart(day + 86400 + 4 * 3600);
}

bool isWakeEvent(const Event& e) {
  std::string t = e.title.substr(0, 32);
  for (auto& c : t) c = (char)tolower((unsigned char)c);
  static const char* const marks[] = {"wake", "alarm",
                                      "\xCE\xBE\xCF\x8D\xCF\x80\xCE\xBD\xCE\xB7\xCE\xBC\xCE\xB1",    // ξύπνημα
                                      "\xCE\x9E\xCF\x8D\xCF\x80\xCE\xBD\xCE\xB7\xCE\xBC\xCE\xB1",    // Ξύπνημα
                                      "\xCE\xBE\xCF\x85\xCF\x80\xCE\xBD\xCE\xB7\xCE\xBC\xCE\xB1",    // ξυπνημα
                                      "\xCE\x9E\xCF\x85\xCF\x80\xCE\xBD\xCE\xB7\xCE\xBC\xCE\xB1"};   // Ξυπνημα
  for (const char* m : marks)
    if (t.compare(0, strlen(m), m) == 0) return true;
  return false;
}

long long wakeTime(long long day, const std::vector<Event>& events, int defaultMin, int leadMin, int earliestMin) {
  long long wake = day + defaultMin * 60LL, end = nextDay(day);
  long long first = 0, marked = 0;
  for (const auto& e : events) {
    if (e.allDay || e.start < day || e.start >= end) continue;
    if (isWakeEvent(e)) {
      if (!marked || e.start < marked) marked = e.start;
    } else if (!first || e.start < first) {
      first = e.start;
    }
  }
  if (marked) return marked;  // a "Wake up" event sets the time exactly
  if (first && first - leadMin * 60LL < wake) wake = std::max(first - leadMin * 60LL, day + earliestMin * 60LL);
  return wake;
}

static std::string hhmm(long long t) {
  Wall lt = toLocal(t);
  char b[8];
  snprintf(b, sizeof(b), "%02d:%02d", lt.h, lt.mi);
  return b;
}

std::string timeRange(const Event& e, long long day) {
  long long end = nextDay(day);
  if (e.allDay) return "all day";
  if (e.start < day) return e.end > day ? "until " + hhmm(e.end) : hhmm(e.start);
  if (e.end <= e.start) return hhmm(e.start);
  if (e.end > end) return hhmm(e.start) + " onwards";
  return hhmm(e.start) + "-" + hhmm(e.end);
}

// At most n bytes, never ending inside a UTF-8 character.
static std::string utf8Cut(const std::string& s, size_t n) {
  if (s.size() <= n) return s;
  while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
  return s.substr(0, n);
}

static std::string describe(const Event& e, long long day) {
  std::string s = timeRange(e, day) + " " + utf8Cut(e.title, 120);
  if (!e.location.empty()) s += " (" + utf8Cut(e.location, 80) + ")";
  return s;
}

std::vector<std::string> dayLines(const std::vector<Event>& events, long long day) {
  long long end = nextDay(day);
  std::vector<Event> in;
  for (const auto& e : events) {
    bool overlaps = e.end > e.start ? (e.start < end && e.end > day) : (e.start >= day && e.start < end);
    if (overlaps) in.push_back(e);
  }
  tidy(in);
  std::stable_sort(in.begin(), in.end(), [](const Event& a, const Event& b) { return a.allDay && !b.allDay; });
  std::vector<std::string> out;
  for (const auto& e : in) out.push_back(describe(e, day));
  return out;
}

static const char* const DAYS[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
static const char* const MONTHS[] = {"January", "February", "March",     "April",   "May",      "June",
                                     "July",    "August",   "September", "October", "November", "December"};

std::string dayName(long long t) {
  Wall lt = toLocal(t);
  return std::string(DAYS[lt.wday]) + " " + std::to_string(lt.d) + " " + MONTHS[lt.mo - 1];
}

std::string scheduleNote(const std::vector<Event>& events, long long now, int days, size_t maxBytes) {
  std::string out = "## My schedule (from my calendar, updated " + dayName(now) + " " + hhmm(now) + ")\n";
  long long day = dayStart(now);
  bool any = false;
  for (int i = 0; i < days; i++, day = nextDay(day)) {
    std::vector<std::string> lines = dayLines(events, day);
    if (lines.empty()) continue;
    std::string row = "- " + dayName(day) + ": ";
    for (size_t k = 0; k < lines.size(); k++) row += (k ? "; " : "") + lines[k];
    row += "\n";
    if (out.size() + row.size() > maxBytes) {
      out += "- (later days left out)\n";
      break;
    }
    out += row;
    any = true;
  }
  if (!any) out += "- Nothing on the calendar for the next " + std::to_string(days) + " days.\n";
  return out;
}

int minutesOf(const std::string& s, int fallback) {
  int h = 0, m = 0;
  size_t colon = s.find(':');
  if (colon == std::string::npos || !digits(s, 0, colon, h) || !digits(s, colon + 1, s.size() - colon - 1, m) ||
      colon == 0 || colon > 2 || s.size() - colon - 1 != 2 || h > 23 || m > 59)
    return fallback;
  return h * 60 + m;
}

// ---- weather -------------------------------------------------------------------------

std::string weatherPath(const std::string& lat, const std::string& lon) {
  return "/v1/forecast?latitude=" + lat + "&longitude=" + lon +
         "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max"
         "&timezone=auto&forecast_days=1";
}

static const char* wmo(long code) {
  switch (code) {
    case 0: return "Clear sky";
    case 1: return "Mostly clear";
    case 2: return "Partly cloudy";
    case 3: return "Overcast";
    case 45: case 48: return "Fog";
    case 51: case 53: case 55: return "Drizzle";
    case 56: case 57: return "Freezing drizzle";
    case 61: return "Light rain";
    case 63: return "Rain";
    case 65: return "Heavy rain";
    case 66: case 67: return "Freezing rain";
    case 71: return "Light snow";
    case 73: return "Snow";
    case 75: return "Heavy snow";
    case 77: return "Snow grains";
    case 80: return "Light showers";
    case 81: return "Showers";
    case 82: return "Heavy showers";
    case 85: case 86: return "Snow showers";
    case 95: return "Thunderstorms";
    case 96: case 99: return "Thunderstorms with hail";
    default: return "Mixed weather";
  }
}

static bool first(const json::Value* daily, const char* key, double& v) {
  const json::Value* a = daily ? daily->get(key) : nullptr;
  if (!a || a->type != json::Value::Arr || a->arr.empty() || a->arr[0].type != json::Value::Num) return false;
  v = a->arr[0].n;
  return true;
}

std::string weatherLine(const std::string& body) {
  json::Value doc;
  if (!json::parse(body, doc)) return "";
  const json::Value* daily = doc.get("daily");
  double code, hi, lo, rain;
  if (!first(daily, "weather_code", code) || !first(daily, "temperature_2m_max", hi) ||
      !first(daily, "temperature_2m_min", lo))
    return "";
  std::string s = std::string(wmo(lround(code))) + ", " + std::to_string(lround(lo)) + " to " +
                  std::to_string(lround(hi)) + "\xC2\xB0" "C";
  if (first(daily, "precipitation_probability_max", rain)) s += ", " + std::to_string(lround(rain)) + "% chance of rain";
  return s;
}

}  // namespace cal
