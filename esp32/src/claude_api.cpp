#include "claude_api.h"

#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>

#include <algorithm>
#include <mutex>

#include "certs.h"

namespace claude {

static std::mutex mu;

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
  if (code > 0)
    reply = std::string(http.getString().c_str());
  else
    netErr = http.errorToString(code).c_str();
  http.end();
  return code;
}

}  // namespace claude
