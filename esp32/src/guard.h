// Wi-Fi watch: a Discord alert when an unknown or watched device joins the home Wi-Fi.
//
// A phone or laptop that joins the network asks the router for an address (DHCP). It sends
// that request to everyone on the network, with its Wi-Fi hardware address and usually its
// name ("Galaxy-S24-Ultra"), so the board hears every join without asking the router.
//
//   - Known devices: your phone (phone_mac), and during the first 24 hours every device that
//     answers a sweep of the network (every 2 hours), that is, the ones that stay connected.
//     Then it posts the list on Discord. A device that joins is never learned silently, so a
//     visitor during the first day is still reported.
//   - A device it doesn't know sends an alert: its name, whether it looks like a Samsung
//     Galaxy, and two buttons: "Watch this device" and "It's known". It alerts again each time
//     it joins (at most every 30 minutes) until you choose.
//   - A watched device alerts every time it arrives (and, if the PC is on, its call server
//     phones you: relay::call), and once more when it has left (no sign
//     of it for 20 minutes). Watched addresses also come from the setting "watch" (.env
//     WATCH_WIFI_MACS), for an address read from the router's device list.
//
// Nothing is said on the Echo: whoever just arrived would hear it.
//
// Limits: a device that joined while the board was off is found by the next sweep only if it
// is watched; a phone set to change its address on every join (not the default on Android)
// shows up as a new unknown device each time, still with its name.
#pragma once
#include <stdint.h>
#include <stddef.h>

#include <string>
#include <vector>

namespace guard {

// One DHCP request from a device on the network.
struct Join {
  uint8_t mac[6] = {0};
  int type = 0;               // 1 DISCOVER, 3 REQUEST, 8 INFORM...
  std::string name;           // option 12 (host name), cleaned
  std::string vendor;         // option 60 (vendor class), e.g. "android-dhcp-14"
  uint32_t wantIp = 0;        // option 50 (requested address), network byte order; 0 = none
};
// A client-to-server DHCP packet (UDP payload) into a Join. False if it isn't one.
bool parseDhcp(const uint8_t* p, size_t n, Join& out);

std::string macText(const uint8_t mac[6]);   // "aa:bb:cc:dd:ee:ff"
std::string macKey(const uint8_t mac[6]);    // "aabbccddeeff" (button ids)
bool macFromKey(const std::string& key, uint8_t mac[6]);
bool privateMac(const uint8_t mac[6]);       // a randomized ("private") Wi-Fi address
bool looksSamsung(const std::string& name, const std::string& vendor);
// "Samsung Galaxy phone (by its name)", "Android device", "Windows PC", ... ("" if nothing to go on).
std::string kindOf(const std::string& name, const std::string& vendor);

// A bounded list of hardware addresses, oldest first (the oldest goes when it's full).
class MacList {
 public:
  explicit MacList(size_t cap) : cap_(cap) {}
  bool has(const uint8_t mac[6]) const;
  bool add(const uint8_t mac[6]);     // true if it wasn't there
  bool remove(const uint8_t mac[6]);  // true if it was there
  size_t size() const { return bytes_.size() / 6; }
  std::string bytes() const { return bytes_; }
  void load(const std::string& b);
  // Comma/space-separated addresses ("aa:bb:..., aa-bb-..."); bad ones are skipped.
  void loadText(const std::string& s);

 private:
  size_t cap_;
  std::string bytes_;
};

// What to do with a join. seenAt: the last sign of this device (0: none), alertedAt: the
// last alert about it (0: none), both in seconds.
enum Action { IGNORE, ALERT_UNKNOWN, ALERT_WATCHED };
const long long REALERT_S = 30 * 60;
const long long GONE_AFTER_S = 20 * 60;
Action decide(bool known, bool watched, long long now, long long seenAt, long long alertedAt);

#ifdef ARDUINO
void begin();  // from setup(); waits by itself for Wi-Fi and the time
// A Discord press on one of its buttons: "wifi:<w|k|u>:<mac12>:<message id>".
void press(const std::string& id);
// Extra STATUS fields: ,"guard":{"state":"learning|on|off","known":N,"watched":N,"here":N,"heard":N,"learn_h":N}
std::string statusFields();
#endif

}  // namespace guard
