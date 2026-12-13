// Sonnet 5.5 jobs: reply drafts, the twice-daily summary and the morning briefing. Also builds the
// reply email that is saved in Gmail Drafts (the board never sends mail).
// Everything except the two HTTPS calls is plain C++, tested on the PC.
#pragma once
#include <stdint.h>
#include <time.h>

#include <string>
#include <vector>

#include "json_lite.h"
#include "relay_proto.h"

namespace writer {

// The email being answered, as fetched from Gmail.
struct Original {
  std::string fromName, fromAddr, replyTo, subject, date, messageId, references, text;
  bool excerpt = false;  // text is only the beginning of the email
  std::string thread;    // Gmail's conversation id (X-GM-THRID), "" if unknown
  // Earlier messages of the same conversation, oldest first, already cut short
  // (formatHistory). Context for Sonnet; may be empty.
  std::string history;
  // Earlier emails with the same person from other conversations (formatHistory). May be empty.
  std::string past;
};

// One earlier message of a conversation, for Original::history.
struct Earlier {
  std::string fromName, fromAddr, date, text;
  bool mine = false;  // sent by the person themself
};

struct Draft {
  std::string body, lang, note;
  long tokIn = 0, tokOut = 0;
  bool ok = false;
  bool keyRejected = false;  // 401/403
  bool retryable = false;    // rate limit, overload, network
};

// ---- drafts ---------------------------------------------------------------------

// Messages API request for a reply draft. style: the person's standing notes on
// how they write (may be empty). notes: what they asked for this one reply, from
// a Discord text box or the PC (may be empty).
// profile: the person's "about me" notes (ABOUT_ME.md on the PC), may be empty.
std::string draftRequest(const Original& o, const std::string& style, const std::string& notes,
                         const std::string& profile = "");
Draft parseDraft(int status, const std::string& body);
// Earlier messages -> the <earlier> block: oldest first, each cut to perMessage
// bytes, at most `total` bytes in all (the newest are kept).
std::string formatHistory(const std::vector<Earlier>& msgs, size_t perMessage = 1200, size_t total = 4000);

// ---- summary --------------------------------------------------------------------

// Request for the summary lines of the emails worth a look (bulk and noise are
// left out; code writes the count line). when: "09:00" or "18:00".
std::string summaryRequest(const std::vector<relayproto::DigestItem>& items, const std::string& when);
// Sets lines (at most maxLines). False with a note if the reply can't be used.
bool parseSummary(int status, const std::string& body, size_t maxLines, std::vector<std::string>& lines,
                  long& tokIn, long& tokOut, std::string& note);

// ---- morning briefing -------------------------------------------------------------

// For other modules (school.cpp): a Sonnet 5.5 request with a JSON-schema answer, and its reply
// (false with note on any problem). untrusted() keeps email text from faking the prompt's tags;
// cleanLine() makes one clean line of at most maxBytes.
std::string jsonRequest(const char* system, const std::string& user, const char* schema, const char* effort,
                        int maxTokens);
// The same with PDF documents (https links) put before the text; the API fetches them itself.
// With documents, thinking is on (maxTokens covers it).
std::string jsonRequest(const char* system, const std::string& user, const std::vector<std::string>& pdfUrls,
                        const char* schema, const char* effort, int maxTokens);
// The same, with Anthropic's web_fetch tool: Sonnet may open up to maxFetches pages (from links in
// the text), each cut to maxPageTokens. The fetch runs on Anthropic's side, not on the board.
std::string jsonRequestFetch(const char* system, const std::string& user, const char* schema, const char* effort,
                             int maxTokens, int maxFetches, int maxPageTokens);
bool readJson(int status, const std::string& body, json::Value& out, long& tokIn, long& tokOut, std::string& note);
std::string untrusted(const std::string& s);
std::string cleanLine(const std::string& s, size_t maxBytes);

struct Briefing {
  std::string day;                          // "Tuesday 8 December"
  std::string weather;                      // cal::weatherLine, may be empty
  std::vector<std::string> today, tomorrow;  // cal::dayLines
  std::vector<relayproto::DigestItem> mail;  // since the last evening summary
  std::vector<std::string> news;             // department-site posts since yesterday ("New: title")
};
// Request for the briefing lines (read with parseSummary) and the Greek text for the Echo (spokenOf).
std::string briefingRequest(const Briefing& b);
std::string spokenOf(int status, const std::string& body);
// The briefing built in code, when the AI is off or fails.
std::vector<std::string> briefingLines(const Briefing& b, size_t maxLines);

// ---- the reply email ------------------------------------------------------------

// Where the reply goes: Reply-To if it holds one plain address, else From.
// False if neither is a usable address.
bool replyAddress(const Original& o, std::string& to);
// Addresses that don't take replies (noreply@, mailer-daemon@, ...).
bool looksNoReply(const std::string& addr);
// "Re: " + subject, unless it already starts with Re:/RE:/ΑΠ:/Σχετ:.
std::string replySubject(const std::string& subject);
// Which conversation a reply belongs to, for "one draft per conversation" when
// Gmail's thread differs: the recipient plus the subject without Re:/Fwd:/ΑΠ:...
// prefixes, case and spacing. "" when either is missing.
std::string conversationKey(const std::string& to, const std::string& subject);

// The [placeholders] a draft left for you to fill in ("[day and time]"), at most 5.
// A draft with any can't be sent from Discord: it would go out with the brackets.
std::vector<std::string> blanks(const std::string& body);
// The References value for the reply: the original's References plus its
// Message-ID, only well-formed <ids>, at most 10.
std::string replyReferences(const std::string& references, const std::string& messageId);
// One clean <id>, or "" if the value isn't one.
std::string cleanMessageId(const std::string& v);
// Header text: as is when plain ASCII, else RFC 2047 =?UTF-8?B?...?= words.
std::string encodeWords(const std::string& s);
// Plain base64, one line.
std::string base64Encode(const std::string& bytes);
// Base64 in lines of 76 characters, each ended by CRLF.
std::string base64Lines(const std::string& bytes);
// RFC 5322 date in UTC: "Thu, 04 Dec 2026 16:05:09 +0000".
std::string rfcDate(time_t t);
// The saved draft with its Date header set to `now` (added if missing), for sending.
std::string refreshDate(const std::string& msg, time_t now);
// The whole draft message, CRLF line ends. me: the Gmail address. idToken:
// random text for the Message-ID. now <= 0 leaves out the Date header.
std::string buildReply(const std::string& me, const std::string& to, const Original& o, const std::string& body,
                       time_t now, const std::string& idToken);

// ---- cost -----------------------------------------------------------------------

// Millionths of a dollar for one call. Haiku 5.5: $0.10 / $0.50 per million
// tokens in / out; Sonnet 5.5: $2 / $10. Rounded up.
long costMicros(bool sonnet, long tokIn, long tokOut);
// "0.50" -> 500000. Empty or unusable -> fallback.
long parseDollars(const std::string& s, long fallback);
// 12345 -> "0.012"
std::string dollars(long micros);

// The day's spending. day is the local date as yyyymmdd; 0 means "time unknown"
// and never starts a new day.
struct Meter {
  long day = 0, spent = 0;
};
void charge(Meter& m, long today, long micros);
bool overCap(const Meter& m, long today, long capMicros);

#ifdef ARDUINO
Draft writeDraft(const std::string& apiKey, const Original& o, const std::string& style, const std::string& notes,
                 const std::string& profile = "");
bool writeBriefing(const std::string& apiKey, const Briefing& b, size_t maxLines, std::vector<std::string>& lines,
                   long& tokIn, long& tokOut, std::string& note, std::string* spoken = nullptr);
bool writeSummary(const std::string& apiKey, const std::vector<relayproto::DigestItem>& items, const std::string& when,
                  size_t maxLines, std::vector<std::string>& lines, long& tokIn, long& tokOut, std::string& note);
#endif

}  // namespace writer
