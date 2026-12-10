// The morning briefing and the calendar link (runs in the relay task).
//
//   - Reads your Apple (iCloud) calendar over CalDAV every 2 hours with an
//     app-specific password (settings cal_user / cal_pass), keeping the next 15
//     days in RAM. The coming 14 days become a "My schedule" section added to
//     the about-me notes Sonnet gets for reply drafts.
//   - Each morning at your wake time it posts a briefing to Discord: today's
//     events, the weather (Open-Meteo, setting wx), the email that came in
//     overnight, and a look at tomorrow. Sonnet writes it when the AI is on.
//
// The wake time: a calendar event called "Wake up" / "Alarm" / "Ξύπνημα" sets it
// exactly; otherwise the default time (setting brief, "08:00,60,06:30"), or an hour
// before the first event when that's earlier, but never before 06:30.
#pragma once
#include <string>
#include <vector>

#include "cal.h"

namespace briefing {

// One step of the work, called from the relay task's loop. freeLink closes the
// relay's own TLS connection before this opens one (RAM for one link at a time).
void tick(void (*freeLink)());

// Send the briefing now (/briefing on Discord, BRIEF over USB). seq: the Discord
// command's number, 0 from USB.
void request(long seq);
// Read the calendar again on the next tick (CAL REFRESH over USB).
void requestRefresh();
// The briefing now, with the Echo's wake-up alarm if you're home (ECHO ALARM over USB).
void requestAlarm();
// Close to the wake-up time (or a wake-up alarm waiting for your phone): health.cpp doesn't
// restart the board then.
bool nearWake();
// Events (all calendars) starting between from and to, from the copy in RAM (any task).
std::vector<cal::Event> eventsBetween(long long from, long long to);

// The "## My schedule" section for the drafts; "" when the calendar isn't set up
// or hasn't been read yet.
std::string scheduleNote();

// ---- CalDAV for school.cpp (relay task only) ----
struct Dav {
  const char* method = "GET";
  std::string url;               // changed to the final address after redirects
  const char* depth = nullptr;   // Depth header
  std::string body;
  const char* type = "application/xml; charset=utf-8";
  std::string ifMatch;           // If-Match: only change what we read
  bool ifNoneMatch = false;      // If-None-Match: *  (create only)
  bool auth = true;              // the iCloud address and app-specific password
  bool dropTimezones = false;    // leave out VTIMEZONE blocks as the reply arrives (event lists)
  cal::StreamFilter* filter = nullptr;  // or keep only what this filter keeps (the cap applies to that)
  bool http10 = false;  // ask for HTTP/1.0: one plain reply, then the server closes (no chunks)
  // Bytes to set aside for the reply before the TLS connection opens, while the heap still has a
  // large free block: the handshake splits it up, and growing the reply later then needs a new
  // block next to the old one. 0: grow as the reply arrives.
  size_t reserve = 0;
  std::string etag;              // out: the reply's ETag
};
// One HTTPS request (redirects followed). The HTTP status, or < 0 with err.
int dav(Dav& d, std::string& reply, size_t cap, std::string& err);
// The address of your calendar called `name` (lists them again once if it isn't known).
bool calendarUrl(const std::string& name, std::string& url, std::string& why);

// Extra STATUS fields: ,"calendar":{...},"briefing":{...}
std::string statusFields();

}  // namespace briefing
