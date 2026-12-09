// Sorting one email: code-only filters, the VIP list, and the Haiku 5.5 call.
// Everything except classify() is plain C++ and tested on the PC.
#pragma once
#include <stdint.h>

#include <string>

namespace sorter {

// Categories Haiku chooses from. Code adds "bulk" (filtered without AI) and
// "unsorted" (no API key, or the call failed).
extern const char* const CATEGORIES[5];  // urgent, needs_reply, task, fyi, noise

struct Email {
  std::string fromName, fromAddr, subject, date, text;
  bool excerpt = false;  // text is only the beginning of the email
};

struct Result {
  std::string category = "unsorted", summary, lang, by = "none", note;
  long tokIn = 0, tokOut = 0;
  bool ok = false;          // Haiku answered with a valid category
  bool calendar = false;    // it holds a dated event, booking or deadline (or moves/cancels one)
  bool job = false;         // a job or paid-work offer, a recruiter, or news on an application
  bool debt = false;        // about a debt, loan, guarantee or legal claim that may concern them
  bool keyRejected = false; // 401/403: stop calling until the key changes
  bool retryable = false;   // rate limit, overload, network
};

// Code-only filter on the fetched headers (List-Id, Precedence) plus Gmail's own
// Promotions/Social tabs. A List-Unsubscribe header alone still goes to Haiku. Returns a reason, or "" to ask Haiku.
std::string prefilter(const std::string& headers, bool gmailPromoOrSocial);

// VIP list: entries separated by commas or new lines. "name@x.com" matches the
// address, "@x.com" the domain, anything else a part of the sender's name.
bool isVip(const std::string& vipList, const std::string& name, const std::string& addr);

// The Messages API request body for Haiku 5.5.
std::string buildRequest(const Email& e);

// Read the API reply. status < 0 means the request never completed.
Result parseResponse(int status, const std::string& body);

#ifdef ARDUINO
// One HTTPS call to api.anthropic.com (one retry on rate limit / overload).
Result classify(const std::string& apiKey, const Email& e);
#endif

}  // namespace sorter
