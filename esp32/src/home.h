// Are you home? The board looks for your phone on the home Wi-Fi (setting phone_mac,
// the iPhone's fixed private Wi-Fi address for this network).
//
// Every minute it asks the phone's last known address for its hardware address (ARP), sent
// straight to the phone's hardware address (a sleeping iPhone ignores broadcast ARP), and knocks on the iPhone's sync port (62078), which a locked iPhone answers too. If
// the phone isn't at that address it sweeps the network (254 addresses, ~30 s), at most
// every 10 minutes. You count as away after 20 minutes without a sign of the phone: an
// iPhone that sleeps drops off Wi-Fi for a while now and then.
#pragma once
#include <stdint.h>

#include <string>
#include <utility>
#include <vector>

namespace home {

// "02:1a:2b:3c:4d:5e" (or with dashes, any case) into 6 bytes.
bool parseMac(const std::string& s, uint8_t mac[6]);

// The decision itself (tested on the PC): seenAt = the last sign of the phone (0: never).
enum State { UNKNOWN, HOME, AWAY };
State stateOf(long long now, long long seenAt, long long startedAt, long long awayAfter);

#ifdef ARDUINO
// Start the background check (once, from setup()). Does nothing until phone_mac is set.
void begin();
// Home, or the check isn't set up (then everything works as if you were home).
bool atHome();
// Set up (phone_mac given)?
bool enabled();
// Look for the phone at the next check (within a minute), with a full sweep if it isn't where it
// was last seen. Before the wake-up alarm.
void lookNow();
// HOME DEBUG [ip] over USB: the board's ARP table, before and after asking `ip`.
std::string debug(const std::string& ipText);
// Shared with the Wi-Fi watch (guard.h). Addresses in network byte order.
void arpAsk(uint32_t ip);                              // ARP to everyone
void arpAskDirect(uint32_t ip, const uint8_t mac[6]);  // ARP sent only to that device
uint32_t inTable(const uint8_t mac[6]);                // its address in the ARP table (0: not there)
void tableEntries(std::vector<std::pair<uint32_t, std::string>>& out);  // (address, 6-byte hardware address)
// Extra STATUS fields: ,"home":{"state":"home|away|unknown|off","seen_min":N,"ip":"..."}
std::string statusFields();
#endif

}  // namespace home
