# Model usage and cost

This document lists every call the system makes to the Claude API, how each one is bounded, and the result of a token-cost review carried out before publication.

## Budget controls

| Control | Where | Value |
|---|---|---|
| Separate API key in its own workspace | Anthropic Console | Monthly spending limit, revocable on its own |
| Daily cap in firmware | `esp32/src/budget.cpp` | $0.50 per day by default (`AI_DAILY_CAP`), stored in flash so a restart does not reset it |
| Pause switch | Discord `/pause`, `/resume` | Stops all model calls immediately |
| One call at a time | `esp32/src/claude_api.cpp` | A lock serializes every request, so a bug cannot fan out parallel calls |

Every call's token usage is read from the API response and charged against the daily meter. When the cap is reached, sorting, drafts and Sonnet summaries stop until local midnight and Discord gets a single notice; the code-built fallbacks (plain digest, plain briefing) keep working.

Observed spend on a typical day during development was about $0.10, a fifth of the cap.

## Every model call

| Job | Model | Thinking | Effort | Output cap | Input bounds | When it runs |
|---|---|---|---|---|---|---|
| Sort an email | Haiku 5.5 | Off | low | 400 | 6 KB of cleaned text | Each new email that passes the code prefilter |
| Reply draft | Sonnet 5.5 | Off | medium | 2,000 | Email text; 3 earlier thread messages (1.2 KB each, 4 KB total); 4 past emails with the sender (700 chars each); about-me notes only for known correspondents | Emails sorted as needing a reply, or on request |
| Digest | Sonnet 5.5 | Off | low | 1,000 | One line per email | 09:00 and 18:00; skipped when it would contain only newsletters and noise |
| Morning briefing | Sonnet 5.5 | Off | low | 1,600 | Today's and tomorrow's events, pending mail, weather | Once per day |
| Calendar check | Sonnet 5.5 | Off | medium | 1,500 | 6 KB of text; up to 80 calendar events | University emails, new or edited department posts, emails Haiku flagged as holding a date |
| Calendar check with timetable PDF | Sonnet 5.5 | Adaptive | medium | 16,000 | The post plus its linked PDF | Only timetable posts that link a PDF |
| About-me profile | Sonnet 5.5 | Adaptive | default | 16,000 | Last 150 sent emails | Manually, on the PC, once |

All board calls use structured outputs (`output_config.format` with a JSON schema), so a response never needs a retry for being malformed, and no call uses tools.

## Cost review

The review followed a fixed order: free wins first (prompt caching, input hygiene, output hygiene, batching), then trade-offs (effort, model choice), with "no change" as an acceptable outcome. The requirement was that output quality must not change.

### Already in place

- **Code before AI.** Newsletters, bulk mail, Gmail's Promotions and Social categories and muted senders never reach a model.
- **Smallest model that does the job.** Classification uses Haiku at low effort; Sonnet runs only where the output is read by people or changes the calendar.
- **Thinking off by default.** Thinking is enabled only for timetable PDFs, where testing showed the model missed a real change without it.
- **Bounded inputs.** Mail is fetched as the first 8 KB of the text part with HTML stripped; thread history and past emails are capped per message and in total.
- **Bounded outputs.** Every request has an explicit `max_tokens` sized to its schema.
- **No duplicate work.** Department posts are deduplicated by a content hash, so a re-saved post with unchanged text costs nothing; the briefing runs at most once per day; alarm repeats reuse the same briefing text instead of asking the model again; a digest with nothing worth reading is not generated.

### Levers considered and not applied

| Lever | Finding | Decision |
|---|---|---|
| Prompt caching | Calls are spaced minutes to hours apart, well beyond the cache lifetime. A cache write costs more than an uncached read, so caching would pay the write premium without later reads. | Not applied: it would raise cost |
| Batch API | Alerts, drafts and calendar proposals are time-sensitive; the digest and briefing are a single call each. | Not applied: latency matters more than the discount |
| Lower effort or a smaller model for drafts and calendar checks | Would reduce cost but could change output quality. | Not applied: a quality trade-off, outside the scope of this review |

### Proposal for a future change

- **Collapse weekly classes in the calendar-check context.** The check lists individual occurrences, so a weekly timetable fills the 80-event limit within about five weeks. Sending each recurring class as one line ("every Monday 10:00 to 12:00 until 8 January") would cut input tokens and also let the model see the whole term. This changes how the model refers to specific occurrences, so it needs an evaluation on past announcements before it is adopted.

### Conclusion

No code changes were made. The configuration was already close to the minimum for the quality required, and the remaining levers either increase cost at this traffic level or trade quality for savings.
