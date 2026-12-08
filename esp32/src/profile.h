// The person's "about me" notes (ABOUT_ME.md on the PC), kept in the board's
// flash file system and given to Sonnet with every reply draft. Uploaded over
// USB only (esp profile), in base64 chunks, checked with SHA-256 at the end.
#pragma once
#include <stddef.h>

#include <string>

namespace profile {

static const size_t MAX_BYTES = 24 * 1024;  // about 6-8k tokens: roughly $0.015 more per draft

// Mount the file system (formats it the first time). Call once from setup().
void begin();

// The notes, or "" if there are none.
std::string load();
size_t size();

// Upload: begin(expected size), chunks of raw bytes, then finish with the
// hex SHA-256 of the whole file. False with why on any problem; the old notes
// stay until a finished upload replaces them.
bool uploadBegin(size_t bytes, std::string& why);
bool uploadChunk(const std::string& bytes, std::string& why);
bool uploadEnd(const std::string& sha256hex, std::string& why);
bool clear();

}  // namespace profile
