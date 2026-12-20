#pragma once

#include "knowledge_store.h"

#include <string>

namespace text_search {

// SQLite FTS5 trigram MATCH treats its input as a query language. Quoting the
// literal protects punctuation and operators while retaining substring
// matching for user-provided search text.
std::string literal_trigram_query(const std::string& text);

// FTS5 trigram needs at least three Unicode code points; short queries and
// SQLite builds without the tokenizer stay on the existing LIKE path.
bool can_use_trigram(const knowledge_store::KnowledgeStore& store,
                     const std::string& text);

} // namespace text_search