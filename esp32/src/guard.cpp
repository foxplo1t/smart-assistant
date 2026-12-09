#include "guard.h"

#include <ctype.h>
#include <string.h>

#ifdef ARDUINO
#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <time.h>

#include <atomic>
#include <map>
#include <mutex>

#include "console.h"
#include "home.h"
#include "lwip/sockets.h"
#include "mime.h"
#include "relay_link.h"
#include "store.h"
#endif

namespace guard {

// ---- parsing (tested on the PC) ----------------------------------------------

static std::string clean(const uint8_t* v, size_t n) {
  std::string s;
  for (size_t i = 0; i < n && s.size() < 40; i++) {
    if (v[i] == 0) break;
    if (v[i] >= 0x20 && v[i] < 0x7f) s += (char)v[i];
  }
  while (!s.empty() && s.back() == ' ') s.pop_back();
  while (!s.empty() && s.front() == ' ') s.erase(0, 1);
  return s;
}

bool parseDhcp(const uint8_t* p, size_t n, Join& out) {
  // BOOTREQUEST, Ethernet, 6-byte addresses, then the DHCP magic cookie at 236.
  if (!p || n < 240 || p[0] != 1 || p[1] != 1 || p[2] != 6) return false;
  if (p[236] != 99 || p[237] != 130 || p[238] != 83 || p[239] != 99) return false;
  Join j;
  memcpy(j.mac, p + 28, 6);
  bool zero = true;
  for (int i = 0; i < 6; i++)
    if (j.mac[i]) zero = false;
  if (zero || (j.mac[0] & 1)) return false;  // no address, or a group address
  size_t i = 240;
  while (i < n) {
    uint8_t code = p[i++];
    if (code == 0) continue;     // padding
    if (code == 255) break;      // end
    if (i >= n) return false;
    size_t len = p[i++];
    if (i + len > n) return false;
    const uint8_t* v = p + i;
    if (code == 53 && len == 1) j.type = v[0];
    else if (code == 12) j.name = clean(v, len);
    else if (code == 60) j.vendor = clean(v, len);
    else if (code == 50 && len == 4) memcpy(&j.wantIp, v, 4);
    i += len;
  }
  if (j.type == 0) return false;  // BOOTP, not DHCP
  out = j;
  return true;
}

std::string macText(const uint8_t m[6]) {
  char b[18];
  snprintf(b, sizeof(b), "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
  return b;
}

std::string macKey(const uint8_t m[6]) {
  char b[13];
  snprintf(b, sizeof(b), "%02x%02x%02x%02x%02x%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
  return b;
}

// 12 hex digits, separators already removed.
static bool fromHex12(const std::string& hex, uint8_t mac[6]) {
  if (hex.size() != 12) return false;
  for (char c : hex)
    if (!isxdigit((unsigned char)c)) return false;
  bool zero = true;
  for (int i = 0; i < 6; i++) {
    mac[i] = (uint8_t)strtoul(hex.substr(i * 2, 2).c_str(), nullptr, 16);
    if (mac[i]) zero = false;
  }
  return !zero;
}

bool macFromKey(const std::string& key, uint8_t mac[6]) { return fromHex12(key, mac); }

bool privateMac(const uint8_t m[6]) { return (m[0] & 2) != 0; }

static std::string lower(const std::string& s) {
  std::string o = s;
  for (char& c : o) c = (char)tolower((unsigned char)c);
  return o;
}

bool looksSamsung(const std::string& name, const std::string& vendor) {
  std::string n = lower(name), v = lower(vendor);
  return n.compare(0, 6, "galaxy") == 0 || n.compare(0, 3, "sm-") == 0 || n.find("samsung") != std::string::npos ||
         v.find("samsung") != std::string::npos;
}

std::string kindOf(const std::string& name, const std::string& vendor) {
  std::string n = lower(name), v = lower(vendor);
  if (looksSamsung(name, vendor)) return "a Samsung Galaxy (by its name)";
  if (n.find("iphone") != std::string::npos) return "an iPhone (by its name)";
  if (n.find("ipad") != std::string::npos) return "an iPad (by its name)";
  if (n.find("macbook") != std::string::npos || n.find("imac") != std::string::npos) return "a Mac (by its name)";
  if (v.compare(0, 12, "android-dhcp") == 0) return "an Android phone or tablet";
  if (v.compare(0, 4, "msft") == 0) return "a Windows PC";
  if (v.compare(0, 6, "dhcpcd") == 0 || v.compare(0, 5, "udhcp") == 0) return "a Linux device";
  return "";
}

// ---- address lists -------------------------------------------------------------

bool MacList::has(const uint8_t m[6]) const {
  for (size_t i = 0; i + 6 <= bytes_.size(); i += 6)
    if (memcmp(bytes_.data() + i, m, 6) == 0) return true;
  return false;
}

bool MacList::add(const uint8_t m[6]) {
  if (has(m) || cap_ == 0) return false;
  if (size() >= cap_) bytes_.erase(0, 6);
  bytes_.append((const char*)m, 6);
  return true;
}

bool MacList::remove(const uint8_t m[6]) {
  for (size_t i = 0; i + 6 <= bytes_.size(); i += 6)
    if (memcmp(bytes_.data() + i, m, 6) == 0) {
      bytes_.erase(i, 6);
      return true;
    }
  return false;
}

void MacList::load(const std::string& b) {
  bytes_.clear();
  for (size_t i = 0; i + 6 <= b.size(); i += 6) add((const uint8_t*)b.data() + i);
}

void MacList::loadText(const std::string& s) {
  bytes_.clear();
  std::string hex;
  auto flush = [&]() {
    uint8_t m[6];
    if (fromHex12(hex, m)) add(m);
    hex.clear();
  };
  for (char c : s) {
    if (c == ',' || c == ';' || c == ' ' || c == '\n' || c == '\r' || c == '\t') flush();
    else if (c != ':' && c != '-') hex += (char)tolower((unsigned char)c);
  }
  flush();
}

// ---- the decision ---------------------------------------------------------------

Action decide(bool known, bool watched, long long now, long long seenAt, long long alertedAt) {
  bool recentAlert = alertedAt > 0 && now - alertedAt < REALERT_S;
  if (watched) {
    bool stillHere = seenAt > 0 && now - seenAt < GONE_AFTER_S && alertedAt > 0;
    return stillHere || recentAlert ? IGNORE : ALERT_WATCHED;
  }
  if (known || recentAlert) return IGNORE;
  return ALERT_UNKNOWN;
}

#ifdef ARDUINO

static const char* NS = "guard";
static const long long LEARN_S = 24 * 3600;
static const long long CENSUS_EVERY_S = 2 * 3600;  // first day: sweep the network for the usual devices
static const long long SWEEP_EVERY_S = 10 * 60;     // watched devices that aren't here
static const size_t SEEN_MAX = 40;

struct Seen {
  std::string name, vendor;
  uint32_t ip = 0;
  long long seenAt = 0, alertedAt = 0;
  bool here = false;  // a watched device's arrival was announced and its leaving isn't yet
};

static std::mutex mu;  // guards everything below
static MacList known(64), watched(8), watchSetting(8);
static long long learnUntil = 0;
static bool reported = false;
static std::map<std::string, Seen> seen;  // key: the 6-byte address
static uint32_t heard = 0;
static bool running = false;
static std::atomic<bool> started{false};

static bool isWatchedLocked(const uint8_t m[6]) { return watched.has(m) || watchSetting.has(m); }

static void loadState() {
  Preferences p;
  if (!p.begin(NS, true)) return;
  learnUntil = p.getLong64("learn_until", 0);
  reported = p.getBool("reported", false);
  size_t n = p.getBytesLength("known");
  std::string b(n, '\0');
  if (n) p.getBytes("known", &b[0], n);
  known.load(b);
  n = p.getBytesLength("watched");
  b.assign(n, '\0');
  if (n) p.getBytes("watched", &b[0], n);
  watched.load(b);
  p.end();
}

static void saveLocked() {
  Preferences p;
  if (!p.begin(NS, false)) return;
  p.putLong64("learn_until", learnUntil);
  p.putBool("reported", reported);
  std::string k = known.bytes(), w = watched.bytes();
  p.putBytes("known", k.data(), k.size());
  p.putBytes("watched", w.data(), w.size());
  p.end();
}

static std::string ipText(uint32_t ip) {
  const uint8_t* b = (const uint8_t*)&ip;
  char s[16];
  snprintf(s, sizeof(s), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
  return s;
}

static std::string hhmm(long long t) {
  time_t tt = (time_t)t;
  struct tm lt;
  localtime_r(&tt, &lt);
  char b[8];
  strftime(b, sizeof(b), "%H:%M", &lt);
  return b;
}

static void trimSeenLocked() {
  while (seen.size() > SEEN_MAX) {
    auto oldest = seen.end();
    for (auto it = seen.begin(); it != seen.end(); ++it) {
      if (isWatchedLocked((const uint8_t*)it->first.data())) continue;
      if (oldest == seen.end() || it->second.seenAt < oldest->second.seenAt) oldest = it;
    }
    if (oldest == seen.end()) return;
    seen.erase(oldest);
  }
}

static std::vector<std::string> describeLines(const uint8_t m[6], const Seen& s) {
  std::vector<std::string> lines;
  lines.push_back("Name: " + (s.name.empty() ? std::string("(it didn't give one)") : s.name));
  std::string kind = kindOf(s.name, s.vendor);
  if (!kind.empty()) lines.push_back("Looks like " + kind + ".");
  lines.push_back("Wi-Fi address: " + macText(m) +
                  (privateMac(m) ? " (a private address the phone uses only on your network)" : ""));
  if (s.ip) lines.push_back("Network address: " + ipText(s.ip));
  return lines;
}

static void alert(const uint8_t m[6], const Seen& s, bool isWatched) {
  std::string key = macKey(m);
  std::string id = "wf" + key + "-" + std::to_string((long long)time(nullptr) / 60);
  std::vector<std::string> lines = describeLines(m, s);
  lines.push_back("Joined at " + hhmm(s.seenAt) + ".");
  std::vector<relayproto::Button> buttons;
  relayproto::Extra extra;
  if (isWatched) {
    lines.push_back("If the PC is on, it phones you too. You'll get another message when it has left.");
    buttons.push_back({"wifi:u:" + key + ":" + id, "Stop watching", "secondary"});
    extra.color = "red";
  } else {
    lines.push_back("The board hasn't seen this device on your Wi-Fi before. Watch it to be told every time it comes back, and when it leaves.");
    buttons.push_back({"wifi:w:" + key + ":" + id, "Watch this device", "danger"});
    buttons.push_back({"wifi:k:" + key + ":" + id, "It's known", "secondary"});
    extra.color = "orange";
  }
  relay::notify(id, isWatched ? "Watched device is on your Wi-Fi" : "Unknown device joined your Wi-Fi", lines, buttons,
                extra);
  if (isWatched)  // and a phone call from the PC, if it's on: this one can't wait for you to look at Discord
    relay::call("cl" + key + "-" + std::to_string((long long)time(nullptr) / 60),
                "This is your home board. A watched phone has just joined your Wi-Fi, at " + hhmm(s.seenAt) +
                    ". Check Discord for details.");
}

// A sign of a device: a DHCP request (fromDhcp) or a sweep that found a watched one.
static void onSign(const Join& j, bool fromDhcp) {
  std::string key((const char*)j.mac, 6);
  long long now = time(nullptr);
  Action a;
  Seen copy;
  {
    std::lock_guard<std::mutex> l(mu);
    if (fromDhcp) heard++;
    Seen& s = seen[key];
    if (!j.name.empty()) s.name = j.name;
    if (!j.vendor.empty()) s.vendor = j.vendor;
    if (j.wantIp) s.ip = j.wantIp;
    bool w = isWatchedLocked(j.mac);
    a = decide(known.has(j.mac), w, now, s.here ? s.seenAt : 0, s.alertedAt);
    s.seenAt = now;
    if (a == ALERT_UNKNOWN || a == ALERT_WATCHED) s.alertedAt = now;
    if (a == ALERT_WATCHED) s.here = true;
    copy = s;
    trimSeenLocked();
  }
  static const char* names[] = {"ignore", "unknown", "watched"};
  console::emit("{\"evt\":\"guard\",\"mac\":\"" + macText(j.mac) + "\",\"name\":\"" + mime::jsonEscape(j.name) +
                "\",\"vendor\":\"" + mime::jsonEscape(j.vendor) + "\",\"did\":\"" + names[a] + "\"}");
  if (a == ALERT_UNKNOWN || a == ALERT_WATCHED) alert(j.mac, copy, a == ALERT_WATCHED);
}

// Ask every address of the /24. want: only that device is asked (directed ARP), else everyone.
// Returns the address where `want` answered (0 if it didn't), and adds every device that
// answered a broadcast to `found`.
static uint32_t sweep(const uint8_t* want, std::vector<std::string>* found) {
  IPAddress me = WiFi.localIP();
  for (int start = 1; start < 255; start += 6) {
    if (WiFi.status() != WL_CONNECTED) return 0;
    for (int k = start; k < start + 6 && k < 255; k++) {
      if (k == me[3]) continue;
      uint32_t a = (uint32_t)IPAddress(me[0], me[1], me[2], k);
      if (want) home::arpAskDirect(a, want);
      else home::arpAsk(a);
    }
    delay(700);
    if (want) {
      uint32_t got = home::inTable(want);
      if (got) return got;
    }
    if (found) {
      std::vector<std::pair<uint32_t, std::string>> t;
      home::tableEntries(t);
      for (auto& e : t) found->push_back(e.second);
    }
  }
  return 0;
}

static void census() {
  std::vector<std::string> found;
  sweep(nullptr, &found);
  std::lock_guard<std::mutex> l(mu);
  bool changed = false;
  for (auto& m : found) {
    if (m.size() != 6 || isWatchedLocked((const uint8_t*)m.data())) continue;
    auto it = seen.find(m);
    if (it != seen.end() && it->second.alertedAt) continue;  // alerted about: the user decides, not the sweep
    changed |= known.add((const uint8_t*)m.data());
  }
  if (changed) saveLocked();
  console::emit("{\"evt\":\"guard\",\"census\":" + std::to_string(found.size()) + ",\"known\":" +
                std::to_string(known.size()) + "}");
}

static void reportLearned() {
  std::vector<std::string> lines;
  size_t count;
  {
    std::lock_guard<std::mutex> l(mu);
    count = known.size();
    lines.push_back("In its first 24 hours the board found " + std::to_string(count) +
                    " device(s) that stay on your Wi-Fi, and counts them as known. Any other device that joins sends "
                    "an alert here, with buttons to watch it or mark it as known.");
    size_t listed = 0, unnamed = 0;
    std::string b = known.bytes();
    for (size_t i = 0; i + 6 <= b.size(); i += 6) {
      auto it = seen.find(b.substr(i, 6));
      if (it == seen.end() || it->second.name.empty()) {
        unnamed++;
        continue;
      }
      if (listed++ < 12) {
        std::string kind = kindOf(it->second.name, it->second.vendor);
        lines.push_back("- " + it->second.name + (kind.empty() ? "" : ", " + kind));
      }
    }
    if (listed > 12) lines.push_back("- and " + std::to_string(listed - 12) + " more with a name");
    if (unnamed) lines.push_back("- " + std::to_string(unnamed) + " without a name (found by a network sweep)");
    lines.push_back("Nothing about this is said on the Echo.");
    reported = true;
    saveLocked();
  }
  relay::notify("wfon", "Wi-Fi watch is on", lines, {}, {"", "", "blue", {}});
}

// Every minute: learning, watched devices still here or gone, sweeps for watched ones.
static void tick(long long& lastCensus, long long& lastSweep) {
  long long now = time(nullptr);
  bool learning, doReport = false;
  {
    std::lock_guard<std::mutex> l(mu);
    watchSetting.loadText(store::getSetting("watch"));
    MacList mine(1);
    mine.loadText(store::getSetting("phone_mac"));  // your own phone is known
    std::string b = mine.bytes();
    if (b.size() == 6 && !isWatchedLocked((const uint8_t*)b.data()) && known.add((const uint8_t*)b.data())) saveLocked();
    if (learnUntil == 0) {
      learnUntil = now + LEARN_S;
      saveLocked();
    }
    learning = now < learnUntil;
    if (!learning && !reported) doReport = true;
  }
  if (learning && now - lastCensus >= CENSUS_EVERY_S) {
    lastCensus = now;
    census();
  }
  if (doReport) reportLearned();

  // The watched devices: still here? gone? (sweep for the absent ones every 10 minutes)
  std::vector<std::string> list;
  {
    std::lock_guard<std::mutex> l(mu);
    std::string b = watched.bytes() + watchSetting.bytes();
    for (size_t i = 0; i + 6 <= b.size(); i += 6) list.push_back(b.substr(i, 6));
  }
  bool sweepNow = now - lastSweep >= SWEEP_EVERY_S;
  if (sweepNow) lastSweep = now;
  for (auto& key : list) {
    const uint8_t* m = (const uint8_t*)key.data();
    uint32_t ip = 0;
    bool here = false;
    {
      std::lock_guard<std::mutex> l(mu);
      auto it = seen.find(key);
      if (it != seen.end()) {
        ip = it->second.ip;
        here = it->second.here;
      }
    }
    uint32_t at = home::inTable(m);
    if (!at && ip) {
      home::arpAskDirect(ip, m);
      delay(1500);
      at = home::inTable(m);
    }
    if (!at && !here && sweepNow) at = sweep(m, nullptr);
    if (at) {
      Join j;
      memcpy(j.mac, m, 6);
      j.wantIp = at;
      onSign(j, false);  // arrival (alert) or just "still here"
      continue;
    }
    // Not found: gone once there has been no sign for GONE_AFTER_S.
    Seen copy;
    bool left = false;
    {
      std::lock_guard<std::mutex> l(mu);
      auto it = seen.find(key);
      if (it != seen.end() && it->second.here && now - it->second.seenAt >= GONE_AFTER_S) {
        it->second.here = false;
        copy = it->second;
        left = true;
      }
    }
    if (left) {
      std::vector<std::string> lines = describeLines(m, copy);
      lines.push_back("No sign of it since " + hhmm(copy.seenAt) + ".");
      relay::notify("wl" + macKey(m) + "-" + std::to_string(now / 60), "Watched device has left your Wi-Fi", lines, {},
                    {"", "", "green", {}});
    }
  }
}

static int openSocket() {
  int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s < 0) return -1;
  int yes = 1;
  setsockopt(s, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
  struct timeval tv = {1, 0};
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  struct sockaddr_in a;
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_port = htons(67);  // DHCP server port: where joining devices send their request
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(s, (struct sockaddr*)&a, sizeof(a)) < 0) {
    close(s);
    return -1;
  }
  return s;
}

static void task(void*) {
  static uint8_t buf[1024];
  int sock = -1;
  long long lastCensus = 0, lastSweep = 0;
  uint32_t lastTick = 0;
  uint8_t own[6] = {0};
  for (;;) {
    if (WiFi.status() != WL_CONNECTED || time(nullptr) < 1700000000) {
      if (sock >= 0) {
        close(sock);
        sock = -1;
      }
      delay(5000);
      continue;
    }
    if (sock < 0) {
      sock = openSocket();
      if (sock < 0) {
        console::log("Wi-Fi watch: can't listen for DHCP; retrying in a minute");
        delay(60000);
        continue;
      }
      WiFi.macAddress(own);
      std::lock_guard<std::mutex> l(mu);
      running = true;
    }
    int n = recv(sock, buf, sizeof(buf), 0);
    if (n > 0) {
      Join j;
      if (parseDhcp(buf, (size_t)n, j) && memcmp(j.mac, own, 6) != 0 && (j.type == 1 || j.type == 3)) onSign(j, true);
    }
    if (lastTick == 0 || millis() - lastTick >= 60000) {
      lastTick = millis();
      tick(lastCensus, lastSweep);
    }
  }
}

void begin() {
  if (started.exchange(true)) return;
  {
    std::lock_guard<std::mutex> l(mu);
    loadState();
  }
  xTaskCreate(task, "guard", 6144, nullptr, 1, nullptr);
}

void press(const std::string& id) {
  // wifi:<w|k|u>:<mac12>:<message id>
  if (id.size() < 21 || id.compare(0, 5, "wifi:") != 0 || id[6] != ':' || id[19] != ':') return;
  char action = id[5];
  uint8_t m[6];
  if (!macFromKey(id.substr(7, 12), m)) return;
  std::string msg = id.substr(20), key = macKey(m);
  Seen s;
  bool inSetting;
  {
    std::lock_guard<std::mutex> l(mu);
    auto it = seen.find(std::string((const char*)m, 6));
    if (it != seen.end()) s = it->second;
    inSetting = watchSetting.has(m);
    if (action == 'w') {
      watched.add(m);
      known.remove(m);
      if (it != seen.end()) it->second.here = true;  // it just joined: tell when it leaves
    } else if (action == 'k' || action == 'u') {
      watched.remove(m);
      known.add(m);
      if (it != seen.end()) it->second.here = false;
    } else {
      return;
    }
    saveLocked();
  }
  std::vector<std::string> lines = describeLines(m, s);
  if (action == 'w') {
    lines.push_back("Watching it: you'll get an alert every time it joins your Wi-Fi, and when it leaves.");
    relay::edit(msg, "Watching this device", lines, "red", false, {{"wifi:u:" + key + ":" + msg, "Stop watching", "secondary"}});
  } else {
    if (inSetting)
      lines.push_back("It's also in WATCH_WIFI_MACS in .env, so it's still watched. Remove it there and run: python manage.py esp provision");
    else
      lines.push_back(action == 'k' ? "Marked as known: no more alerts about it." : "Not watched any more: no more alerts about it.");
    relay::edit(msg, action == 'k' ? "Known device" : "Not watching", lines, "grey", false,
                {{"wifi:w:" + key + ":" + msg, "Watch it after all", "secondary"}});
  }
}

std::string statusFields() {
  std::lock_guard<std::mutex> l(mu);
  long long now = time(nullptr);
  bool learning = learnUntil == 0 || now < learnUntil;
  int here = 0;
  for (auto& e : seen)
    if (e.second.here) here++;
  std::string s = ",\"guard\":{\"state\":\"" + std::string(!running ? "starting" : learning ? "learning" : "on") +
                  "\",\"known\":" + std::to_string(known.size()) +
                  ",\"watched\":" + std::to_string(watched.size() + watchSetting.size()) +
                  ",\"here\":" + std::to_string(here) + ",\"heard\":" + std::to_string(heard);
  if (learning && learnUntil) s += ",\"learn_h\":" + std::to_string((learnUntil - now + 3599) / 3600);
  return s + "}";
}

#endif

}  // namespace guard
