#include "health.h"

#ifdef ARDUINO
#include <Arduino.h>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <string.h>
#include <time.h>

#include <atomic>
#include <mutex>

#include "briefing.h"
#include "claude_api.h"
#include "console.h"
#include "echo.h"
#include "mail.h"
#include "ota.h"
#endif

namespace health {

static const long long MIN_UPTIME_S = 10 * 60;      // never restart sooner (no loops)
static const long long NIGHTLY_AFTER_S = 20 * 3600;  // the nightly restart needs this much uptime
static const int NIGHTLY_HOUR = 4;                   // 04:00-04:59 local time
static const long long WAKE_BEFORE_S = 90 * 60;      // no planned restart from 90 minutes before
static const long long WAKE_AFTER_S = 75 * 60;       // the wake-up time until 75 minutes after it

bool nearWake(long long now, long long wake) {
  return wake > 0 && now >= wake - WAKE_BEFORE_S && now <= wake + WAKE_AFTER_S;
}

bool shouldRestart(bool wanted, long long uptimeS, int localHour, bool quiet) {
  if (uptimeS < MIN_UPTIME_S || !quiet) return false;
  if (wanted) return true;
  return uptimeS >= NIGHTLY_AFTER_S && localHour == NIGHTLY_HOUR;
}

#ifdef ARDUINO

// Why the last planned restart happened: kept in RTC memory, which a software restart leaves alone.
static const uint32_t MAGIC = 0x48454c54;  // "HELT"
RTC_NOINIT_ATTR static uint32_t lastMagic;
RTC_NOINIT_ATTR static char lastWhy[64];

static std::mutex mu;
static std::string bootWhy;  // why this boot's restart was planned; "" = it wasn't
static std::string wantWhy;  // "" = not asked for
static std::atomic<bool> wanted{false};

void begin() {
  // Read once, then cleared: a later crash, restart command or power cut isn't a planned
  // restart, so the reason must not stick to the boots after it.
  if (lastMagic == MAGIC) {
    lastWhy[sizeof(lastWhy) - 1] = 0;
    bootWhy = lastWhy;
  }
  lastMagic = 0;
}

void requestRestart(const char* why) {
  std::lock_guard<std::mutex> l(mu);
  if (wantWhy.empty()) wantWhy = why;
  wanted = true;
  console::emit(std::string("{\"evt\":\"health\",\"did\":\"restart_wanted\",\"why\":\"") + why + "\"}");
}

size_t largestBlock() { return heap_caps_get_largest_free_block(MALLOC_CAP_8BIT); }

static bool quiet(bool outboxEmpty) {
  if (!outboxEmpty || ota::onProbation() || echo::active() || !mail::quiet()) return false;
  if (briefing::nearWake()) return false;  // a restart now could forget you're home and skip the alarm
  std::unique_lock<std::mutex> busy(claude::lock(), std::try_to_lock);
  return busy.owns_lock();
}

void tick(bool outboxEmpty, void (*beforeRestart)()) {
  long long up = (long long)(millis() / 1000);
  time_t now = time(nullptr);
  struct tm lt;
  localtime_r(&now, &lt);
  int hour = now > 1700000000 ? lt.tm_hour : -1;
  bool want = wanted;
  if (up < MIN_UPTIME_S) return;
  if (!want && !(up >= NIGHTLY_AFTER_S && hour == NIGHTLY_HOUR)) return;  // nothing to do: skip the checks
  if (!shouldRestart(want, up, hour, quiet(outboxEmpty))) return;
  std::string why;
  {
    std::lock_guard<std::mutex> l(mu);
    why = want ? wantWhy : "the nightly restart";
  }
  if (beforeRestart) beforeRestart();
  restartNow(why.c_str());
}

void restartNow(const char* why) {
  lastMagic = MAGIC;
  strncpy(lastWhy, why, sizeof(lastWhy) - 1);
  lastWhy[sizeof(lastWhy) - 1] = 0;
  console::emit("{\"evt\":\"health\",\"did\":\"restart\",\"why\":\"" + std::string(why) + "\",\"heap_block\":" +
                std::to_string(largestBlock()) + "}");
  delay(300);
  ESP.restart();
}

std::string statusFields() {
  std::string s = ",\"heap_block\":" + std::to_string(largestBlock());
  if (!bootWhy.empty()) s += ",\"planned_restart\":\"" + bootWhy + "\"";
  if (wanted) s += ",\"restart_wanted\":true";
  return s;
}

#endif

}  // namespace health
