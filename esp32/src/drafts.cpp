#include "drafts.h"

#include <algorithm>

#include "writer.h"

namespace drafts {

bool sameConversation(const Entry& a, const Entry& b) {
  if (!a.thread.empty() && a.thread == b.thread) return true;
  if (a.inboxUid != 0 && a.inboxUid == b.inboxUid) return true;
  std::string key = writer::conversationKey(a.to, a.subject);
  return !key.empty() && writer::conversationKey(b.to, b.subject) == key;
}

std::vector<size_t> replacedBy(const std::vector<Entry>& have, const Entry& fresh) {
  std::vector<size_t> out;
  for (size_t i = 0; i < have.size(); i++)
    if (!have[i].queued && sameConversation(fresh, have[i])) out.push_back(i);
  return out;
}

std::vector<size_t> expired(const std::vector<Entry>& have, long long now, long long maxAgeS) {
  std::vector<size_t> out;
  if (now < 1700000000) return out;  // clock not set yet
  for (size_t i = 0; i < have.size(); i++) {
    const Entry& e = have[i];
    if (e.made > 0 && now - e.made > maxAgeS && !e.queued && !e.armed) out.push_back(i);
  }
  return out;
}

std::vector<std::pair<uint32_t, std::vector<uint32_t>>> byValidity(const std::vector<Entry>& es) {
  std::vector<std::pair<uint32_t, std::vector<uint32_t>>> out;
  for (const auto& e : es) {
    auto it = std::find_if(out.begin(), out.end(), [&](const auto& g) { return g.first == e.validity; });
    if (it == out.end()) out.push_back({e.validity, {e.uid}});
    else it->second.push_back(e.uid);
  }
  return out;
}

std::vector<uint32_t> duplicates(std::vector<InBox> inBox, size_t& kept) {
  kept = 0;
  std::vector<uint32_t> del;
  // Newest first: a draft goes only if a newer one answers the same conversation.
  std::sort(inBox.begin(), inBox.end(), [](const InBox& a, const InBox& b) { return a.uid > b.uid; });
  std::vector<std::string> seen;
  for (const auto& m : inBox) {
    std::vector<std::string> keys;
    if (!m.thread.empty()) keys.push_back("t" + m.thread);
    std::string conv = writer::conversationKey(m.to, m.subject);
    if (!conv.empty()) keys.push_back("c" + conv);
    bool newerExists = false;
    for (const auto& k : keys)
      if (std::find(seen.begin(), seen.end(), k) != seen.end()) newerExists = true;
    seen.insert(seen.end(), keys.begin(), keys.end());
    if (!m.board) continue;
    if (newerExists) del.push_back(m.uid);
    else kept++;
  }
  return del;
}

}  // namespace drafts
