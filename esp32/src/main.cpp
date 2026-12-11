// Email assistant - step 4: Wi-Fi, settings over USB, Gmail IMAP IDLE, sorting each
// new email (code filters + Haiku 5.5), reply drafts by Sonnet 5.5 saved in Gmail
// Drafts, a daily AI budget, and Discord alerts/summaries/buttons through the relay
// on the hosting. Results also go out over USB as JSON.
#include <Arduino.h>
#include <WiFi.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdlib.h>
#include <time.h>

#include "briefing.h"
#include "echo.h"
#include "health.h"
#include "guard.h"
#include "home.h"
#include "news.h"
#include "school.h"
#include "budget.h"
#include "console.h"
#include "crash.h"
#include "mail.h"
#include "mime.h"
#include "profile.h"
#include "ota.h"
#include "vault.h"

// New firmware installed over Wi-Fi stays on probation until ota::tick() confirms
// it (Gmail and the relay work); Arduino must not mark it good by itself at boot.
extern "C" bool verifyRollbackLater() { return true; }
#include "relay_link.h"
#include "store.h"

#ifndef FW_VERSION
#define FW_VERSION "dev"
#endif

// The mail loop runs here and opens a second TLS link (Claude, SMTP) from deep
// inside it: 8 KB (the default) overflowed in 0.4.2. 20 KB leaves room.
SET_LOOP_TASK_STACK_SIZE(20 * 1024);

static const char* GREECE_TZ = "EET-2EEST,M3.5.0/3,M10.5.0/4";
static uint32_t nextAttemptMs = 0;  // the main Gmail account's next connection
static uint32_t netRetryMs = 0;     // Wi-Fi or the clock failed: nothing before this
static uint32_t backoffMs = 0;
static uint32_t lastSetupNagMs = 0;
static bool wifiStarted = false;
// Joining the Wi-Fi again. After a power cut the board is up before the router; its first try fails
// and the driver's own reconnecting can stop for good (2026-12-11: 15 hours on "connecting" after
// the router came back). So: a fresh start of the connection every minute while it's down, and a
// restart after 15 minutes without Wi-Fi, since nothing works without it anyway.
static const uint32_t WIFI_RESTART_EVERY_MS = 60UL * 1000, WIFI_GIVE_UP_MS = 15UL * 60 * 1000;
static uint32_t wifiBegunMs = 0, wifiDownSinceMs = 0;
static volatile int wifiReason = 0;  // why the last connection attempt or link ended (Wi-Fi driver code)
static uint32_t bootNo = 0;

static const char* resetReason() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power_on";
    case ESP_RST_SW: return "restart";
    case ESP_RST_PANIC: return "crash";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_EXT: return "reset_button";
    default: return "other";
  }
}

// Bytes of stack a task has never touched (its low-water mark).
static long stackFree(const char* task) {
  TaskHandle_t h = xTaskGetHandle(task);
  return h ? (long)uxTaskGetStackHighWaterMark(h) * (long)sizeof(StackType_t) : -1;
}

static bool timeIsSet() { return time(nullptr) > 1700000000; }  // after Nov 2023

static std::string statusJson() {
  std::string wifi = WiFi.status() == WL_CONNECTED ? "connected" : (wifiStarted ? "connecting" : "off");
  std::string s = "{\"evt\":\"status\",\"fw\":\"" FW_VERSION "\"";
  s += ",\"uptime_s\":" + std::to_string(millis() / 1000);
  s += ",\"wifi\":\"" + wifi + "\"";
  if (WiFi.status() == WL_CONNECTED) {
    s += ",\"rssi\":" + std::to_string(WiFi.RSSI());
    s += ",\"ip\":\"" + std::string(WiFi.localIP().toString().c_str()) + "\"";
  } else if (wifiStarted && wifiDownSinceMs) {
    s += ",\"wifi_down_s\":" + std::to_string((millis() - wifiDownSinceMs) / 1000) +
         ",\"wifi_reason\":" + std::to_string(wifiReason);
  }
  s += ",\"time_ok\":" + std::string(timeIsSet() ? "true" : "false");
  s += ",\"imap\":\"" + std::string(mail::stateName()) + "\"";
  std::string user = store::getSetting("imap_user");
  if (!user.empty()) s += ",\"user\":\"" + mime::jsonEscape(mime::maskEmail(user)) + "\"";
  s += ",\"last_uid\":" + std::to_string(mail::lastUid());
  s += mail::accountsStatus();
  s += ",\"missing\":\"" + store::missingSettings() + "\"";
  s += mail::aiStatusFields();
  s += budget::statusFields();
  s += relay::statusFields();
  s += briefing::statusFields();
  s += school::statusFields();
  s += news::statusFields();
  s += home::statusFields();
  s += guard::statusFields();
  s += echo::statusFields();
  s += ",\"heap\":" + std::to_string(ESP.getFreeHeap());
  s += health::statusFields();
  s += ",\"profile_bytes\":" + std::to_string(profile::size());
  s += ",\"vault\":\"" + std::string(vault::state()) + "\"";
  s += ota::statusFields();
  s += crash::statusFields();
  s += ",\"reset\":\"" + std::string(resetReason()) + "\",\"boots\":" + std::to_string(bootNo);
  s += ",\"stack_free\":{\"loop\":" + std::to_string(stackFree("loopTask")) +
       ",\"relay\":" + std::to_string(stackFree("relay")) + "}";
  return s + "}";
}

static void beginWifi() {
  WiFi.begin(store::getSetting("wifi_ssid").c_str(), store::getSetting("wifi_pass").c_str());
  wifiBegunMs = millis();
}

static bool ensureWifi() {
  if (WiFi.status() == WL_CONNECTED) {
    wifiDownSinceMs = 0;
    return true;
  }
  if (!wifiDownSinceMs) wifiDownSinceMs = millis() | 1;
  if (!wifiStarted) {
    static bool hooked = false;
    if (!hooked) {
      WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) { wifiReason = info.wifi_sta_disconnected.reason; },
                   ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
      hooked = true;
    }
    WiFi.persistent(false);  // the Wi-Fi password stays only in the (sealed) settings, not in the Wi-Fi driver's own storage
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    beginWifi();
    wifiStarted = true;
    console::log("connecting to Wi-Fi");
  } else if (millis() - wifiBegunMs >= WIFI_RESTART_EVERY_MS) {
    // Still not joined: don't trust the driver to keep trying, start the connection afresh.
    console::log("Wi-Fi still not joined (reason " + std::to_string(wifiReason) + "); starting the connection again");
    WiFi.disconnect();
    delay(200);
    beginWifi();
  }
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000 && !console::reconnectRequested) {
    console::poll();
    delay(50);
  }
  if (WiFi.status() == WL_CONNECTED) {
    wifiDownSinceMs = 0;
    console::emit("{\"evt\":\"wifi\",\"state\":\"connected\",\"ip\":\"" +
                  std::string(WiFi.localIP().toString().c_str()) + "\"}");
    return true;
  }
  if (millis() - wifiDownSinceMs >= WIFI_GIVE_UP_MS)
    health::restartNow(("no Wi-Fi for 15 minutes (reason " + std::to_string(wifiReason) + ")").c_str());
  return false;
}

static bool ensureTime() {
  if (timeIsSet()) return true;
  configTzTime(GREECE_TZ, "pool.ntp.org", "time.google.com");
  uint32_t start = millis();
  while (!timeIsSet() && millis() - start < 15000 && !console::reconnectRequested) {
    console::poll();
    delay(100);
  }
  if (!timeIsSet()) console::error("time", "could not get the time from the internet (needed for TLS)");
  return timeIsSet();
}

static void scheduleRetry(bool longWait) {
  if (longWait) {
    backoffMs = 10UL * 60 * 1000;  // wrong password: don't hammer Google
  } else {
    backoffMs = backoffMs == 0 ? 5000 : std::min<uint32_t>(backoffMs * 2, 5UL * 60 * 1000);
  }
  nextAttemptMs = millis() + backoffMs;
  console::log("retrying in " + std::to_string(backoffMs / 1000) + " s");
}

static std::string crashLine;

void setup() {
  crashLine = crash::begin(resetReason());  // first: reads what the tasks were doing before the reset
  health::begin();                           // and why, if the restart was a planned one
  // The clock survives a software restart (update, crash) but the zone doesn't, and
  // ensureTime() skips configTzTime() when the clock is already set: without this, local
  // times (summaries, the daily budget, the briefing) run on UTC after every update.
  setenv("TZ", GREECE_TZ, 1);
  tzset();
  vault::begin();  // before anything reads a setting
  console::begin();
  console::setStatusProvider(statusJson);
  console::setInboxProvider(mail::emitRecent);
  profile::begin();
  mail::begin();
  relay::begin();  // waits by itself for Wi-Fi, the time and the relay settings
  home::begin();   // looks for your phone on the Wi-Fi (setting phone_mac)
  guard::begin();  // Wi-Fi watch: alerts about unknown and watched devices joining
  ota::begin();
  delay(500);
  bootNo = store::countBoot();
  std::string why = resetReason();
  console::emit("{\"evt\":\"boot\",\"fw\":\"" FW_VERSION "\",\"reset\":\"" + why + "\",\"missing\":\"" +
                store::missingSettings() + "\"}");
  if (why == "crash" || why == "watchdog" || why == "brownout") {
    // Queued now, sent once the relay link is up.
    relay::notify("r" + std::to_string(bootNo), "Board restarted",
                  {crashLine.empty() ? "Reason: " + std::string(why == "brownout" ? "the power dipped (brownout)" : why == "watchdog" ? "it stopped responding (watchdog)" : "a crash") + "."
                                     : crashLine,
                   "It carried on by itself. Firmware " FW_VERSION ". If this repeats, run: python manage.py esp status"},
                  {}, {"", "", "orange", {}});
  }
}

void loop() {
  console::poll();

  if (console::reconnectRequested) {
    console::reconnectRequested = false;
    WiFi.disconnect(true);
    wifiStarted = false;
    wifiDownSinceMs = 0;
    backoffMs = 0;
    nextAttemptMs = netRetryMs = 0;
    mail::settingsChanged();  // an account may have been added or removed
  }

  std::string missing = store::missingSettings();
  if (!missing.empty()) {
    if (millis() - lastSetupNagMs > 30000 || lastSetupNagMs == 0) {
      console::emit("{\"evt\":\"need_setup\",\"missing\":\"" + missing + "\"}");
      lastSetupNagMs = millis();
    }
    delay(20);
    return;
  }

  // The main account waits out its own back-off; the other accounts have their own schedule
  // (mail.cpp), so a problem with one never holds up the others.
  int extra = mail::dueAccount();
  bool mainDue = (int32_t)(millis() - nextAttemptMs) >= 0;
  if ((int32_t)(millis() - netRetryMs) < 0 || (extra < 0 && !mainDue)) {
    delay(20);
    return;
  }

  if (!ensureWifi()) {
    if (console::reconnectRequested) return;  // interrupted on purpose (new settings): not a failure
    console::error("wifi", "could not join the Wi-Fi network");
    scheduleRetry(false);
    netRetryMs = nextAttemptMs;
    return;
  }
  if (!ensureTime()) {
    scheduleRetry(false);
    netRetryMs = nextAttemptMs;
    return;
  }

  if (extra > 0) {
    mail::runSession(extra);  // a short check; the main account comes back right after
    return;
  }

  uint32_t started = millis();
  mail::runSession(0);
  if (console::reconnectRequested) return;  // handled at the top of the next loop
  if (mail::handedOver()) {  // it was working and stepped aside for another account's check
    backoffMs = 0;
    return;
  }
  if (millis() - started > 2UL * 60 * 1000) backoffMs = 0;  // it ran fine for a while
  scheduleRetry(mail::lastLoginRejected());
}
