#include "accounts.h"

namespace accounts {

uint32_t ref(int account, uint32_t uid) {
  if (account < 0 || account >= MAX || uid == 0) return 0;
  if (account == 0) return uid;
  return uid < STEP ? (uint32_t)account * STEP + uid : 0;
}

int of(uint32_t r) {
  if (r == 0) return -1;
  int a = (int)(r / STEP);
  return a < MAX ? a : -1;
}

uint32_t uidOf(uint32_t r) { return r % STEP; }

const char* userKey(int account) {
  static const char* K[MAX] = {"imap_user", "imap_user2", "imap_user3"};
  return account >= 0 && account < MAX ? K[account] : "";
}

const char* passKey(int account) {
  static const char* K[MAX] = {"imap_pass", "imap_pass2", "imap_pass3"};
  return account >= 0 && account < MAX ? K[account] : "";
}

int nextDue(const std::vector<Slot>& slots, uint32_t now) {
  int best = -1;
  int32_t bestLate = 0;
  for (size_t i = 1; i < slots.size() && (int)i < MAX; i++) {
    const Slot& s = slots[i];
    if (!s.configured) continue;
    if (s.jobs) return (int)i;
    int32_t late = (int32_t)(now - s.nextAt);
    if (late >= 0 && (best < 0 || late > bestLate)) {
      best = (int)i;
      bestLate = late;
    }
  }
  return best;
}

}  // namespace accounts
