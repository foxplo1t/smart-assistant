// Settings and mail position, kept in the board's flash (NVS).
#pragma once
#include <stdint.h>

#include <string>

namespace store {

// Setting names that may be written over USB. Values are never printed.
// Required: wifi_ssid, wifi_pass, imap_user, imap_pass.
// Optional: api_key, vip, relay_url, relay_secret, muted, paused, style, ai_cap,
// discord_pk, discord_app, owner_id, cal_user, cal_pass, brief, wx, exams, phone_mac, echo,
// imap_user2, imap_pass2, imap_user3, imap_pass3 (more Gmail accounts, accounts.h), watch (guard.h).
bool isSettingKey(const char* key);
bool setSetting(const char* key, const std::string& value);
std::string getSetting(const char* key);
bool hasSetting(const char* key);
void clearSettings();

// Comma-separated names of required settings that are still empty.
std::string missingSettings();

// Gmail position of one account (0 = the main one): which mailbox version (UIDVALIDITY) and the
// last message handled.
void loadPosition(int account, uint32_t& uidValidity, uint32_t& lastUid);
void savePosition(int account, uint32_t uidValidity, uint32_t lastUid);

// Crash-loop guard around one email (its ref, accounts.h): beginAttempt() returns how many times the
// board has started on `uid` without finishing (1 = first try); endAttempt()
// clears it.
int beginAttempt(uint32_t uid);
void endAttempt();

// Counts boots (kept in flash); returns this boot's number.
uint32_t countBoot();

}  // namespace store
