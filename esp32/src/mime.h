// Mail header decoding and small text helpers.
// Plain C++ (no Arduino), so it's tested on the PC: see hosttest/.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string>

namespace mime {

// Bytes in `charset` -> UTF-8. Knows UTF-8/ASCII, ISO-8859-7, Windows-1253,
// ISO-8859-1 and Windows-1252; anything else is treated as UTF-8. Invalid bytes
// become U+FFFD, so the result is always valid UTF-8.
std::string toUtf8(const std::string& bytes, const std::string& charset);

// Append code point cp as UTF-8.
void appendUtf8(std::string& out, uint32_t cp);

// Replace invalid UTF-8 sequences with U+FFFD.
std::string sanitizeUtf8(const std::string& in);

// Decode a raw header value: unfold lines, decode RFC 2047 words
// (=?UTF-8?B?...?=, =?iso-8859-7?Q?...?=), and flatten to one clean line
// (control characters become spaces), so it can't break the USB protocol.
std::string decodeHeader(const std::string& raw);

// The raw value of header `name` (case-insensitive) in a header block,
// including continuation lines. Empty if absent.
std::string headerField(const std::string& block, const char* name);

// Split a From: value into a decoded display name and the address.
void parseAddress(const std::string& raw, std::string& name, std::string& addr);

bool base64Decode(const std::string& in, std::string& out);
std::string qDecode(const std::string& in);

// JSON string body (no surrounding quotes).
std::string jsonEscape(const std::string& s);

// Cut to at most maxBytes without splitting a UTF-8 character.
std::string truncateUtf8(const std::string& s, size_t maxBytes);

// "john@gmail.com" -> "j***@gmail.com"
std::string maskEmail(const std::string& addr);

}  // namespace mime
