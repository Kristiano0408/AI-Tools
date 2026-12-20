#pragma once

// A thread-local cache of tree-sitter parsers.
//
// Creating a TSParser per file was the shape every parser used; on the
// parallel indexing pipeline the same parser is reused across thousands of
// files, so the allocation is hoisted out of the per-file path. One parser
// per thread per language, reused for every parse on that thread:
//
//     TSParser* p = parser::thread_parser(tree_sitter_cpp());
//     if (!p) return degraded;
//     TSTree* t = ts_parser_parse_string(p, nullptr, src, len);
//
// The TSLanguage pointers of the static grammars are read-only and safe to
// share across threads; only the TSParser state is thread-local.

#include <tree_sitter/api.h>

namespace parser {

// The calling thread's parser configured for `language`, or nullptr when the
// language ABI does not match (the caller degrades gracefully, exactly as a
// failed ts_parser_set_language used to). The parser is reused across calls
// on this thread; its tree input is reset by every ts_parser_parse_string.
TSParser* thread_parser(const TSLanguage* language);

} // namespace parser
