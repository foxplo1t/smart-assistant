// Parsing of IMAP server lines. Plain C++, tested on the PC (hosttest/).
#pragma once
#include <stdint.h>
#include <string>
#include <vector>

namespace imap {

// "* 23 EXISTS" -> n = 23
bool parseExists(const std::string& line, uint32_t& n);

// "* OK [UIDVALIDITY 123] ..." with key "UIDVALIDITY" -> 123
bool parseCode(const std::string& line, const char* key, uint32_t& out);

// Line ending in "{123}" announces a 123-byte literal; -1 if none.
long literalSize(const std::string& line);

// Finds "UID 456" inside a FETCH response line.
bool findUid(const std::string& line, uint32_t& uid);

// Tagged completion "a7 OK ...": returns true if the line belongs to `tag` and
// sets ok to whether the status was OK.
bool isTagged(const std::string& line, const std::string& tag, bool& ok);

// IMAP quoted string. Returns "" if the value contains CR, LF or NUL (unsafe).
std::string quote(const std::string& s);

// ---- structured responses (FETCH, BODYSTRUCTURE, SEARCH) -------------------

// One IMAP value: NIL, an atom (incl. "BODY[1]<0>"), a string (quoted or literal), or a list.
struct Node {
  enum Type { NIL, ATOM, STRING, LIST } type = NIL;
  std::string text;          // ATOM or STRING
  std::vector<Node> items;   // LIST
  bool isList() const { return type == LIST; }
  bool isText() const { return type == ATOM || type == STRING; }
};

// Parse one value at `pos` (skipping leading spaces). A full response, as built by
// joining a line, its literal bytes and the following lines, may contain
// "{n}\r\n<n bytes>" literals; they become STRING nodes. Depth is limited.
bool parseValue(const std::string& s, size_t& pos, Node& out);

// The pieces of a "* n FETCH (...)" response that the board uses.
struct Fetch {
  uint32_t uid = 0;
  std::string header;   // BODY[HEADER.FIELDS (...)]
  std::string body;     // BODY[<section>]<0> (any other BODY[...] item)
  Node bodyStructure;   // BODYSTRUCTURE
  bool hasBodyStructure = false;
  std::string thread;   // X-GM-THRID: Gmail's conversation id (digits), "" if not asked for
};
bool parseFetch(const std::string& response, Fetch& out);

// The part of a message to read: the first text/plain that isn't an attachment,
// else the first text/html. section is the IMAP part number ("1", "1.2", ...).
struct TextPart {
  std::string section, subtype, encoding, charset;
  uint32_t size = 0;
  bool html = false;
};
bool findTextPart(const Node& bodyStructure, TextPart& out);

// "* SEARCH 4 9 12" -> {4, 9, 12}. False if the line isn't a SEARCH response.
bool parseSearch(const std::string& line, std::vector<uint32_t>& out);

// '* LIST (\HasNoChildren \Drafts) "/" "[Gmail]/Drafts"' with flag "\Drafts" -> name
// "[Gmail]/Drafts" (as the server spells it, ready to quote back). False otherwise.
bool parseListFlag(const std::string& line, const char* flag, std::string& name);

// "a5 OK [APPENDUID 38505 3955] APPEND completed" -> 38505, 3955
bool parseAppendUid(const std::string& line, uint32_t& uidValidity, uint32_t& uid);

}  // namespace imap
