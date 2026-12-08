// SHA-256 and HMAC-SHA256 (FIPS 180-4, RFC 2104). Plain C++, tested on the PC.
#pragma once
#include <string>

namespace crypto {

std::string sha256(const std::string& data);                              // 32 raw bytes
std::string hmacSha256(const std::string& key, const std::string& msg);   // 32 raw bytes
std::string toHex(const std::string& bytes);                              // lowercase

}  // namespace crypto
