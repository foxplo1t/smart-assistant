#include "home.h"

#include <ctype.h>
#include <string.h>

#ifdef ARDUINO
#include <Arduino.h>
#include <WiFi.h>
#include <esp_attr.h>
#include <time.h>

#include <atomic>
#include <mutex>

#include "console.h"
#include "lwip/etharp.h"
#include "lwip/netif.h"
#include "lwip/opt.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"
#include "store.h"
#endif

namespace home {

bool parseMac(const std::string& s, uint8_t mac[6]) {
  std::string hex;
  for (char c : s) {
    if (isxdigit((unsigned char)c)) hex += (char)tolower((unsigned char)c);
    else if (c != ':' && c != '-' && c != ' ') return false;
  }
  if (hex.size() != 12) return false;
  for (int i = 0; i < 6; i++) mac[i] = (uint8_t)strtoul(hex.substr(i * 2, 2).c_str(), nullptr, 16);
  bool zero = true;
  for (int i = 0; i < 6; i++)
    if (mac[i]) zero = false;
  return !zero;
}

State stateOf(long long now, long long seenAt, long long startedAt, long long awayAfter) {
  if (seenAt > 0 && now - seenAt < awayAfter) return HOME;
  if (seenAt == 0 && now - startedAt < 5 * 60) return UNKNOWN;  // the first sweep hasn't finished yet
  return AWAY;
}

#ifdef ARDUINO

static const long long AWAY_AFTER_S = 20 * 60;
static const uint32_t CHECK_MS = 60 * 1000;
static const long long SWEEP_EVERY_S = 10 * 60;
static const long long LOST_AFTER_S = 3 * 60;  // not at its address for this long: look for it

static std::mutex mu;  // guards the fields below
static long long seenAt = 0, startedAt = 0, sweptAt = 0;
static uint32_t phoneIp = 0;  // network byte order, as in ip4_addr_t; 0 = not known
// The last sign of the phone survives a software restart (RTC memory), so a planned restart
// doesn't make you "away" until the next sweep finds a sleeping phone.
static const uint32_t RTC_MAGIC = 0x484f4d45;  // "HOME"
RTC_NOINIT_ATTR static uint32_t rtcMagic;
RTC_NOINIT_ATTR static long long rtcSeen;
RTC_NOINIT_ATTR static uint32_t rtcIp;
static std::atomic<bool> wantLook{false};  // lookNow(): sweep at the next check
static std::atomic<bool> started{false};

static bool macSetting(uint8_t mac[6]) { return parseMac(store::getSetting("phone_mac"), mac); }

bool enabled() {
  uint8_t mac[6];
  return macSetting(mac);
}

void arpAsk(uint32_t ip) {
  ip4_addr_t a;
  a.addr = ip;
  LOCK_TCPIP_CORE();
  struct netif* n = netif_default;
  if (n && netif_is_up(n)) etharp_request(n, &a);
  UNLOCK_TCPIP_CORE();
}

// The same question sent straight to the phone's hardware address instead of to everyone.
// A sleeping iPhone ignores broadcast ARP, but the router holds a frame addressed to it
// until it wakes, and it answers that one (Windows checks its neighbours this way too).
// The reply is for us, so lwIP adds it to the table.
void arpAskDirect(uint32_t ip, const uint8_t mac[6]) {
  LOCK_TCPIP_CORE();
  struct netif* n = netif_default;
  if (n && netif_is_up(n) && n->linkoutput) {
    struct pbuf* p = pbuf_alloc(PBUF_RAW, 42, PBUF_RAM);
    if (p) {
      uint8_t* f = (uint8_t*)p->payload;
      uint32_t me = netif_ip4_addr(n)->addr;
      memcpy(f, mac, 6);              // to the phone
      memcpy(f + 6, n->hwaddr, 6);    // from us
      f[12] = 0x08; f[13] = 0x06;     // ARP
      f[14] = 0; f[15] = 1;           // Ethernet
      f[16] = 0x08; f[17] = 0x00;     // IPv4
      f[18] = 6; f[19] = 4;
      f[20] = 0; f[21] = 1;           // request
      memcpy(f + 22, n->hwaddr, 6);
      memcpy(f + 28, &me, 4);
      memset(f + 32, 0, 6);
      memcpy(f + 38, &ip, 4);
      n->linkoutput(n, p);
      pbuf_free(p);
    }
  }
  UNLOCK_TCPIP_CORE();
}

// The phone's address if the ARP table holds its hardware address (0 if not).
uint32_t inTable(const uint8_t mac[6]) {
  uint32_t found = 0;
  LOCK_TCPIP_CORE();
  for (size_t i = 0; i < ARP_TABLE_SIZE; i++) {
    ip4_addr_t* ip = nullptr;
    struct netif* n = nullptr;
    struct eth_addr* eth = nullptr;
    if (etharp_get_entry(i, &ip, &n, &eth) && eth && ip && memcmp(eth->addr, mac, 6) == 0) {
      found = ip->addr;
      break;
    }
  }
  UNLOCK_TCPIP_CORE();
  return found;
}

void tableEntries(std::vector<std::pair<uint32_t, std::string>>& out) {
  LOCK_TCPIP_CORE();
  for (size_t i = 0; i < ARP_TABLE_SIZE; i++) {
    ip4_addr_t* ip = nullptr;
    struct netif* n = nullptr;
    struct eth_addr* eth = nullptr;
    if (etharp_get_entry(i, &ip, &n, &eth) && eth && ip) out.push_back({ip->addr, std::string((const char*)eth->addr, 6)});
  }
  UNLOCK_TCPIP_CORE();
}

static IPAddress toIp(uint32_t netOrder) {
  const uint8_t* b = (const uint8_t*)&netOrder;
  return IPAddress(b[0], b[1], b[2], b[3]);
}

// One look at the known address: ARP, then the iPhone's sync port (wakes a sleeping one).
static bool knock(uint32_t ip, const uint8_t mac[6]) {
  arpAskDirect(ip, mac);
  arpAsk(ip);
  delay(1500);
  if (inTable(mac) == ip) return true;
  WiFiClient c;
  c.connect(toIp(ip), 62078, 1500);  // answered or refused: either way the ARP reply comes back
  c.stop();
  delay(500);
  return inTable(mac) == ip;
}

// Ask every address of the board's /24 (home routers: 192.168.x.1-254), a few at a time: the
// ARP table is small, so look after each batch.
static uint32_t sweep(const uint8_t mac[6]) {
  IPAddress me = WiFi.localIP();
  for (int start = 1; start < 255; start += 6) {
    for (int k = start; k < start + 6 && k < 255; k++) {
      if (k == me[3]) continue;
      IPAddress a(me[0], me[1], me[2], k);
      arpAskDirect((uint32_t)a, mac);  // only the phone gets these; it answers for its own address
      arpAsk((uint32_t)a);
    }
    delay(700);
    uint32_t got = inTable(mac);
    if (got) return got;
  }
  return 0;
}

static void task(void*) {
  {
    std::lock_guard<std::mutex> l(mu);
    startedAt = time(nullptr);
    if (rtcMagic == RTC_MAGIC && rtcSeen > 1700000000) {
      seenAt = rtcSeen;
      phoneIp = rtcIp;
    }
  }
  for (;;) {
    uint8_t mac[6];
    if (!macSetting(mac) || WiFi.status() != WL_CONNECTED || time(nullptr) < 1700000000) {
      delay(CHECK_MS);
      continue;
    }
    long long now = time(nullptr);
    uint32_t ip, lastSweep;
    long long seen;
    {
      std::lock_guard<std::mutex> l(mu);
      if (startedAt < 1700000000) startedAt = now;  // the clock was set after the task began
      ip = phoneIp;
      seen = seenAt;
      lastSweep = (uint32_t)sweptAt;
    }
    bool found = false, look = wantLook.exchange(false);
    uint32_t at = inTable(mac);  // already in the table: try that address first
    if (!at) at = ip;
    if (at && knock(at, mac)) {
      found = true;
    } else if (look || ((seen == 0 || now - seen > LOST_AFTER_S) && now - (long long)lastSweep > SWEEP_EVERY_S)) {
      {
        std::lock_guard<std::mutex> l(mu);
        sweptAt = now;
      }
      at = sweep(mac);
      found = at != 0;
    }
    if (found) {
      std::lock_guard<std::mutex> l(mu);
      bool wasAway = seenAt == 0 || time(nullptr) - seenAt >= AWAY_AFTER_S;
      seenAt = time(nullptr);
      rtcSeen = seenAt;
      rtcIp = at;
      rtcMagic = RTC_MAGIC;
      if (phoneIp != at) {
        phoneIp = at;
        console::emit("{\"evt\":\"home\",\"phone_ip\":\"" + std::string(toIp(at).toString().c_str()) + "\"}");
      }
      if (wasAway) console::emit("{\"evt\":\"home\",\"state\":\"home\"}");
    }
    delay(CHECK_MS);
  }
}

// The ARP table as JSON: [{"ip":"...","mac":"..."}].
static std::string tableJson() {
  std::string s = "[";
  LOCK_TCPIP_CORE();
  for (size_t i = 0; i < ARP_TABLE_SIZE; i++) {
    ip4_addr_t* ip = nullptr;
    struct netif* n = nullptr;
    struct eth_addr* eth = nullptr;
    if (!etharp_get_entry(i, &ip, &n, &eth) || !ip || !eth) continue;
    char b[64];
    const uint8_t* a = (const uint8_t*)&ip->addr;
    snprintf(b, sizeof(b), "%s{\"ip\":\"%u.%u.%u.%u\",\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\"}", s.size() > 1 ? "," : "",
             a[0], a[1], a[2], a[3], eth->addr[0], eth->addr[1], eth->addr[2], eth->addr[3], eth->addr[4], eth->addr[5]);
    s += b;
  }
  UNLOCK_TCPIP_CORE();
  return s + "]";
}

std::string debug(const std::string& ipText) {
  IPAddress want;
  std::string s = "{\"evt\":\"home_debug\",\"before\":" + tableJson();
  bool netifOk;
  LOCK_TCPIP_CORE();
  netifOk = netif_default && netif_is_up(netif_default);
  UNLOCK_TCPIP_CORE();
  s += std::string(",\"netif\":") + (netifOk ? "true" : "false");
  if (!ipText.empty() && want.fromString(ipText.c_str())) {
    uint32_t ip = (uint32_t)want;
    arpAsk(ip);
    delay(1500);
    s += ",\"after_arp\":" + tableJson();
    uint8_t mac[6];
    if (macSetting(mac)) {
      arpAskDirect(ip, mac);
      delay(1500);
      s += ",\"after_direct\":" + tableJson();
    }
    WiFiClient c;
    bool tcp = c.connect(want, 62078, 1500);
    c.stop();
    delay(500);
    s += std::string(",\"tcp\":") + (tcp ? "true" : "false") + ",\"after_tcp\":" + tableJson();
  }
  return s + "}";
}

void lookNow() { wantLook = true; }

void begin() {
  if (started.exchange(true)) return;
  xTaskCreate(task, "home", 4096, nullptr, 1, nullptr);
}

bool atHome() {
  if (!enabled()) return true;
  std::lock_guard<std::mutex> l(mu);
  return stateOf(time(nullptr), seenAt, startedAt, AWAY_AFTER_S) == HOME;
}

std::string statusFields() {
  if (!enabled()) return ",\"home\":{\"state\":\"off\"}";
  std::lock_guard<std::mutex> l(mu);
  long long now = time(nullptr);
  State s = stateOf(now, seenAt, startedAt, AWAY_AFTER_S);
  std::string out = ",\"home\":{\"state\":\"" + std::string(s == HOME ? "home" : s == AWAY ? "away" : "unknown") + "\"";
  if (seenAt) out += ",\"seen_min\":" + std::to_string((now - seenAt) / 60);
  if (phoneIp) out += ",\"ip\":\"" + std::string(toIp(phoneIp).toString().c_str()) + "\"";
  return out + "}";
}

#endif

}  // namespace home
