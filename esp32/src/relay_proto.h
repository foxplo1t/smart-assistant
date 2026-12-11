// The board's side of the Discord relay protocol (see relay/README.md):
// signatures, message bodies, the twice-daily summary, poll replies, and the
// muted-sender list. Plain C++, tested on the PC.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

namespace relayproto {

// hex HMAC-SHA256(secret, "<ts>\n<nonce>\n<endpoint>\n<body>")
std::string signature(const std::string& secret, const std::string& ts, const std::string& nonce,
                      const char* endpoint, const std::string& body);

struct Button {
  std::string id, label, style;
  std::string url = "";  // set: a link button that opens this https address (id and style unused)
};

// The rest of a Discord embed: the email's sender (author line with their
// picture), name/value fields, and a color (red, blue, green, orange, grey;
// empty = chosen by the relay from the message id).
struct Field {
  std::string name, value;
};
struct Extra {
  std::string senderName, senderEmail, color;
  std::vector<Field> fields;
  std::string quote = "";  // multi-line text shown as a quote under the lines (a reply draft)
  bool silent = false;     // posted without pinging you (summaries)
  std::string url = "";         // the title links here (https)
  std::string sourceName = "", sourceUrl = "";  // top line when it isn't an email (a website)
  std::string time = "";        // "2026-12-11T06:48:00Z": shown as the message's time instead of now
};

// send.php body. The relay escapes all text, so plain strings are fine here.
std::string sendBody(const std::string& id, const std::string& title, const std::vector<std::string>& lines,
                     const std::vector<Button>& buttons, const Extra& extra = Extra());

// send.php body that changes a message the board already sent (same id):
// new title, lines, buttons (empty = none) and color; the rest (sender,
// fields, quote) stays unless dropQuote. The relay edits it in place.
std::string editBody(const std::string& id, const std::string& title, const std::vector<std::string>& lines,
                     const std::vector<Button>& buttons, const std::string& color, bool dropQuote);

// One email remembered for the next summary.
struct DigestItem {
  std::string cat, from, subject, summary;
  bool drafted = false;  // a reply draft was saved in Gmail
  uint32_t uid = 0;
};

// Summary lines: a count line, then the emails worth a look (urgent, reply,
// task, fyi, unsorted) in that order; bulk and noise are only counted. At most
// maxLines email lines, then "...and N more". Empty if there were no emails.
std::vector<std::string> summaryLines(const std::vector<DigestItem>& items, size_t maxLines);
// Just the first line: "6 emails: 1 urgent, 2 to reply, ... (1 draft saved)".
std::string countLine(const std::vector<DigestItem>& items);
// "Newsletters/noise from: LinkedIn (4), Skroutz (2), Samsung and 3 more" ("" if none).
std::string quietLine(const std::vector<DigestItem>& items, size_t maxSenders = 4);
// False when every email is a newsletter or noise: such a summary isn't posted,
// the emails wait for the next one.
bool worthPosting(const std::vector<DigestItem>& items);

// ---- firmware updates (ota.cpp) ---------------------------------------------
// <relay>/fw/manifest.json, written and signed on the PC by `manage.py esp release`:
//   {"version":"0.7.1","size":1600000,"sha256":"<64 hex>","sig":"<128 hex>"}
// sig is Ed25519 (the key compiled into the firmware as FW_SIGN_PK) over
// manifestMessage(): the board installs only what that key signed.
struct Manifest {
  std::string version, sha256hex, sigHex;
  long size = 0;
};
bool parseManifest(const std::string& body, Manifest& m, std::string& why);
std::string manifestMessage(const Manifest& m);
// Compares "a.b.c" versions: <0, 0, >0. Anything unparsable counts as 0.0.0.
int compareVersions(const std::string& a, const std::string& b);
// Where the image is, from the version alone (never a name taken from the manifest).
std::string firmwarePath(const std::string& version);

// poll.php reply -> events. type "button" (id, msg), "text" (id, text), "command" (name).
// raw/sig/ts: the interaction exactly as Discord sent it (raw is base64-decoded
// here), with Discord's Ed25519 signature over ts + raw. The board trusts only
// what it reads from a verified raw (readInteraction), never the relay's fields.
struct Event {
  long seq = 0;
  std::string type, id, name, text;
  std::string raw, sig, ts;
  std::string interaction;  // Discord's interaction id, set by readInteraction
};
bool parsePoll(const std::string& body, std::vector<Event>& out);

// Standard base64 (padding optional). False on any other character.
bool base64Decode(const std::string& in, std::string& out);
// "a1b2..." -> bytes. False unless exactly 2*n hex digits.
bool hexDecode(const std::string& hex, std::string& out, size_t n);

// Fill ev.type/id/name/text/interaction from the Discord interaction JSON in
// ev.raw. False (with why) unless it is a button, text box or slash command
// from `ownerId` to application `appId`.
bool readInteraction(Event& ev, const std::string& appId, const std::string& ownerId, std::string& why);

// Comma-separated, lowercase address lists (muted senders).
bool listHas(const std::string& list, const std::string& addr);
std::string listAdd(const std::string& list, const std::string& addr);
std::string listRemove(const std::string& list, const std::string& addr);
std::vector<std::string> listItems(const std::string& list);

}  // namespace relayproto
