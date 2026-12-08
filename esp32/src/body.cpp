#include "body.h"

#include <ctype.h>
#include <stdint.h>
#include <string.h>

#include "mime.h"

namespace body {

static int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

std::string qpDecode(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); i++) {
    char c = in[i];
    if (c != '=') {
      out += c;
      continue;
    }
    if (i + 1 < in.size() && (in[i + 1] == '\r' || in[i + 1] == '\n')) {  // soft line break
      i++;
      if (in[i] == '\r' && i + 1 < in.size() && in[i + 1] == '\n') i++;
      continue;
    }
    if (i + 2 < in.size() && hexVal(in[i + 1]) >= 0 && hexVal(in[i + 2]) >= 0) {
      out += (char)(hexVal(in[i + 1]) * 16 + hexVal(in[i + 2]));
      i += 2;
      continue;
    }
    if (i + 2 >= in.size()) break;  // "=" or "=X" cut off at the end of a partial fetch
    out += c;
  }
  return out;
}

static std::string upper(const std::string& s) {
  std::string r(s);
  for (auto& ch : r) ch = (char)toupper((unsigned char)ch);
  return r;
}

std::string transferDecode(const std::string& raw, const std::string& encoding) {
  std::string enc = upper(encoding);
  if (enc == "BASE64") {
    std::string compact;
    compact.reserve(raw.size());
    for (char c : raw)
      if (isalnum((unsigned char)c) || c == '+' || c == '/' || c == '=') compact += c;
    compact.resize(compact.size() - compact.size() % 4);
    std::string out;
    return mime::base64Decode(compact, out) ? out : std::string();
  }
  if (enc == "QUOTED-PRINTABLE") return qpDecode(raw);
  return raw;
}

static bool startsWithCI(const std::string& s, size_t i, const char* word) {
  size_t n = strlen(word);
  if (i + n > s.size()) return false;
  for (size_t k = 0; k < n; k++)
    if (tolower((unsigned char)s[i + k]) != word[k]) return false;
  return true;
}

static bool decodeEntity(const std::string& s, size_t& i, std::string& out) {
  size_t end = s.find(';', i);
  if (end == std::string::npos || end - i > 10) return false;
  std::string name = s.substr(i + 1, end - i - 1);
  uint32_t cp = 0;
  if (!name.empty() && name[0] == '#') {
    bool hex = name.size() > 1 && (name[1] == 'x' || name[1] == 'X');
    for (size_t k = hex ? 2 : 1; k < name.size(); k++) {
      int v = hex ? hexVal(name[k]) : (isdigit((unsigned char)name[k]) ? name[k] - '0' : -1);
      if (v < 0) return false;
      cp = cp * (hex ? 16 : 10) + (uint32_t)v;
      if (cp > 0x10FFFF) return false;
    }
  } else if (name == "amp") cp = '&';
  else if (name == "lt") cp = '<';
  else if (name == "gt") cp = '>';
  else if (name == "quot") cp = '"';
  else if (name == "apos") cp = '\'';
  else if (name == "nbsp") cp = ' ';
  else if (name == "euro") cp = 0x20AC;
  else if (name == "hellip") cp = 0x2026;
  else if (name == "ndash") cp = 0x2013;
  else if (name == "mdash") cp = 0x2014;
  else if (name == "rsquo" || name == "lsquo") cp = '\'';
  else if (name == "rdquo" || name == "ldquo") cp = '"';
  else return false;
  if (cp == 0) return false;
  mime::appendUtf8(out, cp);
  i = end;
  return true;
}

std::string htmlToText(const std::string& html) {
  static const char* BLOCK[] = {"br", "p", "div", "tr", "li", "h1", "h2", "h3", "h4", "h5", "h6", "table", "blockquote"};
  std::string out;
  out.reserve(html.size() / 2);
  for (size_t i = 0; i < html.size(); i++) {
    char c = html[i];
    if (c == '<') {
      if (html.compare(i, 4, "<!--") == 0) {
        size_t end = html.find("-->", i + 4);
        if (end == std::string::npos) break;
        i = end + 2;
        continue;
      }
      size_t j = i + 1;
      if (j < html.size() && html[j] == '/') j++;
      size_t nameStart = j;
      while (j < html.size() && isalnum((unsigned char)html[j])) j++;
      std::string name = html.substr(nameStart, j - nameStart);
      for (auto& ch : name) ch = (char)tolower((unsigned char)ch);
      size_t end = html.find('>', j);
      if (end == std::string::npos) break;  // cut off inside a tag
      if ((name == "script" || name == "style" || name == "head") && html[i + 1] != '/') {
        std::string close = "</" + name;
        size_t k = end;
        while (k < html.size() && !startsWithCI(html, k, close.c_str())) k++;
        if (k >= html.size()) break;
        end = html.find('>', k);
        if (end == std::string::npos) break;
      } else {
        for (const char* b : BLOCK)
          if (name == b) {
            out += '\n';
            break;
          }
      }
      i = end;
    } else if (c == '&') {
      if (!decodeEntity(html, i, out)) out += c;
    } else {
      out += c;
    }
  }
  return out;
}

std::string tidy(const std::string& text, size_t maxBytes, bool& cut) {
  std::string out;
  size_t blank = 0;
  size_t i = 0;
  while (i <= text.size()) {
    size_t nl = text.find('\n', i);
    if (nl == std::string::npos) nl = text.size();
    std::string line = text.substr(i, nl - i);
    i = nl + 1;
    // control chars -> space, runs of spaces -> one
    std::string clean;
    for (char ch : line) {
      unsigned char u = (unsigned char)ch;
      char d = (u < 0x20 || u == 0x7F) ? ' ' : ch;
      if (d == ' ' && (clean.empty() || clean.back() == ' ')) continue;
      clean += d;
    }
    while (!clean.empty() && clean.back() == ' ') clean.pop_back();
    if (!clean.empty() && clean[0] == '>') continue;  // quoted reply
    if (clean.empty()) {
      if (++blank > 1 || out.empty()) continue;
    } else {
      blank = 0;
    }
    out += clean;
    out += '\n';
  }
  while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
  out = mime::sanitizeUtf8(out);
  cut = out.size() > maxBytes;
  if (cut) out = mime::truncateUtf8(out, maxBytes);
  return out;
}

std::string extract(const std::string& raw, const std::string& encoding, const std::string& charset, bool html,
                    size_t maxBytes, bool& cut) {
  std::string text = mime::toUtf8(transferDecode(raw, encoding), charset);
  if (html) text = htmlToText(text);
  return tidy(text, maxBytes, cut);
}

}  // namespace body
