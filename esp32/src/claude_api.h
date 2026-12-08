// One HTTPS call to the Claude Messages API. Used by the sorter (Haiku) and the
// writer (Sonnet). Only one call runs at a time, so the mail loop and the relay
// task never hold two API connections at once (each TLS link costs ~40 KB of RAM).
#pragma once
#ifdef ARDUINO
#include <stdint.h>

#include <mutex>
#include <string>

namespace claude {

// POST body to /v1/messages. Returns the HTTP status, or < 0 when the request
// never completed (netErr then says why). reply holds the response body.
int post(const std::string& apiKey, const std::string& body, std::string& reply, uint32_t timeoutMs,
         std::string& netErr);

// The lock post() holds. Other one-off TLS work (sending a reply) takes it too.
std::mutex& lock();

}  // namespace claude
#endif
