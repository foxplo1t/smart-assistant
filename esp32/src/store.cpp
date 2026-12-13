#include "store.h"

#include <Preferences.h>
#include <string.h>

#include <algorithm>

#include "vault.h"

namespace store {

static const char* SETTINGS_NS = "cfg";
static const char* POSITION_NS = "mail";
static const char* KEYS[] = {"wifi_ssid", "wifi_pass", "imap_user", "imap_pass"};  // required
// Optional: sorting works without them, just less. relay_*: the Discord relay. muted/paused:
// changed from Discord or the PC. style: how you write, for the drafts. ai_cap: daily AI budget in dollars.
// discord_pk / discord_app / owner_id: Discord's public key, the bot's application id and
// your user id, to check button presses (public values, not secrets). cal_user / cal_pass: the
// iCloud address and an app-specific password, to read the calendar. brief: morning briefing
// times ("08:00,60,06:30" or "off"). wx: "latitude,longitude" for the weather. phone_mac: your
// phone's Wi-Fi address (home.h). echo: the hours the Echo may speak, "10:00-22:10" (echo.h).
// imap_user2/imap_pass2, imap_user3/imap_pass3: up to two more Gmail accounts (accounts.h).
// watch: Wi-Fi addresses to watch, comma-separated (guard.h).
// travel: how you get places, JSON (travel.h): the wake-up counts getting ready and the trip.
static const char* OPTIONAL_KEYS[] = {"api_key",  "vip",         "relay_url",  "relay_secret", "muted",
                                      "paused",   "style",       "ai_cap",     "discord_pk",   "discord_app",
                                      "owner_id", "cal_user",    "cal_pass",   "brief",        "wx",
                                      "exams",    "phone_mac",   "echo",       "imap_user2",   "imap_pass2",
                                      "imap_user3", "imap_pass3", "watch",    "travel"};

bool isSettingKey(const char* key) {
  for (const char* k : KEYS)
    if (strcmp(k, key) == 0) return true;
  for (const char* k : OPTIONAL_KEYS)
    if (strcmp(k, key) == 0) return true;
  return false;
}

bool setSetting(const char* key, const std::string& value) {
  if (!isSettingKey(key)) return false;
  Preferences p;
  if (!p.begin(SETTINGS_NS, false)) return false;
  std::string stored = value.empty() ? "" : vault::seal(value);  // sealed with the chip's key when there is one
  bool ok = p.putString(key, stored.c_str()) == stored.size() || value.empty();
  p.end();
  return ok;
}

std::string getSetting(const char* key) {
  Preferences p;
  if (!p.begin(SETTINGS_NS, true)) return "";
  String v = p.getString(key, "");
  p.end();
  std::string plain;
  return vault::open(std::string(v.c_str()), plain) ? plain : "";
}

bool hasSetting(const char* key) { return !getSetting(key).empty(); }

void clearSettings() {
  Preferences p;
  if (p.begin(SETTINGS_NS, false)) {
    p.clear();
    p.end();
  }
  if (p.begin(POSITION_NS, false)) {
    p.clear();
    p.end();
  }
}

std::string missingSettings() {
  std::string out;
  for (const char* k : KEYS) {
    if (!hasSetting(k)) {
      if (!out.empty()) out += ",";
      out += k;
    }
  }
  return out;
}

// The main account keeps the names it always had ("uidv", "last"), so an update doesn't lose its place.
static std::string posKey(const char* name, int account) {
  return account <= 0 ? std::string(name) : std::string(name) + std::to_string(account + 1);
}

void loadPosition(int account, uint32_t& uidValidity, uint32_t& lastUid) {
  Preferences p;
  uidValidity = lastUid = 0;
  if (!p.begin(POSITION_NS, true)) return;
  uidValidity = p.getUInt(posKey("uidv", account).c_str(), 0);
  lastUid = p.getUInt(posKey("last", account).c_str(), 0);
  p.end();
}

void savePosition(int account, uint32_t uidValidity, uint32_t lastUid) {
  Preferences p;
  if (!p.begin(POSITION_NS, false)) return;
  p.putUInt(posKey("uidv", account).c_str(), uidValidity);
  p.putUInt(posKey("last", account).c_str(), lastUid);
  p.end();
}

}  // namespace store

namespace store {

// Crash-loop guard: which email the mail loop is handling, and how many times
// it has started on it. Survives a crash, so a reboot can tell.
int beginAttempt(uint32_t uid) {
  Preferences p;
  if (!p.begin(POSITION_NS, false)) return 1;
  int tries = p.getUInt("busy", 0) == uid ? (int)p.getUChar("tries", 0) + 1 : 1;
  p.putUInt("busy", uid);
  p.putUChar("tries", (uint8_t)std::min(tries, 200));
  p.end();
  return tries;
}

void endAttempt() {
  Preferences p;
  if (!p.begin(POSITION_NS, false)) return;
  p.putUInt("busy", 0);
  p.putUChar("tries", 0);
  p.end();
}

uint32_t countBoot() {
  Preferences p;
  if (!p.begin("sys", false)) return 0;
  uint32_t n = p.getUInt("boots", 0) + 1;
  p.putUInt("boots", n);
  p.end();
  return n;
}

}  // namespace store
