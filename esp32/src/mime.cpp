#include "mime.h"

#include <ctype.h>

#include "charsets.h"

namespace mime {

static std::string lower(const std::string& s) {
  std::string r(s);
  for (auto& c : r) c = (char)tolower((unsigned char)c);
  return r;
}

void appendUtf8(std::string& out, uint32_t cp) {
  if (cp < 0x80) {
    out += (char)cp;
  } else if (cp < 0x800) {
    out += (char)(0xC0 | (cp >> 6));
    out += (char)(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    out += (char)(0xE0 | (cp >> 12));
    out += (char)(0x80 | ((cp >> 6) & 0x3F));
    out += (char)(0x80 | (cp & 0x3F));
  } else {
    out += (char)(0xF0 | (cp >> 18));
    out += (char)(0x80 | ((cp >> 12) & 0x3F));
    out += (char)(0x80 | ((cp >> 6) & 0x3F));
    out += (char)(0x80 | (cp & 0x3F));
  }
}

static const uint16_t* tableFor(const std::string& charset) {
  std::string c = lower(charset);
  if (c == "iso-8859-7" || c == "iso8859-7" || c == "iso_8859-7" || c == "greek" || c == "elot_928")
    return CS_ISO8859_7;
  if (c == "windows-1253" || c == "cp1253" || c == "x-cp1253") return CS_CP1253;
  if (c == "iso-8859-1" || c == "iso8859-1" || c == "latin1" || c == "iso_8859-1") return CS_ISO8859_1;
  if (c == "windows-1252" || c == "cp1252") return CS_CP1252;
  return nullptr;
}

std::string sanitizeUtf8(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  size_t i = 0, n = in.size();
  while (i < n) {
    unsigned char c = (unsigned char)in[i];
    if (c < 0x80) {
      out += (char)c;
      i++;
      continue;
    }
    int len = 0;
    uint32_t cp = 0, min = 0;
    if (c >= 0xC2 && c <= 0xDF) { len = 2; cp = c & 0x1F; min = 0x80; }
    else if (c >= 0xE0 && c <= 0xEF) { len = 3; cp = c & 0x0F; min = 0x800; }
    else if (c >= 0xF0 && c <= 0xF4) { len = 4; cp = c & 0x07; min = 0x10000; }
    bool ok = len > 0 && i + len <= n;
    for (int k = 1; ok && k < len; k++) {
      unsigned char cc = (unsigned char)in[i + k];
      if ((cc & 0xC0) != 0x80) ok = false;
      else cp = (cp << 6) | (cc & 0x3F);
    }
    if (ok && (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))) ok = false;
    if (ok) {
      out.append(in, i, len);
      i += len;
    } else {
      appendUtf8(out, 0xFFFD);
      i++;
    }
  }
  return out;
}

std::string toUtf8(const std::string& bytes, const std::string& charset) {
  const uint16_t* t = tableFor(charset);
  if (!t) return sanitizeUtf8(bytes);
  std::string out;
  out.reserve(bytes.size() * 2);
  for (unsigned char b : bytes) {
    if (b < 0x80) out += (char)b;
    else appendUtf8(out, t[b - 0x80]);
  }
  return out;
}

bool base64Decode(const std::string& in, std::string& out) {
  out.clear();
  uint32_t buf = 0;
  int bits = 0;
  for (unsigned char c : in) {
    int v;
    if (c >= 'A' && c <= 'Z') v = c - 'A';
    else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
    else if (c >= '0' && c <= '9') v = c - '0' + 52;
    else if (c == '+') v = 62;
    else if (c == '/') v = 63;
    else if (c == '=') break;
    else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
    else return false;
    buf = (buf << 6) | (uint32_t)v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out += (char)((buf >> bits) & 0xFF);
    }
  }
  return true;
}

static int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::string qDecode(const std::string& in) {
  std::string out;
  for (size_t i = 0; i < in.size(); i++) {
    char c = in[i];
    if (c == '_') {
      out += ' ';
    } else if (c == '=' && i + 2 < in.size() && hexVal(in[i + 1]) >= 0 && hexVal(in[i + 2]) >= 0) {
      out += (char)(hexVal(in[i + 1]) * 16 + hexVal(in[i + 2]));
      i += 2;
    } else {
      out += c;
    }
  }
  return out;
}

static std::string unfold(const std::string& v) {
  std::string out;
  for (size_t i = 0; i < v.size(); i++) {
    if (v[i] == '\r' && i + 1 < v.size() && v[i + 1] == '\n') continue;
    if (v[i] == '\n') continue;
    out += v[i];
  }
  return out;
}

// One clean line: control characters -> space, runs of spaces collapsed, trimmed.
static std::string singleLine(const std::string& s) {
  std::string out;
  bool space = false;
  for (unsigned char c : s) {
    bool ws = c < 0x20 || c == 0x7F || c == ' ';
    if (ws) {
      space = true;
      continue;
    }
    if (space && !out.empty()) out += ' ';
    space = false;
    out += (char)c;
  }
  return out;
}

// Try to decode an encoded word starting at s[i] ("=?"). On success sets its raw bytes,
// its charset and `end` (index just past "?=").
static bool encodedWord(const std::string& s, size_t i, std::string& bytes, std::string& charset, size_t& end) {
  size_t q1 = s.find('?', i + 2);
  if (q1 == std::string::npos || q1 + 2 >= s.size() || s[q1 + 2] != '?') return false;
  char enc = (char)toupper((unsigned char)s[q1 + 1]);
  if (enc != 'B' && enc != 'Q') return false;
  size_t q2 = s.find("?=", q1 + 3);
  if (q2 == std::string::npos) return false;
  charset = s.substr(i + 2, q1 - i - 2);
  size_t star = charset.find('*');  // RFC 2231 language suffix
  if (star != std::string::npos) charset.resize(star);
  if (charset.empty() || charset.find(' ') != std::string::npos) return false;
  std::string text = s.substr(q1 + 3, q2 - q1 - 3);
  if (enc == 'B') {
    if (!base64Decode(text, bytes)) return false;
  } else {
    bytes = qDecode(text);
  }
  end = q2 + 2;
  return true;
}

std::string decodeHeader(const std::string& raw) {
  std::string s = unfold(raw), result, pendingWs;
  // Adjacent encoded words in the same charset are joined before converting: mailers split
  // long subjects by bytes, so one Greek letter can start in one word and end in the next.
  std::string runBytes, runCharset;
  auto flush = [&]() {
    if (!runBytes.empty()) result += toUtf8(runBytes, runCharset);
    runBytes.clear();
  };
  bool lastEncoded = false;
  size_t i = 0;
  while (i < s.size()) {
    std::string bytes, charset;
    size_t end;
    if (s.compare(i, 2, "=?") == 0 && encodedWord(s, i, bytes, charset, end)) {
      if (!lastEncoded) {
        result += pendingWs;
      } else if (lower(charset) != lower(runCharset)) {
        flush();  // spaces between two encoded words vanish
      }
      pendingWs.clear();
      runCharset = charset;
      runBytes += bytes;
      lastEncoded = true;
      i = end;
      continue;
    }
    char c = s[i];
    if (c == ' ' || c == '\t') {
      pendingWs += ' ';
      i++;
      continue;
    }
    flush();
    result += pendingWs;
    pendingWs.clear();
    lastEncoded = false;
    while (i < s.size() && s[i] != ' ' && s[i] != '\t' && s.compare(i, 2, "=?") != 0) result += s[i++];
    if (i < s.size() && s.compare(i, 2, "=?") == 0 && !encodedWord(s, i, bytes, charset, end)) result += s[i++];
  }
  flush();
  return singleLine(sanitizeUtf8(result));
}

std::string headerField(const std::string& block, const char* name) {
  std::string want = lower(name) + ":";
  std::string value;
  bool in = false;
  size_t pos = 0;
  while (pos <= block.size()) {
    size_t nl = block.find('\n', pos);
    if (nl == std::string::npos) nl = block.size();
    std::string line = block.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (in) {
      if (!line.empty() && (line[0] == ' ' || line[0] == '\t')) {
        value += "\r\n" + line;
      } else {
        return value;
      }
    } else if (lower(line.substr(0, want.size())) == want) {
      value = line.substr(want.size());
      size_t first = value.find_first_not_of(" \t");
      value = first == std::string::npos ? "" : value.substr(first);
      in = true;
    }
    pos = nl + 1;
  }
  return value;
}

static std::string trim(const std::string& s) {
  size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
  return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

void parseAddress(const std::string& raw, std::string& name, std::string& addr) {
  std::string s = unfold(raw);
  name.clear();
  addr.clear();
  size_t lt = s.rfind('<'), gt = lt == std::string::npos ? std::string::npos : s.find('>', lt);
  std::string rawName;
  if (lt != std::string::npos && gt != std::string::npos) {
    addr = trim(s.substr(lt + 1, gt - lt - 1));
    rawName = trim(s.substr(0, lt));
  } else {
    size_t lp = s.find('('), rp = lp == std::string::npos ? std::string::npos : s.find(')', lp);
    if (lp != std::string::npos && rp != std::string::npos) {
      rawName = trim(s.substr(lp + 1, rp - lp - 1));
      addr = trim(s.substr(0, lp));
    } else {
      addr = trim(s);
    }
  }
  if (rawName.size() >= 2 && rawName.front() == '"' && rawName.back() == '"') {
    std::string un;
    for (size_t i = 1; i + 1 < rawName.size(); i++) {
      if (rawName[i] == '\\' && i + 2 < rawName.size()) i++;
      un += rawName[i];
    }
    rawName = un;
  }
  name = decodeHeader(rawName);
  addr = singleLine(sanitizeUtf8(addr));
}

std::string jsonEscape(const std::string& s) {
  static const char* hex = "0123456789abcdef";
  std::string out;
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20 || c == 0x7F) {
          out += "\\u00";
          out += hex[c >> 4];
          out += hex[c & 0xF];
        } else {
          out += (char)c;
        }
    }
  }
  return out;
}

std::string truncateUtf8(const std::string& s, size_t maxBytes) {
  if (s.size() <= maxBytes) return s;
  size_t cut = maxBytes;
  while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) cut--;
  return s.substr(0, cut);
}

std::string maskEmail(const std::string& addr) {
  size_t at = addr.find('@');
  if (at == std::string::npos || at == 0) return "***";
  return addr.substr(0, 1) + "***" + addr.substr(at);
}

}  // namespace mime
