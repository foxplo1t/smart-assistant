#include "budget.h"

#include <Arduino.h>
#include <Preferences.h>
#include <time.h>

#include <mutex>

#include "console.h"
#include "relay_link.h"
#include "store.h"
#include "writer.h"

namespace budget {

static const long DEFAULT_CAP = 500000;  // $0.50 in millionths
static const char* NS = "budget";

static std::mutex mu;
static writer::Meter meter;
static bool loaded = false;

static long today() {
  time_t now = time(nullptr);
  if (now < 1700000000) return 0;  // clock not set yet
  struct tm t;
  localtime_r(&now, &t);
  return (t.tm_year + 1900) * 10000L + (t.tm_mon + 1) * 100 + t.tm_mday;
}

static long cap() { return writer::parseDollars(store::getSetting("ai_cap"), DEFAULT_CAP); }

static void loadLocked() {
  if (loaded) return;
  loaded = true;
  Preferences p;
  if (!p.begin(NS, true)) return;
  meter.day = (long)p.getInt("day", 0);
  meter.spent = (long)p.getInt("spent", 0);
  p.end();
}

static void saveLocked() {
  Preferences p;
  if (!p.begin(NS, false)) return;
  p.putInt("day", (int32_t)meter.day);
  p.putInt("spent", (int32_t)meter.spent);
  p.end();
}

bool allowed() {
  std::lock_guard<std::mutex> l(mu);
  loadLocked();
  return !writer::overCap(meter, today(), cap());
}

void add(bool sonnet, long tokIn, long tokOut) {
  long micros = writer::costMicros(sonnet, tokIn, tokOut);
  if (micros <= 0) return;
  long day = today(), c = cap();
  bool crossed;
  long spent;
  {
    std::lock_guard<std::mutex> l(mu);
    loadLocked();
    bool before = writer::overCap(meter, day, c);
    writer::charge(meter, day, micros);
    saveLocked();
    crossed = !before && writer::overCap(meter, day, c);
    spent = meter.spent;
  }
  if (!crossed) return;
  console::emit("{\"evt\":\"budget\",\"state\":\"reached\",\"spent_usd\":\"" + writer::dollars(spent) +
                "\",\"cap_usd\":\"" + writer::dollars(c) + "\"}");
  relay::notify("b" + std::to_string(day), "Daily AI budget reached",
                {"Today's AI calls cost about $" + writer::dollars(spent) + ", the daily cap is $" +
                     writer::dollars(c) + ".",
                 "Until midnight, new emails are only counted: no sorting, drafts or written summary.",
                 "VIP senders still send an urgent alert."});
}

std::string statusFields() {
  std::lock_guard<std::mutex> l(mu);
  loadLocked();
  long day = today();
  long spent = day != 0 && day != meter.day ? 0 : meter.spent;
  return ",\"ai_today_usd\":\"" + writer::dollars(spent) + "\",\"ai_cap_usd\":\"" + writer::dollars(cap()) + "\"";
}

}  // namespace budget
