#include "crash.h"

#include <Arduino.h>
#include <esp_attr.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_core_dump.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mime.h"

namespace crash {

static const uint32_t MAGIC = 0x6372736bu;  // "crsk"
static const size_t NOTE = 72;

// Survive a crash reboot; garbage after power-on (hence the magic word).
RTC_NOINIT_ATTR static uint32_t magic;
RTC_NOINIT_ATTR static char mainNote[NOTE];
RTC_NOINIT_ATTR static char relayNote[NOTE];

static std::string last, task, pc, ra, reason;
static bool sameFw = false;  // the dump comes from the firmware that is running now

static void put(char* dst, const std::string& s) {
  size_t n = std::min(s.size(), NOTE - 1);
  memcpy(dst, s.data(), n);
  dst[n] = '\0';
}

void doing(const std::string& what) {
  const char* name = pcTaskGetName(nullptr);
  put(name && strcmp(name, "relay") == 0 ? relayNote : mainNote, what);
}

static std::string saved(const char* buf) {
  size_t n = strnlen(buf, NOTE);
  std::string s(buf, n);
  for (char c : s)
    if ((unsigned char)c < 0x20) return "";  // not a note we wrote
  return s;
}

static std::string hex(uint32_t v) {
  char b[12];
  snprintf(b, sizeof(b), "0x%08lx", (unsigned long)v);
  return b;
}

std::string begin(const std::string& resetReason) {
  bool crashed = resetReason == "crash" || resetReason == "watchdog";
  std::string mainWas = magic == MAGIC ? saved(mainNote) : "", relayWas = magic == MAGIC ? saved(relayNote) : "";
  magic = MAGIC;
  mainNote[0] = relayNote[0] = '\0';

  esp_core_dump_summary_t* s = (esp_core_dump_summary_t*)calloc(1, sizeof(esp_core_dump_summary_t));
  bool dump = s && esp_core_dump_image_check() == ESP_OK && esp_core_dump_get_summary(s) == ESP_OK;
  // A dump only belongs to this reset if this boot followed a crash; an older one
  // (say, from before an update) is erased without being reported.
  if (dump && crashed) {
    char mine[sizeof(s->app_elf_sha256)] = "";
    esp_app_get_elf_sha256(mine, sizeof(mine));
    sameFw = mine[0] && strncmp(mine, (const char*)s->app_elf_sha256, sizeof(mine)) == 0;
    task = std::string(s->exc_task, strnlen(s->exc_task, sizeof(s->exc_task)));
    pc = hex(s->exc_pc);
    ra = hex(s->ex_info.ra);
    char why[96] = "";
    if (esp_core_dump_get_panic_reason(why, sizeof(why)) == ESP_OK) reason = mime::truncateUtf8(why, 90);
  }
  free(s);
  if (dump) esp_core_dump_image_erase();  // report each crash once
  if (!crashed) return "";

  std::string line = resetReason == "watchdog" ? "It stopped responding (watchdog)" : "It crashed";
  if (!task.empty()) line += " in the " + task + " task";
  if (!reason.empty()) line += " (" + reason + ")";
  std::string what = task == "relay" ? relayWas : mainWas;
  if (what.empty()) what = !mainWas.empty() ? mainWas : relayWas;
  if (!what.empty()) line += " while " + what;
  last = line + ".";
  return last;
}

std::string statusFields() {
  if (last.empty()) return "";
  return ",\"crash\":{\"note\":\"" + mime::jsonEscape(last) + "\",\"task\":\"" + mime::jsonEscape(task) +
         "\",\"pc\":\"" + pc + "\",\"ra\":\"" + ra + "\",\"reason\":\"" + mime::jsonEscape(reason) +
         "\",\"same_fw\":" + (sameFw ? "true" : "false") + "}";
}

}  // namespace crash
