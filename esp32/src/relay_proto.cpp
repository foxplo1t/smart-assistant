#include "relay_proto.h"

#include <ctype.h>

#include <algorithm>

#include "json_lite.h"
#include "mime.h"
#include "sha256.h"

namespace relayproto {

std::string signature(const std::string& secret, const std::string& ts, const std::string& nonce,
                      const char* endpoint, const std::string& body) {
  return crypto::toHex(crypto::hmacSha256(secret, ts + "\n" + nonce + "\n" + endpoint + "\n" + body));
}

static std::string q(const std::string& s) { return "\"" + mime::jsonEscape(s) + "\""; }

std::string sendBody(const std::string& id, const std::string& title, const std::vector<std::string>& lines,
                     const std::vector<Button>& buttons, const Extra& extra) {
  std::string out = "{\"id\":" + q(id) + ",\"title\":" + q(title) + ",\"lines\":[";
  for (size_t i = 0; i < lines.size(); i++) out += (i ? "," : "") + q(lines[i]);
  out += "],\"buttons\":[";
  for (size_t i = 0; i < buttons.size(); i++)
    out += std::string(i ? "," : "") +
           (buttons[i].url.empty()
                ? "{\"id\":" + q(buttons[i].id) + ",\"label\":" + q(buttons[i].label) +
                      ",\"style\":" + q(buttons[i].style.empty() ? "secondary" : buttons[i].style) + "}"
                : "{\"url\":" + q(buttons[i].url) + ",\"label\":" + q(buttons[i].label) + "}");
  out += "]";
  if (!extra.senderEmail.empty())
    out += ",\"sender\":{\"name\":" + q(extra.senderName) + ",\"email\":" + q(extra.senderEmail) + "}";
  if (!extra.fields.empty()) {
    out += ",\"fields\":[";
    for (size_t i = 0; i < extra.fields.size(); i++)
      out += std::string(i ? "," : "") + "{\"name\":" + q(extra.fields[i].name) + ",\"value\":" +
             q(extra.fields[i].value) + "}";
    out += "]";
  }
  if (!extra.color.empty()) out += ",\"color\":" + q(extra.color);
  if (!extra.quote.empty()) out += ",\"quote\":" + q(extra.quote);
  if (extra.silent) out += ",\"silent\":true";
  if (!extra.url.empty()) out += ",\"url\":" + q(extra.url);
  if (!extra.sourceName.empty())
    out += ",\"source\":{\"name\":" + q(extra.sourceName) + ",\"url\":" + q(extra.sourceUrl) + "}";
  if (!extra.time.empty()) out += ",\"time\":" + q(extra.time);
  return out + "}";
}

std::string editBody(const std::string& id, const std::string& title, const std::vector<std::string>& lines,
                     const std::vector<Button>& buttons, const std::string& color, bool dropQuote) {
  std::string b = sendBody(id, title, lines, buttons);
  b.pop_back();  // the closing }
  b += ",\"edit\":true";
  if (!color.empty()) b += ",\"color\":" + q(color);
  if (dropQuote) b += ",\"quote\":\"\"";
  return b + "}";
}

struct Kind {
  const char* cat;
  const char* label;
  const char* plural;
};
static const Kind SHOWN[] = {{"urgent", "URGENT", "urgent"}, {"needs_reply", "REPLY", "to reply"},
                             {"task", "TASK", "task"},       {"fyi", "FYI", "FYI"},
                             {"unsorted", "NEW", "not sorted"}};

std::string countLine(const std::vector<DigestItem>& items) {
  size_t counts[5] = {0}, quiet = 0, drafts = 0;
  for (const auto& it : items) {
    bool shown = false;
    for (int k = 0; k < 5; k++)
      if (it.cat == SHOWN[k].cat) counts[k]++, shown = true;
    if (!shown) quiet++;
    if (it.drafted) drafts++;
  }
  std::string head = std::to_string(items.size()) + (items.size() == 1 ? " email" : " emails");
  std::string parts;
  for (int k = 0; k < 5; k++)
    if (counts[k]) parts += (parts.empty() ? "" : ", ") + std::to_string(counts[k]) + " " + SHOWN[k].plural;
  if (quiet) parts += (parts.empty() ? "" : ", ") + std::to_string(quiet) + " newsletters/noise";
  std::string line = head + ": " + parts;
  if (drafts) line += drafts == 1 ? " (1 draft saved)" : " (" + std::to_string(drafts) + " drafts saved)";
  return line;
}

static bool shownCat(const std::string& cat) {
  for (const auto& k : SHOWN)
    if (cat == k.cat) return true;
  return false;
}

static bool isHex(const std::string& s, size_t len) {
  if (s.size() != len) return false;
  for (char c : s)
    if (!isxdigit((unsigned char)c) || isupper((unsigned char)c)) return false;
  return true;
}

static bool versionParts(const std::string& v, long out[3]) {
  out[0] = out[1] = out[2] = 0;
  int part = 0;
  size_t i = 0;
  if (v.empty() || v.size() > 20) return false;
  while (i < v.size()) {
    if (!isdigit((unsigned char)v[i])) return false;
    long n = 0;
    while (i < v.size() && isdigit((unsigned char)v[i])) n = n * 10 + (v[i++] - '0');
    if (part > 2 || n > 9999) return false;
    out[part++] = n;
    if (i < v.size()) {
      if (v[i] != '.') return false;
      i++;
      if (i == v.size()) return false;
    }
  }
  return part == 3;
}

int compareVersions(const std::string& a, const std::string& b) {
  long x[3], y[3];
  if (!versionParts(a, x)) x[0] = x[1] = x[2] = 0;
  if (!versionParts(b, y)) y[0] = y[1] = y[2] = 0;
  for (int i = 0; i < 3; i++)
    if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
  return 0;
}

bool parseManifest(const std::string& body, Manifest& m, std::string& why) {
  json::Value v;
  if (!json::parse(body, v) || v.type != json::Value::Obj) return why = "the manifest isn't JSON", false;
  m.version = v.str("version");
  m.sha256hex = v.str("sha256");
  m.sigHex = v.str("sig");
  m.size = v.num("size", 0);
  long parts[3];
  if (!versionParts(m.version, parts)) return why = "bad version in the manifest", false;
  if (m.size <= 0 || m.size > 8L * 1024 * 1024) return why = "bad size in the manifest", false;
  if (!isHex(m.sha256hex, 64)) return why = "bad sha256 in the manifest", false;
  if (!isHex(m.sigHex, 128)) return why = "bad signature in the manifest", false;
  return true;
}

std::string manifestMessage(const Manifest& m) {
  return "mail-board firmware v1\n" + m.version + "\n" + std::to_string(m.size) + "\n" + m.sha256hex;
}

std::string firmwarePath(const std::string& version) { return "/fw/firmware-" + version + ".bin"; }

bool worthPosting(const std::vector<DigestItem>& items) {
  for (const auto& it : items)
    if (shownCat(it.cat)) return true;
  return false;
}

std::string quietLine(const std::vector<DigestItem>& items, size_t maxSenders) {
  std::vector<std::pair<std::string, size_t>> from;  // in order of first appearance
  for (const auto& it : items) {
    if (shownCat(it.cat)) continue;
    std::string who = mime::truncateUtf8(it.from.empty() ? "(unknown)" : it.from, 40);
    bool found = false;
    for (auto& f : from)
      if (f.first == who) f.second++, found = true;
    if (!found) from.push_back({who, 1});
  }
  if (from.empty()) return "";
  std::stable_sort(from.begin(), from.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
  std::string out = "Newsletters/noise from: ";
  for (size_t i = 0; i < from.size() && i < maxSenders; i++)
    out += (i ? ", " : "") + from[i].first + (from[i].second > 1 ? " (" + std::to_string(from[i].second) + ")" : "");
  if (from.size() > maxSenders) out += " and " + std::to_string(from.size() - maxSenders) + " more";
  return out;
}

std::vector<std::string> summaryLines(const std::vector<DigestItem>& items, size_t maxLines) {
  std::vector<std::string> out;
  if (items.empty()) return out;
  out.push_back(countLine(items));

  size_t listed = 0, hidden = 0;
  for (int k = 0; k < 5; k++)
    for (const auto& it : items) {
      if (it.cat != SHOWN[k].cat) continue;
      if (listed >= maxLines) {
        hidden++;
        continue;
      }
      std::string what = it.summary.empty() ? it.subject : it.summary;
      out.push_back(std::string(SHOWN[k].label) + " - " + mime::truncateUtf8(it.from, 60) + ": " +
                    mime::truncateUtf8(what, 160) + (it.drafted ? " (draft saved)" : ""));
      listed++;
    }
  if (hidden) out.push_back("...and " + std::to_string(hidden) + " more");
  std::string quiet = quietLine(items);
  if (!quiet.empty()) out.push_back(quiet);
  return out;
}

bool parsePoll(const std::string& body, std::vector<Event>& out) {
  out.clear();
  json::Value doc;
  if (!json::parse(body, doc)) return false;
  const json::Value* ok = doc.get("ok");
  const json::Value* events = doc.get("events");
  if (!ok || ok->type != json::Value::Bool || !ok->b || !events || events->type != json::Value::Arr) return false;
  for (const auto& e : events->arr) {
    Event ev;
    ev.seq = e.num("seq", 0);
    ev.type = e.str("type");
    ev.id = e.str("id");
    ev.name = e.str("name");
    ev.text = e.str("text");
    ev.sig = e.str("sig");
    ev.ts = e.str("ts");
    if (!base64Decode(e.str("raw"), ev.raw)) ev.raw.clear();
    if (ev.seq > 0 && !ev.type.empty()) out.push_back(ev);
  }
  return true;
}

bool base64Decode(const std::string& in, std::string& out) {
  out.clear();
  uint32_t acc = 0;
  int bits = 0;
  size_t pad = 0;
  for (char c : in) {
    int v;
    if (c >= 'A' && c <= 'Z') v = c - 'A';
    else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
    else if (c >= '0' && c <= '9') v = c - '0' + 52;
    else if (c == '+') v = 62;
    else if (c == '/') v = 63;
    else if (c == '=') {
      pad++;
      continue;
    } else return false;
    if (pad) return false;  // data after padding
    acc = (acc << 6) | (uint32_t)v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out += (char)((acc >> bits) & 0xff);
    }
  }
  return pad <= 2;
}

bool hexDecode(const std::string& hex, std::string& out, size_t n) {
  out.clear();
  if (hex.size() != 2 * n) return false;
  for (size_t i = 0; i < n; i++) {
    int v = 0;
    for (int k = 0; k < 2; k++) {
      char c = hex[2 * i + k];
      int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
      if (d < 0) return false;
      v = v * 16 + d;
    }
    out += (char)v;
  }
  return true;
}

// The "value" of the component with custom_id `cid`, anywhere in the tree.
static const json::Value* findComponent(const json::Value& v, const char* cid, int depth = 0) {
  if (depth > 12) return nullptr;
  if (v.type == json::Value::Obj) {
    if (v.str("custom_id") == cid) return &v;
    for (const auto& kv : v.obj)
      if (const json::Value* f = findComponent(kv.second, cid, depth + 1)) return f;
  } else if (v.type == json::Value::Arr) {
    for (const auto& c : v.arr)
      if (const json::Value* f = findComponent(c, cid, depth + 1)) return f;
  }
  return nullptr;
}

bool readInteraction(Event& ev, const std::string& appId, const std::string& ownerId, std::string& why) {
  json::Value i;
  if (ev.raw.empty() || !json::parse(ev.raw, i) || i.type != json::Value::Obj) {
    why = "not a Discord interaction";
    return false;
  }
  if (appId.empty() || i.str("application_id") != appId) {
    why = "wrong application";
    return false;
  }
  std::string user;
  if (const json::Value* m = i.get("member"))
    if (const json::Value* u = m->get("user")) user = u->str("id");
  if (user.empty())
    if (const json::Value* u = i.get("user")) user = u->str("id");
  if (ownerId.empty() || user != ownerId) {
    why = "not from the owner";
    return false;
  }
  ev.interaction = i.str("id");
  const json::Value* data = i.get("data");
  long type = i.num("type", 0);
  ev.id.clear();
  ev.name.clear();
  ev.text.clear();
  if (!data || ev.interaction.empty()) {
    why = "incomplete interaction";
    return false;
  }
  if (type == 2) {
    ev.type = "command";
    ev.name = data->str("name");
  } else if (type == 3) {
    ev.type = "button";
    ev.id = data->str("custom_id");
  } else if (type == 5) {
    ev.type = "text";
    ev.id = data->str("custom_id");
    const json::Value* t = findComponent(*data, "text");
    if (t) ev.text = t->str("value");
  } else {
    why = "unsupported interaction type";
    return false;
  }
  if (ev.id.empty() && ev.name.empty()) {
    why = "no button or command";
    return false;
  }
  return true;
}

static std::string norm(const std::string& s) {
  std::string out;
  for (char c : s)
    if (!isspace((unsigned char)c) && c != ',') out += (char)tolower((unsigned char)c);
  return out;
}

std::vector<std::string> listItems(const std::string& list) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i <= list.size()) {
    size_t end = list.find(',', i);
    if (end == std::string::npos) end = list.size();
    std::string item = norm(list.substr(i, end - i));
    if (!item.empty()) out.push_back(item);
    i = end + 1;
  }
  return out;
}

bool listHas(const std::string& list, const std::string& addr) {
  std::string a = norm(addr);
  if (a.empty()) return false;
  for (const auto& it : listItems(list))
    if (it == a) return true;
  return false;
}

std::string listAdd(const std::string& list, const std::string& addr) {
  std::string a = norm(addr);
  if (a.empty() || listHas(list, a)) return list;
  std::string out;
  for (const auto& it : listItems(list)) out += (out.empty() ? "" : ",") + it;
  return out + (out.empty() ? "" : ",") + a;
}

std::string listRemove(const std::string& list, const std::string& addr) {
  std::string a = norm(addr), out;
  for (const auto& it : listItems(list))
    if (it != a) out += (out.empty() ? "" : ",") + it;
  return out;
}

}  // namespace relayproto
