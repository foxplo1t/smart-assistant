// Email body -> short clean text for the sorter. Plain C++, tested on the PC.
#pragma once
#include <stddef.h>

#include <string>

namespace body {

// Quoted-printable (RFC 2045) -> bytes. Soft line breaks ("=\r\n") are removed.
std::string qpDecode(const std::string& in);

// Undo the transfer encoding ("BASE64", "QUOTED-PRINTABLE", else unchanged).
// Base64 that was cut short (partial fetch) is decoded up to the last full group.
std::string transferDecode(const std::string& raw, const std::string& encoding);

// Rough HTML -> text: drops tags, comments, <script> and <style>; block tags
// become line breaks; common entities are decoded.
std::string htmlToText(const std::string& html);

// Clean up: no quoted reply lines ("> ..."), no control characters, single
// spaces, at most one blank line in a row, trimmed. Cut to maxBytes (UTF-8 safe);
// cut is set if anything was dropped for length.
std::string tidy(const std::string& text, size_t maxBytes, bool& cut);

// All of the above for one fetched part.
std::string extract(const std::string& raw, const std::string& encoding, const std::string& charset, bool html,
                    size_t maxBytes, bool& cut);

}  // namespace body
