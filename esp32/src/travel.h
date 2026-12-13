// Getting there: the wake-up and reminders count the time to get ready and the trip.
//
// The profile (setting "travel", sent by `manage.py esp travel` from travel.json, which stays on the
// PC and out of git) says how long getting ready takes, how long the walk is to places in your own
// town, and how to reach other towns: the walk to the bus station, the intercity bus timetable
// (weekday, Saturday, Sunday), the ride, and the time from the far station to each place there.
//
// An event's place is read from its location and title: words of a trip (Θεσσαλονίκη, Σίνδος ...)
// mean that trip; online words (Zoom, Teams ...) mean no travel; anything else is in town. Matching
// ignores case and Greek accents.
//
// For a trip, the bus is the last one that still gets you there `early` minutes before the start;
// when even the first bus of the day can't, it's the first one and the plan says you'll be late.
// You leave home `toStation` + `margin` minutes before it and wake `ready` minutes before leaving.
#pragma once
#include <string>
#include <vector>

#include "cal.h"

namespace travel {

struct Onward {
  std::vector<std::string> match;  // folded words; empty = anywhere else in that town
  int minutes = 30;                // from the far bus station to the place
};

struct Trip {
  std::string name, by;            // "Θεσσαλονίκη", "ΚΤΕΛ"
  std::vector<std::string> match;  // folded words that put an event on this trip
  int toStation = 15, margin = 5, ride = 90;
  std::vector<int> weekday, saturday, sunday;  // departures, minutes after midnight, sorted
  std::vector<Onward> onward;
};

struct Profile {
  bool on = false;
  int ready = 60;         // getting ready, before leaving home
  int early = 10;         // be there this long before the start
  int local = 10;         // door to door to a place in your own town
  int onlineReady = 15;   // an online event: up this long before
  std::vector<std::string> online;  // folded words: no travel
  std::vector<Trip> trips;
};

// The setting's JSON. Empty or "off": a profile that is off (the old wake-up rule applies).
// False with err when it is malformed.
bool parse(const std::string& json, Profile& p, std::string& err);

// Lower case, no Greek accents, final sigma as sigma (for matching places).
std::string fold(const std::string& utf8);

struct Plan {
  enum Kind { LOCAL, ONLINE, TRIP } kind = LOCAL;
  long long wake = 0;     // when to get up for it
  long long leave = 0;    // leave home (0 online)
  long long depart = 0;   // the bus (trip)
  long long arrive = 0;   // there (trip: bus + onward; otherwise the start minus `early`)
  bool late = false;      // even the first bus arrives after the start
  const Trip* trip = nullptr;
};

// The plan for a timed event (an all-day one gets kind LOCAL and wake 0).
Plan plan(const Profile& p, const cal::Event& e);

// The wake-up for `day`: a "Wake up" event sets it exactly; otherwise the default time, or earlier
// when an event that day needs it (never before 04:00). With the profile off: cal::wakeTime.
// `why` (optional) gets the event that set it, or stays null.
long long wakeTime(const Profile& p, long long day, const std::vector<cal::Event>& events, int defaultMin,
                   int leadMin, int earliestMin, const cal::Event** why = nullptr);

// Does `day` need the wake-up alarm? Yes for a "Wake up" event, or a timed event you'd have to be up
// for by `byMin` minutes after midnight (12:00: a class at 13:00 still rings; an evening one doesn't).
// An empty day, or only all-day entries, doesn't. With the profile off, "up for" = start - leadMin.
bool needsAlarm(const Profile& p, long long day, const std::vector<cal::Event>& events, int leadMin, int byMin = 12 * 60);

// The trips of `day`'s timed events, in order (for the briefing, the evening note and reminders).
std::vector<std::pair<cal::Event, Plan>> trips(const Profile& p, long long day, const std::vector<cal::Event>& events);

// "UniHack CTF 09:00 in Θεσσαλονίκη: leave home 07:10 for the 07:30 ΚΤΕΛ, there about 10:00 (after the
// start: it's the first bus that day)."
std::string describe(const cal::Event& e, const Plan& pl);

}  // namespace travel
