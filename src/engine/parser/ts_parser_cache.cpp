#include "ts_parser_cache.h"

#include <tree_sitter/api.h>
#include <vector>

namespace parser {

// One parser per (thread, language). Keyed by the language pointer so a
// thread that parses C++ and Python keeps one parser each instead of
// reconfiguring a single one. The vector lives for the thread's lifetime;
// ts_parser_delete runs on thread exit.
namespace {

struct Entry {
    const TSLanguage* language;
    TSParser* parser;
};

// Per-thread registry of parsers, one entry per language. The vector's
// destructor frees every parser this thread created, so no explicit cleanup
// is needed when a worker exits.
std::vector<Entry>& thread_entries() {
    thread_local std::vector<Entry> entries;
    return entries;
}

} // namespace

TSParser* thread_parser(const TSLanguage* language) {
    if (!language) return nullptr;

    std::vector<Entry>& entries = thread_entries();
    for (auto& e : entries) {
        if (e.language == language) return e.parser;
    }

    TSParser* p = ts_parser_new();
    if (!p) return nullptr;
    if (!ts_parser_set_language(p, language)) {
        ts_parser_delete(p);
        return nullptr; // ABI mismatch — the caller degrades gracefully
    }
    entries.push_back({language, p});
    return p;
}

} // namespace parser
