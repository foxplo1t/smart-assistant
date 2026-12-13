// Calendar changes from university email and department news.
//
// An email from the university (an @ihu.gr or @ihu.edu.gr address, so also
// eLearning notices forwarded to Gmail), or a new or edited post on the
// department site (news.cpp), goes to Sonnet with your upcoming events from the
// "Σχολή" calendar, plus the timetable PDF a post links to. If it moves,
// cancels or adds a class, lab, exam or deadline, or changes the weekly
// program, the board posts the change on Discord with Apply and Skip buttons.
// Nothing changes until you press Apply; Undo puts it back.
//
// The board writes only to "Σχολή", and marks every event it writes with
// X-MAIL-BOARD (timetable.py keeps those changes when it rewrites the timetable).
// A change to one date of a weekly class becomes an exception for that date
// (RECURRENCE-ID); a cancelled one stays visible as "Ακυρώθηκε: ...". A weekly
// change from a date on ends the old series the week before and starts a new
// one (or, if nothing of it has happened yet, moves the whole series), keeping
// the holidays free.
//
// Everything outside the ARDUINO block is plain C++, tested on the PC.
#pragma once
#include <string>
#include <utility>
#include <vector>

#include "echo.h"

namespace school {

extern const char* const CALENDAR;  // "Σχολή"
extern const char* const HOME;      // "Σπίτι": personal email (bookings, appointments)
extern const char* const WORK;      // "Εργασία": personal email that is clearly about a job

struct Mail {
  std::string fromName, fromAddr, subject, date, text;
  std::vector<std::string> docs;  // PDF links (a timetable): Sonnet reads them itself
  bool post = false;              // a department-site post, not an email
  bool personal = false;          // ordinary Gmail (Haiku saw a date in it): "Σπίτι" / "Εργασία"
  int tries = 0;                  // checks that ran out of memory (it is retried after a restart)
};

// An event the model may refer to (E1, E2, ...): one occurrence in "Σχολή" (or, for
// personal email, in "Σπίτι" / "Εργασία").
struct Slot {
  std::string uid, href, title, location;
  long long start = 0, end = 0;
  bool allDay = false, recurring = false;
  std::string cal;  // the calendar it is in
};

typedef std::vector<std::pair<long long, long long>> Ranges;

struct Change {
  std::string op;  // add | move | cancel | weekly (a weekly class changes from this date on)
  Slot target;     // move / cancel / weekly: the event as it is now (weekly: the first one that changes)
  std::string title, room, why;  // title: add only. why: the sentence from the email
  long long start = 0, end = 0;  // add / move / weekly: the new times (weekly: of the first new one)
  bool allDay = false;
  bool weekly = false;   // add: every week until `until`
  long long until = 0;   // add weekly: the last day (the semester's last weekly class)
  Ranges breaks;         // add weekly / weekly: days without classes (holidays), from the calendar
  std::string cal;       // the calendar changed ("" = "Σχολή")
};

// Days without classes: all-day events titled "Αργία...", "Διακοπές..." or "... όχι μαθήματα".
Ranges breaksOf(const std::vector<Slot>& slots);
// The end of the last weekly class in the list (for a new weekly class), or 0.
long long semesterEnd(const std::vector<Slot>& slots);

// From the university? (the domain or one of its subdomains)
bool fromSchool(const std::string& addr);

// How many changes one email (3) or post with a timetable PDF (8) may bring.
size_t maxChanges(const Mail& m);
// The Sonnet request: the email (or post, with its PDFs), today's date and the upcoming events.
// A personal email gets its own prompt: appointments, bookings, deadlines; no weekly program.
std::string checkRequest(const Mail& m, const std::vector<Slot>& slots, long long now);
// The changes Sonnet found (often none), checked: known events, real dates,
// sensible times, nothing in the past. False only when the call itself failed.
// personal: no weekly changes, and an added event goes to "Σπίτι" or "Εργασία".
bool parseCheck(int status, const std::string& body, const std::vector<Slot>& slots, long long now,
                std::vector<Change>& out, long& tokIn, long& tokOut, std::string& note, size_t maxOut = 3,
                bool personal = false);

// An added event with a day but no hours, from an email with links: worth reading the hours off
// the event's own page. hoursRequest asks Sonnet to open it (web_fetch); parseHours puts the
// hours, room and the line they came from into c (false, c unchanged, when none were found).
bool needsHours(const Mail& m, const Change& c);
std::string hoursRequest(const Mail& m, const Change& c);
bool parseHours(int status, const std::string& body, Change& c, long& tokIn, long& tokOut, std::string& note);

// "Thu 7 Jan 10:00-12:00", "Sun 20 Dec (all day)".
std::string when(long long start, long long end, bool allDay);
// The Discord message lines for a change.
std::vector<std::string> describe(const Change& c);
// The lines of one card holding several changes from one email: each numbered, with its quote.
std::vector<std::string> describeAll(const std::vector<Change>& cs);
// The same, in Greek for the Echo.
std::vector<echo::Part> spoken(const Change& c, long long now);

// ---- iCalendar ----
std::string escapeText(const std::string& s);
// One content line folded at 75 bytes (never inside a UTF-8 character), without the final CRLF.
std::string fold(const std::string& line);
// The note put in the event's description: where the change came from.
std::string noteText(const std::string& subject, const std::string& why, bool post = false);
// A new event (op "add"; with c.weekly a weekly series), or the new series of a "weekly" change
// (from c.start until `until`, a UTC RRULE value, "" for no end).
std::string newEventIcs(const Change& c, const std::string& uid, const std::string& mark, const std::string& note,
                        long long now, const std::string& until = "");
// A "weekly" change on the resource: a series with earlier weeks is cut before the change
// (inPlace false: then newEventIcs makes the new series, until = the old end); one that hasn't
// started yet is moved as a whole (inPlace true). old: the components as they were, for undo.
bool weeklyIcs(const std::string& ics, const Change& c, const std::string& mark, const std::string& note, long long now,
               std::string& out, std::string& old, bool& inPlace, std::string& until, std::string& why);
// The calendar resource `ics` with the move / cancel applied. old: the event's
// components as they were, for undo.
bool editIcs(const std::string& ics, const Change& c, const std::string& mark, const std::string& note, long long now,
             std::string& out, std::string& old, std::string& why);
// `ics` with the components of `uid` put back to `old`.
bool restoreIcs(const std::string& ics, const std::string& uid, const std::string& old, std::string& out,
                std::string& why);

// ---- a proposed change, as kept in flash ----
struct Record {
  std::string id;
  char state = 'p';  // p: waiting for you, a: applied, s: skipped
  Change c;
  std::string subject, fromName, fromAddr;
  bool post = false;  // from a department-site post
  std::string newUid, newHref, old;  // once applied: the added event, or what an edit replaced
  std::string group;  // several changes from one email share one card: the id of its first change ("": alone)
};
std::string encode(const Record& r);
bool decode(const std::string& s, Record& r);

// A waiting email or post, kept in flash across a planned restart (one JSON object).
std::string encodeMail(const Mail& m);
bool decodeMail(const std::string& s, Mail& m);

#ifdef ARDUINO
// Mail task / news: hand over a university email, a personal email with a date, or a post
// (dropped if 4 are already waiting).
void offer(const Mail& m);
// Relay task: a press of Apply (calok), Skip (calno) or Undo (calundo).
void requestPress(const std::string& action, const std::string& id);
// Relay task: post a change on Discord with Apply / Skip (exams from news.cpp). Returns its id ("" if it
// couldn't be kept). subject: shown as "Email"/"Post"; fromName: the sender line.
std::string propose(const Change& c, const std::string& subject, const std::string& fromName, bool post);
// A kept change, by id.
bool recordOf(const std::string& id, Record& r);
// Relay task: one step of the work (a press, or checking one email or post). One that runs out
// of memory is put back and a restart is asked for (health.h); it is retried after it.
void tick(void (*freeLink)());
// Relay task, right before a planned restart: keep the waiting emails and posts in flash.
// They are read back (and the file removed) by the first tick after the restart.
void saveQueue();
// The kept changes, newest first: {"evt":"school","items":[...]}.
std::string listJson();
// Extra STATUS fields: ,"school":{...}
std::string statusFields();
#endif

}  // namespace school
