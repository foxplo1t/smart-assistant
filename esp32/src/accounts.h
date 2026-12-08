// More than one Gmail account.
//
// The first account (GMAIL_ADDRESS) is the main one: the board keeps an IMAP IDLE connection to
// it, so its mail arrives within seconds. Up to two more (GMAIL_ADDRESS_2, GMAIL_ADDRESS_3) are
// checked every few minutes over the same single connection: the main session logs out, each
// extra account due for a check gets a short session (new mail, then its waiting jobs), and the
// main session comes back and catches up. One TLS connection at a time keeps the RAM use what it
// was with one account (see docs/design-decisions.md, D3a).
//
// An email is known everywhere else (Discord buttons, reply drafts, the PC) by one number, its
// "ref": the IMAP UID for the main account, and account * 1,000,000,000 + UID for the others.
// So the main account's numbers, and every button already on Discord, stay as they were.
#pragma once
#include <stdint.h>

#include <vector>

namespace accounts {

const int MAX = 3;                    // the main account and two more
const uint32_t STEP = 1000000000UL;   // ref = account * STEP + uid

// 0 if the UID is too large to tell apart (never seen on Gmail in practice).
uint32_t ref(int account, uint32_t uid);
// The account of a ref: 0..MAX-1, or -1 if it can't be one.
int of(uint32_t ref);
uint32_t uidOf(uint32_t ref);

// Board settings holding the address and the app password: imap_user, imap_user2, imap_user3.
const char* userKey(int account);
const char* passKey(int account);

// One extra account, for the scheduling decision.
struct Slot {
  bool configured = false;  // address and app password set
  bool jobs = false;        // a Discord button is waiting on it (a draft, Send, Don't reply)
  uint32_t nextAt = 0;      // millis() when its next check is due
};
// Which extra account (1..) to check now: one with waiting jobs first, then the most overdue.
// -1: none is due. slots[0] (the main account) is ignored. Safe across millis() wrapping.
int nextDue(const std::vector<Slot>& slots, uint32_t now);

}  // namespace accounts
