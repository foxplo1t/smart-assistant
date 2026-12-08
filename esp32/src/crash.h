// What the board was doing when it crashed.
//
// The mail and relay tasks leave a short note of what they're doing
// (crash::doing). The notes live in memory that survives a crash reboot (RTC,
// not cleared at reset). At the next boot, after a crash or watchdog, they're
// combined with the core dump the chip saved to flash (which task, where, and
// why) into one line for Discord and `esp status`. The core dump is then
// erased, so it's reported once.
#pragma once
#include <string>

namespace crash {

// Note what the calling task is doing ("writing a reply draft for #123"). Cheap.
void doing(const std::string& what);

// At boot, with resetReason() from main.cpp. Returns the crash line ("" if this
// wasn't a crash) and keeps it for statusFields().
std::string begin(const std::string& resetReason);

// ,"crash":{"note","task","pc","ra","reason","same_fw"} after a crash; "" otherwise.
// same_fw: the crash was in this firmware (not one that was rolled back), so pc/ra match its code.
std::string statusFields();

}  // namespace crash
