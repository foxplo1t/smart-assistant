// Which reply drafts to remove: the decisions behind /tidy, "a newer draft
// replaces the older one" and the 3-day expiry. Pure code (no Gmail, no locks),
// so the PC tests can check that the board never removes a draft it shouldn't
// (yours, one being sent, one you just pressed Send on).
#pragma once
#include <stdint.h>

#include <string>
#include <utility>
#include <vector>

namespace drafts {

// A board draft the board remembers (mail.cpp's Sendable, the parts that matter here).
struct Entry {
  std::string to, subject, thread;
  uint32_t inboxUid = 0;  // the email it answers
  uint32_t validity = 0;  // Gmail Drafts UIDVALIDITY when it was saved
  uint32_t uid = 0;       // its UID in Gmail Drafts
  long long made = 0;     // unix time it was saved (0 = unknown)
  bool queued = false;    // being sent right now
  bool armed = false;     // Send pressed, waiting for the confirmation
};

// Same conversation: same Gmail thread, same email, or same person and subject.
bool sameConversation(const Entry& a, const Entry& b);

// Positions in `have` that a new draft `fresh` replaces: same conversation and
// not being sent.
std::vector<size_t> replacedBy(const std::vector<Entry>& have, const Entry& fresh);

// Positions in `have` older than maxAgeS at `now`, not being sent and Send not
// pressed. Nothing when the clock isn't set or the time of saving is unknown.
std::vector<size_t> expired(const std::vector<Entry>& have, long long now, long long maxAgeS);

// The drafts' Gmail Drafts UIDs grouped by UIDVALIDITY (a delete works within one),
// in first-seen order.
std::vector<std::pair<uint32_t, std::vector<uint32_t>>> byValidity(const std::vector<Entry>& es);

// One draft in Gmail Drafts as /tidy sees it.
struct InBox {
  uint32_t uid = 0;
  bool board = false;  // carries the board's Message-ID; yours never are removed
  std::string thread, to, subject;
};

// /tidy: the board drafts to remove because a newer draft (the board's or yours)
// answers the same conversation. `kept` = board drafts that stay.
std::vector<uint32_t> duplicates(std::vector<InBox> inBox, size_t& kept);

}  // namespace drafts
