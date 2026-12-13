// The Echo: what the board says out loud, and when.
//
// Speech goes through the relay (say.php): Azure turns it into Greek audio (English parts in an
// English voice) and Voice Monkey plays it on the Echo. The board only speaks when you're home
// (home.h) and, except for the wake-up alarm, only in your normal hours (setting echo,
// "10:00-22:10"; empty = the Echo is off). Discord gets every message either way.
//
// What it says:
//   - the wake-up alarm at the briefing time (only when home): an alarm sound and the briefing in
//     Greek, again after 5 and 10 minutes until you press "I'm up" on Discord;
//   - urgent emails (who wrote, and the one-line summary);
//   - new calendar-change cards (Apply on Discord);
//   - a reminder 30 minutes before each timed event in your calendars.
//
// The wording is written for listening: times, days and dates become Greek words, links,
// addresses and symbols are left out. Everything outside the ARDUINO block is tested on the PC.
#pragma once
#include <string>
#include <vector>

#include "cal.h"

namespace echo {

struct Part {
  std::string lang;  // "el" or "en": which voice reads it
  std::string text;
};

// ---- Greek for listening ----
// 0..99 in words; feminine for hours and days of the month ("μία", "τρεις"), else neuter.
std::string number(int n, bool feminine);
// "δέκα και μισή το πρωί", "δώδεκα παρά τέταρτο το μεσημέρι", "οκτώ και είκοσι το βράδυ".
std::string timeWords(int h, int mi);
// "στις δέκα το πρωί", "στη μία και τέταρτο το μεσημέρι".
std::string atTime(long long t);
// "σήμερα", "αύριο", "μεθαύριο", "την Πέμπτη δέκα Δεκεμβρίου", "το Σάββατο πρώτη Μαΐου".
std::string dayWords(long long t, long long now);
// Text made fit to read aloud: links, email addresses and symbols out, "09:30" as words.
std::string speakable(const std::string& s);
// Greek letters in it (else it's read by the English voice).
bool hasGreek(const std::string& s);
// A part in the voice its script needs.
Part part(const std::string& text);

// ---- what is said ----
std::vector<Part> emailParts(const std::string& fromName, const std::string& summary);
std::vector<Part> reminderParts(const cal::Event& e, long long now);
// The board's own short wake-up text, when Sonnet didn't write one.
std::vector<Part> wakeParts(long long now, size_t eventsToday);

// ---- when ----
struct Hours {
  int from = 10 * 60, to = 22 * 60 + 10;  // minutes after midnight
};
// "10:00-22:10". False if it isn't a time range.
bool parseHours(const std::string& s, Hours& h);
bool inHours(const Hours& h, int minuteOfDay);

// The body for the relay's say.php. first: the alarm's first play (the relay then says when
// the music may start, if a music trigger is set up).
std::string body(const std::string& id, long long made, bool alarm, const std::vector<Part>& parts,
                 bool first = false);
// The body that asks the relay to start the wake-up music (a Voice Monkey trigger).
std::string musicBody(const std::string& id, long long made);

#ifdef ARDUINO
// Is the Echo set up (setting echo holds the hours)?
bool enabled();
// Say it if you're home and it's within your hours (any task; queued for the relay task).
// why: a short label ("urgent email") shown in STATUS when it's skipped. anyHour: also outside
// your hours, like the wake-up alarm (the "time to go" reminder before a trip).
void say(const std::string& why, const std::vector<Part>& parts, bool anyHour = false);
// Relay task: what say.php answered.
// musicAfter: seconds until the wake-up music should start (0: none).
void result(bool ok, const std::string& err, long musicAfter = 0);
// Would a wake-up alarm play now (Echo on, you're home)?
bool alarmWanted();
// The wake-up alarm with the spoken briefing; repeats until stopAlarm() (or 3 times).
void startAlarm(const std::string& day, const std::vector<Part>& parts);
// "I'm up" pressed.
bool stopAlarm();
// Say it now whatever the time and place (ECHO TEST over USB). False if the Echo is off.
bool test(const std::string& text);
// Relay task: alarm repeats and event reminders.
void tick();
// The wake-up alarm or its music is still going (a planned restart waits for it).
bool active();
// Extra STATUS fields: ,"echo":{...}
std::string statusFields();
#endif

}  // namespace echo
