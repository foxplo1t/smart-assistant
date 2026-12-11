// Keeping the board healthy over long uptimes.
//
// The heap breaks into small pieces after many hours of TLS connections and large replies, until a
// calendar reply or a web page no longer fits in one free block. The work that hit it is put back
// (school.cpp, news.cpp) and the board restarts cleanly at the next quiet moment; the waiting
// calendar checks are kept in flash across the restart. The board also restarts once a night
// (04:00-05:00 local time) after a day of uptime, so it rarely gets that far.
//
// "Quiet" means: no firmware on probation (a restart would roll it back), Gmail not fetching,
// drafting or sending and no queued draft jobs, no Discord messages waiting to go out, no wake-up
// alarm or music in progress, not near the wake-up time, and no Claude call running.
#pragma once
#include <stddef.h>

#include <string>

namespace health {

// The decision itself (tested on the PC). uptimeS: seconds since boot; localHour: 0-23.
// wanted: a module ran out of memory. Never within the first 10 minutes (no restart loops).
bool shouldRestart(bool wanted, long long uptimeS, int localHour, bool quiet);
// From 90 minutes before the wake-up time to 75 minutes after it: no planned restart then.
bool nearWake(long long now, long long wake);

#ifdef ARDUINO
// Setup, once: reads why the board restarted, if it was a planned restart.
void begin();
// Any task: ask for a restart at the next quiet moment.
void requestRestart(const char* why);
// Relay task, once per loop: restarts the board when it should and may. outboxEmpty: no Discord
// messages waiting. beforeRestart: saves what must survive (the calendar queue).
void tick(bool outboxEmpty, void (*beforeRestart)());
// Restart now, whatever is going on, with the reason shown in `esp status` afterwards. For when
// the board can't work at all (no Wi-Fi), so there is nothing to wait for.
void restartNow(const char* why);
// Largest free block on the heap (what a big reply needs), in bytes.
size_t largestBlock();
// Extra STATUS fields: ,"heap_block":N,"planned_restart":"..."
std::string statusFields();
#endif

}  // namespace health
