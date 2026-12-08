// Your Apple (iCloud) calendar: reading CalDAV replies and iCalendar events, the
// morning-briefing time, the schedule notes for drafts, and the weather line.
// Plain C++ (no network), tested on the PC. The network side is briefing.cpp.
#pragma once
#include <string>
#include <vector>

namespace cal {

struct Event {
  std::string title, location, calendar, uid;
  long long start = 0, end = 0;  // unix time
  bool allDay = false;
};

// The local zone used for all-day and TZID times and for the briefing: minutes east of
// UTC outside summer time, and whether EU summer time applies. Default: Greece (120, true).
void setZone(int standardMinutes, bool euSummerTime);

// ---- iCalendar ----
// Reads the VEVENTs in `ics` and adds every occurrence that overlaps [from, to) to `out`.
// Repeating events are expanded (RRULE with FREQ DAILY/WEEKLY/MONTHLY/YEARLY, INTERVAL,
// COUNT, UNTIL, BYDAY, and EXDATE); a moved or cancelled single occurrence (RECURRENCE-ID)
// replaces the regular one. Times with a TZID are read in the board's own time zone
// (Greece), "Z" times as UTC, dates as all-day. Cancelled events are left out.
void parseIcs(const std::string& ics, long long from, long long to, const std::string& calendar,
              std::vector<Event>& out);

// Sorted by start, duplicates (same title and start) removed.
void tidy(std::vector<Event>& events);

// ---- CalDAV ----
// Keeps part of a reply as it arrives in pieces, so the rest never takes RAM.
class StreamFilter {
 public:
  virtual ~StreamFilter() {}
  virtual void feed(const char* data, size_t n, std::string& out) = 0;  // appends what is kept
  virtual void finish(std::string& out) = 0;                            // the rest, at the end
};

// Drops the VTIMEZONE blocks from CalDAV text. iCloud adds a ~2.5 KB one to every
// event, and the board reads TZID times in its own zone anyway.
class TzFilter : public StreamFilter {
 public:
  void feed(const char* data, size_t n, std::string& out) override;
  void finish(std::string& out) override;
 private:
  std::string pend_;
  bool skipping_ = false;
};

// One <response> of a multistatus reply.
struct DavItem {
  std::string href, name, data;  // data: calendar-data (the iCalendar text), unescaped
  bool calendar = false;         // a calendar collection
  bool events = false;           // holds events (not just reminders)
};
std::vector<DavItem> parseMultistatus(const std::string& xml);
// The <href> inside the first <prop> element named `prop` ("current-user-principal",
// "calendar-home-set"), or "".
std::string propHref(const std::string& xml, const char* prop);
// `href` made absolute against `base` ("https://host[:port]/path").
std::string resolve(const std::string& base, const std::string& href);

std::string principalQuery();   // PROPFIND body
std::string homeQuery();        // PROPFIND body
std::string calendarsQuery();   // PROPFIND body (Depth: 1)
std::string eventsQuery(long long from, long long to);  // REPORT body (Depth: 1)

// ---- writing events (school.cpp) ----
struct Local {
  int y, mo, d, h, mi, wday;  // wday: 0 = Sunday
};
// Wall-clock fields of t in the board's zone, and back.
Local local(long long t);
long long fromLocal(int y, int mo, int d, int h, int mi);
bool validDate(int y, int mo, int d);
std::string utcStamp(long long t);    // "20261210T080000Z"
std::string localStamp(long long t);  // "20261210T100000" (board's zone)
std::string dateStamp(long long t);   // "20261210" (local date)
// The iCalendar text as lines, continuation lines joined.
std::vector<std::string> unfoldLines(const std::string& ics);
// The time in a DTSTART / DTEND / RECURRENCE-ID line. False if it has none.
bool lineTime(const std::string& line, long long& t, bool& isDate);

// ---- briefing ----
// Local midnight of the day containing t.
long long dayStart(long long t);
// Local midnight of the following day (23, 24 or 25 hours later).
long long nextDay(long long day);
// A timed event named "Wake up", "Alarm" or "Ξύπνημα..." marks the briefing time itself.
bool isWakeEvent(const Event& e);
// When to brief on the day starting at `day`: at the first wake-up event if there is one;
// otherwise at defaultMin minutes after midnight, or leadMin before the first timed event
// if that's earlier, but never before earliestMin.
long long wakeTime(long long day, const std::vector<Event>& events, int defaultMin, int leadMin, int earliestMin);
// "09:00-10:30", "until 01:00" (started the day before), "22:00 onwards", or "all day".
std::string timeRange(const Event& e, long long day);
// One line per event of that day ("09:00-10:30 Lecture (Room 2)"), by start.
std::vector<std::string> dayLines(const std::vector<Event>& events, long long day);
// The schedule section added to the about-me notes: the coming `days` days, at most maxBytes.
std::string scheduleNote(const std::vector<Event>& events, long long now, int days, size_t maxBytes);
// "Monday 8 December".
std::string dayName(long long t);
// Parses "HH:MM" into minutes after midnight; fallback when it isn't one.
int minutesOf(const std::string& hhmm, int fallback);

// ---- weather (Open-Meteo, no key) ----
std::string weatherPath(const std::string& lat, const std::string& lon);
// "Light rain, 9 to 15°C, 70% chance of rain" from the forecast JSON; "" if unreadable.
std::string weatherLine(const std::string& json);

}  // namespace cal
