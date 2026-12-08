#include "smtp.h"

#include <ctype.h>

#include "writer.h"

#ifdef ARDUINO
#include <Arduino.h>
#include <WiFiClientSecure.h>

#include "certs.h"
#endif

namespace smtp {

std::string authPlain(const std::string& user, const std::string& pass) {
  return writer::base64Encode(std::string(1, '\0') + user + std::string(1, '\0') + pass);
}

std::string dotStuff(const std::string& msg) {
  std::string out;
  out.reserve(msg.size() + 64);
  bool lineStart = true;
  for (size_t i = 0; i < msg.size(); i++) {
    char c = msg[i];
    if (c == '\r') continue;
    if (c == '\n') {
      out += "\r\n";
      lineStart = true;
      continue;
    }
    if (lineStart && c == '.') out += '.';
    out += c;
    lineStart = false;
  }
  if (!lineStart) out += "\r\n";
  return out;
}

bool replyDone(const std::string& line, int& code) {
  if (line.size() < 3 || !isdigit((unsigned char)line[0]) || !isdigit((unsigned char)line[1]) ||
      !isdigit((unsigned char)line[2]))
    return false;
  if (line.size() > 3 && line[3] == '-') return false;
  code = (line[0] - '0') * 100 + (line[1] - '0') * 10 + (line[2] - '0');
  return true;
}

#ifdef ARDUINO
static const uint32_t TIMEOUT_MS = 30000;

// Read one whole reply; returns its code, or -1 if the connection failed.
static int readReply(WiFiClientSecure& tls, std::string& last) {
  std::string line;
  uint32_t start = millis();
  for (;;) {
    while (tls.available() > 0) {
      int c = tls.read();
      if (c < 0) break;
      if (c == '\n') {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        int code;
        if (replyDone(line, code)) {
          last = line.substr(0, 120);
          return code;
        }
        line.clear();
      } else if (line.size() < 1000) {
        line += (char)c;
      }
    }
    if (!tls.connected() || millis() - start > TIMEOUT_MS) return -1;
    delay(10);
  }
}

bool send(const std::string& user, const std::string& pass, const std::string& to, const std::string& msg,
          std::string& err) {
  WiFiClientSecure tls;
  tls.setCACert(TRUSTED_ROOTS);
  tls.setHandshakeTimeout(20);
  if (!tls.connect("smtp.gmail.com", 465)) {
    err = "could not connect to Gmail's mail server";
    return false;
  }
  std::string last;
  auto step = [&](const std::string& cmd, int want, const char* what) -> bool {
    if (!cmd.empty() && tls.write((const uint8_t*)cmd.data(), cmd.size()) != cmd.size()) {
      err = std::string("connection lost (") + what + ")";
      return false;
    }
    int code = readReply(tls, last);
    if (code / 100 == want / 100) return true;
    err = code < 0 ? std::string("no answer from Gmail (") + what + ")"
                   : std::string("Gmail said no (") + what + "): " + last;
    return false;
  };
  bool ok = step("", 220, "greeting") && step("EHLO mail-board\r\n", 250, "hello") &&
            step("AUTH PLAIN " + authPlain(user, pass) + "\r\n", 235, "login") &&
            step("MAIL FROM:<" + user + ">\r\n", 250, "sender") && step("RCPT TO:<" + to + ">\r\n", 250, "recipient") &&
            step("DATA\r\n", 354, "data") && step(dotStuff(msg) + ".\r\n", 250, "message");
  if (ok) {
    const char* quit = "QUIT\r\n";
    tls.write((const uint8_t*)quit, 6);
  }
  tls.stop();
  return ok;
}
#endif

}  // namespace smtp
