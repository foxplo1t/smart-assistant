#include "travel.h"

#include <stdio.h>

#include <algorithm>

#include "json_lite.h"

namespace travel {

// ---- folding ------------------------------------------------------------------------------------

static void put(std::string& out, unsigned cp) {
  if (cp < 0x80) {
    out += (char)cp;
  } else if (cp < 0x800) {
    out += (char)(0xC0 | (cp >> 6));
    out += (char)(0x80 | (cp & 0x3F));
  } else {
    out += (char)(0xE0 | (cp >> 12));
    out += (char)(0x80 | ((cp >> 6) & 0x3F));
    out += (char)(0x80 | (cp & 0x3F));
  }
}

static unsigned foldGreek(unsigned cp) {
  switch (cp) {
    case 0x386: case 0x3AC: return 0x3B1;  // ά
    case 0x388: case 0x3AD: return 0x3B5;  // έ
    case 0x389: case 0x3AE: return 0x3B7;  // ή
    case 0x38A: case 0x3AF: case 0x390: case 0x3CA: case 0x3AA: return 0x3B9;  // ί ΐ ϊ
    case 0x38C: case 0x3CC: return 0x3BF;  // ό
    case 0x38E: case 0x3CD: case 0x3B0: case 0x3CB: case 0x3AB: return 0x3C5;  // ύ ΰ ϋ
    case 0x38F: case 0x3CE: return 0x3C9;  // ώ
    case 0x3C2: return 0x3C3;              // ς
  }
  if (cp >= 0x391 && cp <= 0x3A9) return cp + 0x20;
  return cp;
}

std::string fold(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    unsigned char c = (unsigned char)s[i];
    unsigned cp;
    size_t n;
    if (c < 0x80) { cp = c; n = 1; }
    else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) { cp = ((c & 0x1F) << 6) | (s[i + 1] & 0x3F); n = 2; }
    else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
      cp = ((c & 0x0F) << 12) | ((s[i + 1] & 0x3F) << 6) | (s[i + 2] & 0x3F);
      n = 3;
    } else {
      out += s[i];
      i++;
      continue;
    }
    if (cp >= 'A' && cp <= 'Z') cp += 32;
    cp = foldGreek(cp);
    put(out, cp);
    i += n;
  }
  return out;
}

// ---- the profile --------------------------------------------------------------------------------

static std::vector<std::string> words(const json::Value* v) {
  std::vector<std::string> out;
  if (!v || v->type != json::Value::Arr) return out;
  for (const auto& w : v->arr)
    if (w.type == json::Value::Str && !w.s.empty()) out.push_back(fold(w.s));
  return out;
}

static bool minutesIn(const json::Value& v, const char* key, int lo, int hi, int& out, std::string& err) {
  const json::Value* m = v.get(key);
  if (!m) return true;
  if (m->type != json::Value::Num || m->n < lo || m->n > hi) {
    err = std::string("\"") + key + "\" should be minutes, " + std::to_string(lo) + " to " + std::to_string(hi);
    return false;
  }
  out = (int)m->n;
  return true;
}

// "06:00 06:30 07:30" (or a list of such strings) -> sorted minutes.
static bool times(const json::Value* v, std::vector<int>& out, std::string& err) {
  out.clear();
  if (!v) return true;
  std::string all;
  if (v->type == json::Value::Str) all = v->s;
  else if (v->type == json::Value::Arr)
    for (const auto& x : v->arr) all += (x.type == json::Value::Str ? x.s : "") + " ";
  else {
    err = "a timetable should be a string of times like \"06:30 07:30\"";
    return false;
  }
  size_t i = 0;
  while (i < all.size()) {
    while (i < all.size() && (all[i] == ' ' || all[i] == ',')) i++;
    if (i >= all.size()) break;
    size_t j = i;
    while (j < all.size() && all[j] != ' ' && all[j] != ',') j++;
    int m = cal::minutesOf(all.substr(i, j - i), -1);
    if (m < 0) {
      err = "\"" + all.substr(i, j - i) + "\" is not a time like 07:30";
      return false;
    }
    out.push_back(m);
    i = j;
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return true;
}

bool parse(const std::string& s, Profile& p, std::string& err) {
  p = Profile();
  err.clear();
  if (s.empty() || s == "off") return true;
  json::Value v;
  if (!json::parse(s, v) || v.type != json::Value::Obj) {
    err = "the travel setting is not a JSON object";
    return false;
  }
  if (!minutesIn(v, "ready", 0, 240, p.ready, err) || !minutesIn(v, "early", 0, 120, p.early, err) ||
      !minutesIn(v, "local", 0, 180, p.local, err) || !minutesIn(v, "online_ready", 0, 120, p.onlineReady, err))
    return false;
  p.online = words(v.get("online"));
  if (const json::Value* ts = v.get("trips")) {
    if (ts->type != json::Value::Arr) {
      err = "\"trips\" should be a list";
      return false;
    }
    for (const auto& t : ts->arr) {
      Trip trip;
      trip.name = t.str("name");
      trip.by = t.str("by");
      trip.match = words(t.get("match"));
      if (trip.name.empty() || trip.match.empty()) {
        err = "every trip needs a \"name\" and \"match\" words";
        return false;
      }
      if (!minutesIn(t, "to_station", 0, 180, trip.toStation, err) || !minutesIn(t, "margin", 0, 60, trip.margin, err) ||
          !minutesIn(t, "ride", 1, 720, trip.ride, err) || !times(t.get("weekday"), trip.weekday, err) ||
          !times(t.get("saturday"), trip.saturday, err) || !times(t.get("sunday"), trip.sunday, err))
        return false;
      if (trip.weekday.empty()) {
        err = "trip \"" + trip.name + "\" needs a \"weekday\" timetable";
        return false;
      }
      if (trip.saturday.empty()) trip.saturday = trip.weekday;
      if (trip.sunday.empty()) trip.sunday = trip.saturday;
      if (const json::Value* on = t.get("onward")) {
        if (on->type != json::Value::Arr) {
          err = "\"onward\" should be a list";
          return false;
        }
        for (const auto& o : on->arr) {
          Onward w;
          w.match = words(o.get("match"));
          if (!minutesIn(o, "minutes", 0, 300, w.minutes, err)) return false;
          trip.onward.push_back(w);
        }
      }
      p.trips.push_back(trip);
    }
  }
  p.on = true;
  return true;
}

// ---- plans --------------------------------------------------------------------------------------

static bool hasAny(const std::string& folded, const std::vector<std::string>& ws) {
  for (const auto& w : ws)
    if (folded.find(w) != std::string::npos) return true;
  return false;
}

static int onwardMinutes(const Trip& t, const std::string& place) {
  int fallback = 30;
  bool haveFallback = false;
  for (const auto& o : t.onward) {
    if (o.match.empty()) {
      if (!haveFallback) fallback = o.minutes;
      haveFallback = true;
    } else if (hasAny(place, o.match)) {
      return o.minutes;
    }
  }
  return fallback;
}

Plan plan(const Profile& p, const cal::Event& e) {
  Plan pl;
  if (e.allDay) return pl;
  std::string loc = fold(e.location), all = loc + " " + fold(e.title);
  const Trip* trip = nullptr;
  for (const auto& t : p.trips)  // the location decides first, then the title
    if (hasAny(loc, t.match)) {
      trip = &t;
      break;
    }
  if (!trip && loc.empty() == false && hasAny(loc, p.online)) {
    pl.kind = Plan::ONLINE;
  } else if (!trip) {
    for (const auto& t : p.trips)
      if (hasAny(all, t.match)) {
        trip = &t;
        break;
      }
    if (!trip && hasAny(all, p.online)) pl.kind = Plan::ONLINE;
  }
  if (pl.kind == Plan::ONLINE) {
    pl.wake = e.start - p.onlineReady * 60LL;
    pl.arrive = e.start;
    return pl;
  }
  if (!trip) {
    pl.arrive = e.start - p.early * 60LL;
    pl.leave = pl.arrive - p.local * 60LL;
    pl.wake = pl.leave - p.ready * 60LL;
    return pl;
  }
  pl.kind = Plan::TRIP;
  pl.trip = trip;
  long long day = cal::dayStart(e.start);
  int wd = cal::local(day + 12 * 3600).wday;
  const std::vector<int>& deps = wd == 0 ? trip->sunday : wd == 6 ? trip->saturday : trip->weekday;
  long long onward = onwardMinutes(*trip, all) * 60LL, ride = trip->ride * 60LL;
  long long latest = e.start - p.early * 60LL - ride - onward;
  long long dep = 0;
  for (int m : deps) {
    long long d = day + m * 60LL;
    if (d <= latest) dep = d;
  }
  if (!dep) {  // even the first bus is too late: take it anyway
    dep = day + deps.front() * 60LL;
    pl.late = true;
  }
  pl.depart = dep;
  pl.arrive = dep + ride + onward;
  pl.leave = dep - (trip->toStation + trip->margin) * 60LL;
  pl.wake = pl.leave - p.ready * 60LL;
  return pl;
}

long long wakeTime(const Profile& p, long long day, const std::vector<cal::Event>& events, int defaultMin,
                   int leadMin, int earliestMin, const cal::Event** why) {
  if (why) *why = nullptr;
  if (!p.on) return cal::wakeTime(day, events, defaultMin, leadMin, earliestMin);
  long long end = cal::nextDay(day), wake = day + defaultMin * 60LL, marked = 0, floor = day + 4 * 3600LL;
  const cal::Event* by = nullptr;
  for (const auto& e : events) {
    if (e.allDay || e.start < day || e.start >= end) continue;
    if (cal::isWakeEvent(e)) {
      if (!marked || e.start < marked) marked = e.start;
      continue;
    }
    long long w = std::max(plan(p, e).wake, floor);
    if (w < wake) {
      wake = w;
      by = &e;
    }
  }
  if (marked) return marked;
  if (why) *why = by;
  return wake;
}

bool needsAlarm(const Profile& p, long long day, const std::vector<cal::Event>& events, int leadMin, int byMin) {
  long long end = cal::nextDay(day), by = day + byMin * 60LL;
  for (const auto& e : events) {
    if (e.allDay || e.start < day || e.start >= end) continue;
    if (cal::isWakeEvent(e)) return true;
    long long up = p.on ? plan(p, e).wake : e.start - leadMin * 60LL;
    if (up <= by) return true;
  }
  return false;
}

std::vector<std::pair<cal::Event, Plan>> trips(const Profile& p, long long day, const std::vector<cal::Event>& events) {
  std::vector<std::pair<cal::Event, Plan>> out;
  if (!p.on) return out;
  long long end = cal::nextDay(day);
  for (const auto& e : events) {
    if (e.allDay || e.start < day || e.start >= end || cal::isWakeEvent(e)) continue;
    Plan pl = plan(p, e);
    if (pl.kind == Plan::TRIP) out.push_back({e, pl});
  }
  std::sort(out.begin(), out.end(), [](const std::pair<cal::Event, Plan>& a, const std::pair<cal::Event, Plan>& b) {
    return a.second.depart < b.second.depart;
  });
  return out;
}

static std::string hm(long long t) {
  cal::Local l = cal::local(t);
  char b[8];
  snprintf(b, sizeof b, "%02d:%02d", l.h, l.mi);
  return b;
}

std::string describe(const cal::Event& e, const Plan& pl) {
  std::string s = e.title + " " + hm(e.start);
  if (pl.kind == Plan::ONLINE) return s + " (online): up by " + hm(pl.wake) + ".";
  if (pl.kind == Plan::LOCAL) return s + ": leave home " + hm(pl.leave) + ".";
  s += " in " + pl.trip->name + ": leave home " + hm(pl.leave) + " for the " + hm(pl.depart) + " " +
       (pl.trip->by.empty() ? std::string("bus") : pl.trip->by) + ", there about " + hm(pl.arrive);
  if (pl.late) s += " (after the start: it's the first one that day)";
  return s + ".";
}

}  // namespace travel
