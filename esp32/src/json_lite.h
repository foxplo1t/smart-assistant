// A small JSON reader for API replies. Plain C++, tested on the PC.
#pragma once
#include <string>
#include <utility>
#include <vector>

namespace json {

struct Value {
  enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
  bool b = false;
  double n = 0;
  std::string s;
  std::vector<Value> arr;
  std::vector<std::pair<std::string, Value>> obj;

  const Value* get(const char* key) const;          // object member or nullptr
  std::string str(const char* key) const;           // member as string, "" if absent/not a string
  long num(const char* key, long fallback = 0) const;
};

// Parses a whole document (nesting limited to 32). False on any error.
bool parse(const std::string& in, Value& out);

}  // namespace json
