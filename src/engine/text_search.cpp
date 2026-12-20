#include "text_search.h"

namespace text_search {

std::string literal_trigram_query(const std::string& text) {
    std::string query;
    query.reserve(text.size() + 2);
    query.push_back('"');
    for (char ch : text) {
        query.push_back(ch);
        if (ch == '"') query.push_back('"');
    }
    query.push_back('"');
    return query;
}

bool can_use_trigram(const knowledge_store::KnowledgeStore& store,
                     const std::string& text) {
    if (!store.supports_fts_trigram() || text.empty()) return false;
    size_t codepoints = 0;
    for (unsigned char ch : text) {
        if ((ch & 0xC0) != 0x80 && ++codepoints == 3) return true;
    }
    return false;
}

} // namespace text_search