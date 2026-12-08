#include "imap_parse.h"

#include <ctype.h>
#include <string.h>

namespace imap {

static bool readNumber(const std::string& s, size_t& i, uint32_t& out) {
  size_t start = i;
  uint64_t v = 0;
  while (i < s.size() && isdigit((unsigned char)s[i])) {
    v = v * 10 + (uint64_t)(s[i] - '0');
    if (v > 0xFFFFFFFFull) return false;
    i++;
  }
  out = (uint32_t)v;
  return i > start;
}

static bool iequalsAt(const std::string& s, size_t i, const char* word) {
  size_t n = strlen(word);
  if (i + n > s.size()) return false;
  for (size_t k = 0; k < n; k++)
    if (toupper((unsigned char)s[i + k]) != toupper((unsigned char)word[k])) return false;
  return true;
}

bool parseExists(const std::string& line, uint32_t& n) {
  if (line.compare(0, 2, "* ") != 0) return false;
  size_t i = 2;
  uint32_t v;
  if (!readNumber(line, i, v)) return false;
  if (!iequalsAt(line, i, " EXISTS")) return false;
  n = v;
  return true;
}

bool parseCode(const std::string& line, const char* key, uint32_t& out) {
  std::string pat = std::string("[") + key + " ";
  size_t p = line.find(pat);
  if (p == std::string::npos) return false;
  size_t i = p + pat.size();
  return readNumber(line, i, out);
}

long literalSize(const std::string& line) {
  if (line.empty() || line.back() != '}') return -1;
  size_t open = line.rfind('{');
  if (open == std::string::npos) return -1;
  size_t i = open + 1;
  uint32_t v;
  if (!readNumber(line, i, v)) return -1;
  if (i < line.size() - 1 && line[i] == '+') i++;  // LITERAL+ form
  if (i != line.size() - 1) return -1;
  return (long)v;
}

bool findUid(const std::string& line, uint32_t& uid) {
  for (size_t p = line.find("UID "); p != std::string::npos; p = line.find("UID ", p + 1)) {
    if (p > 0 && line[p - 1] != '(' && line[p - 1] != ' ') continue;
    size_t i = p + 4;
    if (readNumber(line, i, uid)) return true;
  }
  return false;
}

bool isTagged(const std::string& line, const std::string& tag, bool& ok) {
  if (line.size() <= tag.size() || line.compare(0, tag.size(), tag) != 0 || line[tag.size()] != ' ')
    return false;
  ok = iequalsAt(line, tag.size() + 1, "OK");
  return true;
}

std::string quote(const std::string& s) {
  std::string out = "\"";
  for (char c : s) {
    if (c == '\r' || c == '\n' || c == '\0') return "";
    if (c == '"' || c == '\\') out += '\\';
    out += c;
  }
  return out + "\"";
}

}  // namespace imap

// ---- structured responses --------------------------------------------------

namespace imap {

static const int MAX_DEPTH = 40;

static void skipSpaces(const std::string& s, size_t& pos) {
  while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\r' || s[pos] == '\n')) pos++;
}

static bool parseValueAt(const std::string& s, size_t& pos, Node& out, int depth) {
  if (depth > MAX_DEPTH) return false;
  skipSpaces(s, pos);
  if (pos >= s.size()) return false;
  out = Node();
  char c = s[pos];
  if (c == '(') {
    out.type = Node::LIST;
    pos++;
    for (;;) {
      skipSpaces(s, pos);
      if (pos >= s.size()) return false;
      if (s[pos] == ')') {
        pos++;
        return true;
      }
      Node child;
      if (!parseValueAt(s, pos, child, depth + 1)) return false;
      out.items.push_back(std::move(child));
    }
  }
  if (c == '"') {
    out.type = Node::STRING;
    for (pos++; pos < s.size(); pos++) {
      if (s[pos] == '\\' && pos + 1 < s.size()) {
        out.text += s[++pos];
      } else if (s[pos] == '"') {
        pos++;
        return true;
      } else {
        out.text += s[pos];
      }
    }
    return false;
  }
  if (c == '{') {
    size_t i = pos + 1;
    uint32_t n = 0;
    if (!readNumber(s, i, n)) return false;
    if (i < s.size() && s[i] == '+') i++;
    if (i >= s.size() || s[i] != '}') return false;
    i++;
    if (s.compare(i, 2, "\r\n") != 0) return false;
    i += 2;
    if (i + n > s.size()) return false;
    out.type = Node::STRING;
    out.text = s.substr(i, n);
    pos = i + n;
    return true;
  }
  if (c == ')') return false;
  // Atom; "[...]" sections may contain spaces and parentheses.
  size_t start = pos;
  int bracket = 0;
  while (pos < s.size()) {
    char d = s[pos];
    if (d == '[') bracket++;
    else if (d == ']' && bracket > 0) bracket--;
    else if (bracket == 0 && (d == ' ' || d == '(' || d == ')' || d == '\r' || d == '\n')) break;
    pos++;
  }
  std::string atom = s.substr(start, pos - start);
  if (atom.empty()) return false;
  if (atom.size() == 3 && iequalsAt(atom, 0, "NIL")) {
    out.type = Node::NIL;
  } else {
    out.type = Node::ATOM;
    out.text = atom;
  }
  return true;
}

bool parseValue(const std::string& s, size_t& pos, Node& out) { return parseValueAt(s, pos, out, 0); }

static std::string upper(const std::string& s) {
  std::string r(s);
  for (auto& ch : r) ch = (char)toupper((unsigned char)ch);
  return r;
}

bool parseFetch(const std::string& response, Fetch& out) {
  out = Fetch();
  if (response.compare(0, 2, "* ") != 0) return false;
  size_t at = response.find(" FETCH ");
  if (at == std::string::npos) return false;
  size_t pos = at + 7;
  Node list;
  if (!parseValue(response, pos, list) || !list.isList()) return false;
  for (size_t i = 0; i + 1 < list.items.size(); i += 2) {
    const Node& key = list.items[i];
    const Node& val = list.items[i + 1];
    if (key.type != Node::ATOM) continue;
    std::string k = upper(key.text);
    if (k == "UID" && val.type == Node::ATOM) {
      size_t j = 0;
      readNumber(val.text, j, out.uid);
    } else if (k == "X-GM-THRID" && val.type == Node::ATOM) {
      bool digits = !val.text.empty() && val.text.size() <= 20;
      for (char c : val.text) digits = digits && c >= '0' && c <= '9';
      if (digits) out.thread = val.text;
    } else if (k == "BODYSTRUCTURE" && val.isList()) {
      out.bodyStructure = val;
      out.hasBodyStructure = true;
    } else if (k.compare(0, 5, "BODY[") == 0 && val.isText()) {
      if (k.find("HEADER") != std::string::npos) out.header = val.text;
      else out.body = val.text;
    }
  }
  return true;
}

static std::string param(const Node& params, const char* name) {
  if (!params.isList()) return "";
  for (size_t i = 0; i + 1 < params.items.size(); i += 2)
    if (params.items[i].isText() && upper(params.items[i].text) == name && params.items[i + 1].isText())
      return params.items[i + 1].text;
  return "";
}

static void walk(const Node& n, const std::string& prefix, TextPart& plain, TextPart& html, int depth) {
  if (!n.isList() || n.items.empty() || depth > MAX_DEPTH) return;
  if (n.items[0].isList()) {  // multipart: children, then the subtype
    int idx = 0;
    for (const Node& child : n.items) {
      if (!child.isList()) break;
      idx++;
      walk(child, prefix.empty() ? std::to_string(idx) : prefix + "." + std::to_string(idx), plain, html, depth + 1);
    }
    return;
  }
  if (n.items.size() < 7 || !n.items[0].isText() || !n.items[1].isText()) return;
  std::string type = upper(n.items[0].text), sub = upper(n.items[1].text);
  if (type != "TEXT" || (sub != "PLAIN" && sub != "HTML")) return;  // also skips attached messages
  const Node& params = n.items[2];
  if (!param(params, "NAME").empty()) return;  // a named text file is an attachment
  if (n.items.size() > 9 && n.items[9].isList() && !n.items[9].items.empty() && n.items[9].items[0].isText() &&
      upper(n.items[9].items[0].text) == "ATTACHMENT")
    return;
  TextPart& slot = sub == "PLAIN" ? plain : html;
  if (!slot.section.empty()) return;  // keep the first one
  slot.section = prefix.empty() ? "1" : prefix;
  slot.subtype = sub;
  slot.html = sub == "HTML";
  slot.charset = param(params, "CHARSET");
  slot.encoding = n.items[5].isText() ? upper(n.items[5].text) : "7BIT";
  size_t j = 0;
  if (n.items[6].type == Node::ATOM) readNumber(n.items[6].text, j, slot.size);
}

bool findTextPart(const Node& bodyStructure, TextPart& out) {
  TextPart plain, html;
  walk(bodyStructure, "", plain, html, 0);
  if (!plain.section.empty()) out = plain;
  else if (!html.section.empty()) out = html;
  else return false;
  return true;
}

bool parseSearch(const std::string& line, std::vector<uint32_t>& out) {
  out.clear();
  if (!iequalsAt(line, 0, "* SEARCH")) return false;
  size_t i = 8;
  while (i < line.size()) {
    while (i < line.size() && line[i] == ' ') i++;
    uint32_t v;
    if (!readNumber(line, i, v)) break;
    out.push_back(v);
  }
  return true;
}

bool parseListFlag(const std::string& line, const char* flag, std::string& name) {
  if (!iequalsAt(line, 0, "* LIST ")) return false;
  size_t pos = 7;
  Node flags, delim, box;
  if (!parseValue(line, pos, flags) || !flags.isList()) return false;
  if (!parseValue(line, pos, delim) || !parseValue(line, pos, box) || !box.isText() || box.text.empty()) return false;
  for (const auto& f : flags.items)
    if (f.isText() && upper(f.text) == upper(flag)) {
      name = box.text;
      return true;
    }
  return false;
}

bool parseAppendUid(const std::string& line, uint32_t& uidValidity, uint32_t& uid) {
  size_t p = line.find("[APPENDUID ");
  if (p == std::string::npos) return false;
  size_t i = p + 11;
  if (!readNumber(line, i, uidValidity) || i >= line.size() || line[i] != ' ') return false;
  i++;
  return readNumber(line, i, uid) && i < line.size() && line[i] == ']';
}

}  // namespace imap
