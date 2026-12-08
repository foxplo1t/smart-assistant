#include "json_lite.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "mime.h"

namespace json {

const Value* Value::get(const char* key) const {
  if (type != Obj) return nullptr;
  for (const auto& kv : obj)
    if (kv.first == key) return &kv.second;
  return nullptr;
}

std::string Value::str(const char* key) const {
  const Value* v = get(key);
  return v && v->type == Str ? v->s : std::string();
}

long Value::num(const char* key, long fallback) const {
  const Value* v = get(key);
  return v && v->type == Num ? (long)v->n : fallback;
}

namespace {

struct Parser {
  const std::string& s;
  size_t i = 0;
  explicit Parser(const std::string& in) : s(in) {}

  void ws() {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++;
  }

  bool lit(const char* word) {
    size_t n = strlen(word);
    if (s.compare(i, n, word) != 0) return false;
    i += n;
    return true;
  }

  int hex4(uint32_t& out) {
    if (i + 4 > s.size()) return 0;
    out = 0;
    for (int k = 0; k < 4; k++) {
      char c = s[i + k];
      int v = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
      if (v < 0) return 0;
      out = out * 16 + (uint32_t)v;
    }
    i += 4;
    return 1;
  }

  bool str(std::string& out) {
    if (i >= s.size() || s[i] != '"') return false;
    i++;
    while (i < s.size()) {
      char c = s[i++];
      if (c == '"') return true;
      if ((unsigned char)c < 0x20) return false;
      if (c != '\\') {
        out += c;
        continue;
      }
      if (i >= s.size()) return false;
      char e = s[i++];
      switch (e) {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case '/': out += '/'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'u': {
          uint32_t cp;
          if (!hex4(cp)) return false;
          if (cp >= 0xD800 && cp <= 0xDBFF) {  // surrogate pair
            uint32_t lo;
            if (s.compare(i, 2, "\\u") != 0) return false;
            i += 2;
            if (!hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) return false;
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            return false;
          }
          mime::appendUtf8(out, cp);
          break;
        }
        default: return false;
      }
    }
    return false;
  }

  bool value(Value& v, int depth) {
    if (depth > 32) return false;
    ws();
    if (i >= s.size()) return false;
    char c = s[i];
    if (c == '{') {
      v.type = Value::Obj;
      i++;
      ws();
      if (i < s.size() && s[i] == '}') return ++i, true;
      for (;;) {
        ws();
        std::string key;
        if (!str(key)) return false;
        ws();
        if (i >= s.size() || s[i] != ':') return false;
        i++;
        Value child;
        if (!value(child, depth + 1)) return false;
        v.obj.emplace_back(std::move(key), std::move(child));
        ws();
        if (i < s.size() && s[i] == ',') { i++; continue; }
        if (i < s.size() && s[i] == '}') return ++i, true;
        return false;
      }
    }
    if (c == '[') {
      v.type = Value::Arr;
      i++;
      ws();
      if (i < s.size() && s[i] == ']') return ++i, true;
      for (;;) {
        Value child;
        if (!value(child, depth + 1)) return false;
        v.arr.push_back(std::move(child));
        ws();
        if (i < s.size() && s[i] == ',') { i++; continue; }
        if (i < s.size() && s[i] == ']') return ++i, true;
        return false;
      }
    }
    if (c == '"') {
      v.type = Value::Str;
      return str(v.s);
    }
    if (lit("true")) { v.type = Value::Bool; v.b = true; return true; }
    if (lit("false")) { v.type = Value::Bool; v.b = false; return true; }
    if (lit("null")) { v.type = Value::Null; return true; }
    if (c == '-' || (c >= '0' && c <= '9')) {
      size_t start = i;
      if (s[i] == '-') i++;
      while (i < s.size() && (isdigitc(s[i]) || s[i] == '.' || s[i] == 'e' || s[i] == 'E' || s[i] == '+' || s[i] == '-')) i++;
      std::string num = s.substr(start, i - start);
      char* end = nullptr;
      v.type = Value::Num;
      v.n = strtod(num.c_str(), &end);
      return end && *end == '\0' && num != "-";
    }
    return false;
  }

  static bool isdigitc(char c) { return c >= '0' && c <= '9'; }
};

}  // namespace

bool parse(const std::string& in, Value& out) {
  Parser p(in);
  out = Value();
  if (!p.value(out, 0)) return false;
  p.ws();
  return p.i == in.size();
}

}  // namespace json
