// Sending one reply through Gmail's SMTP server (smtp.gmail.com:465, TLS,
// AUTH PLAIN with the app password). Used only by the Send button on a reply
// draft, after a second "Yes, send" press. The helpers are plain C++, tested on the PC.
#pragma once
#include <string>

namespace smtp {

// The AUTH PLAIN argument: base64("\0user\0pass").
std::string authPlain(const std::string& user, const std::string& pass);

// The message as DATA: CRLF line ends, lines starting with "." doubled,
// ending in CRLF (the caller adds ".\r\n").
std::string dotStuff(const std::string& msg);

// One reply line. True when it is the last line of a reply ("250 ok", not
// "250-..."); code is then its 3-digit code. False for a continuation line.
bool replyDone(const std::string& line, int& code);

#ifdef ARDUINO
// Send msg from `user` to `to`. err says what went wrong (never the password).
bool send(const std::string& user, const std::string& pass, const std::string& to, const std::string& msg,
          std::string& err);
#endif

}  // namespace smtp
