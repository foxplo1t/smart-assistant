// The board's daily cap on AI spending: $0.50 unless the ai_cap setting says
// otherwise. Once today's calls reach it, sorting, drafts and the Sonnet summary
// stop until local midnight, and Discord gets one notice. Kept in flash, so a
// restart doesn't reset it.
#pragma once
#include <string>

namespace budget {

// False once today's spending has reached the cap.
bool allowed();

// Count one API call (prices in writer::costMicros).
void add(bool sonnet, long tokIn, long tokOut);

// Extra STATUS fields: ,"ai_today_usd":"0.012","ai_cap_usd":"0.500"
std::string statusFields();

}  // namespace budget
