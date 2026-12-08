#include "claude_api.h"

#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>

#include <algorithm>
#include <mutex>

#include "certs.h"

namespace claude {

static std::mutex mu;

static const size_t REPLY_MAX = 256 * 1024;  // far above any answer the board asks for

// Collects the reply straight into the caller's string: one buffer, sized up front when the length
// is known, instead of an Arduino String copied into a std::string (twice the memory at the peak).
class Sink : public Stream {
 public:
  explicit Sink(std::string& s) : out(s) {}
  size_t write(uint8_t b) override { return write(&b, 1); }
  size_t write(const uint8_t* b, size_t n) override {
    if (out.size() + n > REPLY_MAX) return 0;
    out.append((const char*)b, n);
    return n;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}

 private:
  std::string& out;
};

std::mutex& lock() { return mu; }

int post(const std::string& apiKey, const std::string& body, std::string& reply, uint32_t timeoutMs,
         std::string& netErr) {
  std::lock_guard<std::mutex> lock(mu);
  reply.clear();
  netErr.clear();
  WiFiClientSecure tls;
  tls.setCACert(TRUSTED_ROOTS);
  tls.setHandshakeTimeout(20);
  HTTPClient http;
  http.setTimeout((uint16_t)std::min<uint32_t>(timeoutMs, 65000));  // time allowed between bytes
  http.setConnectTimeout(15000);
  if (!http.begin(tls, "https://api.anthropic.com/v1/messages")) {
    netErr = "could not start the request";
    return -1;
  }
  http.addHeader("content-type", "application/json");
  http.addHeader("x-api-key", apiKey.c_str());
  http.addHeader("anthropic-version", "2026-10-21");
  int code = http.POST((uint8_t*)body.data(), body.size());
  if (code > 0) {
    int size = http.getSize();
    if (size > 0 && (size_t)size <= REPLY_MAX) reply.reserve(size);
    Sink sink(reply);
    int got = http.writeToStream(&sink);
    if (got < 0 && reply.empty()) netErr = http.errorToString(got).c_str();
  } else {
    netErr = http.errorToString(code).c_str();
  }
  http.end();
  return code;
}

}  // namespace claude
