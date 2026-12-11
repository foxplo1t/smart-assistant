// News from the department's website (www.ict.ihu.gr), read by the board.
//
//   - Posts: every 30 minutes the board asks the site's WordPress API for the
//     posts changed most recently. A new post, or an edit to one (the timetable
//     post is updated in place with a new PDF), is posted on Discord and goes
//     through the same calendar check as a university email (school.cpp), with
//     the PDF it links to when it looks like a timetable. Nothing changes in
//     the calendar without Apply.
//   - Exams: every 6 hours the board reads the exam-period page, which carries
//     every exam as data. For the subjects you listed (setting "exams",
//     "Subject A;Subject B"), each upcoming exam of your programme (ΠΣ
//     Πανεπιστημίου) becomes an "add" with Apply / Skip; a later change of its
//     date moves the event you applied.
//
// Everything outside the ARDUINO block is plain C++, tested on the PC.
#pragma once
#include <stdint.h>

#include <string>
#include <vector>

#include "cal.h"

namespace news {

// ---- posts ----
struct Post {
  long id = 0;
  std::string date, modified;  // "2026-11-03T10:39:46" (UTC)
  std::string link, title, excerpt;  // title and excerpt as plain text
};
// The API's list of posts (newest change first). False if it isn't one.
bool parsePosts(const std::string& json, std::vector<Post>& out);
// When a post last changed: its last edit, or its publication if later (a scheduled post).
const std::string& changedAt(const Post& p);
// content.rendered of one post, from /wp-json/wp/v2/posts/<id>?_fields=content.
bool parseContent(const std::string& json, std::string& html);

// HTML as plain text: tags gone (paragraphs and line breaks kept as new lines),
// entities decoded, spaces tidied, at most maxBytes.
std::string htmlText(const std::string& html, size_t maxBytes);
// A short preview of a post for its Discord card: one paragraph, without the title repeated at the
// start or WordPress's "[…]", ended at a full sentence (or a word, with "…") within maxBytes.
std::string preview(const std::string& text, const std::string& title, size_t maxBytes);
// The PDF links in a post that are on the department site (at most 2).
std::vector<std::string> pdfLinks(const std::string& html);
// Does the post look like it changes the timetable (so its PDF is worth reading)?
bool aboutTimetable(const std::string& title, const std::string& text);
// 32-bit FNV-1a, to tell whether a post's text changed.
uint32_t hashOf(const std::string& s);

// ---- exams ----
struct Exam {
  std::string subject, desc, semester;
  long long start = 0, end = 0;
};
// Cuts the `var evts = [...]` array out of the exam page as it streams in.
class EvtsFilter : public cal::StreamFilter {
 public:
  void feed(const char* data, size_t n, std::string& out) override;
  void finish(std::string& out) override;
 private:
  std::string pend_;
  int phase_ = 0;  // 0 looking for the start, 1 inside the array, 2 done
};
bool parseExams(const std::string& evtsJson, std::vector<Exam>& out);
// "2026-01-19T09:00:00+02:00" as a time; 0 if it isn't one.
long long isoTime(const std::string& s);
// The subjects in the setting, trimmed.
std::vector<std::string> subjectsOf(const std::string& setting);
// One of yours: a listed subject, and your programme (or no programme named).
bool wanted(const Exam& e, const std::vector<std::string>& subjects);
// The rooms part of the description: "(ΠΣ ...)  ΣΤΕΦ (302,301)" -> "ΣΤΕΦ (302,301)".
std::string examRoom(const std::string& desc);

#ifdef ARDUINO
// Relay task: one step (a poll when one is due).
void tick(void (*freeLink)());
// Poll both now (NEWS POLL over USB).
void requestPoll();
// Run the calendar check on one post now, as if it were new (NEWS CHECK <id>).
void requestCheck(long id);
// Posts seen in the last `hours`, for the morning briefing: "New: title" / "Updated: title".
std::vector<std::string> recent(int hours);
// {"evt":"news",...}: the posts seen lately and the exams found.
std::string listJson();
// Extra STATUS fields: ,"news":{...}
std::string statusFields();
#endif

}  // namespace news
