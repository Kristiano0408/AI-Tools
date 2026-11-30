#pragma once

#include "knowledge_store.h"
#include <string>
#include <vector>

namespace symbol_index {

// One live symbol row with the facts a per-symbol artifact (a summary, the
// future symbol identity of MCP-04) needs in order to key on it and verify
// it (SUM-01). Sourced only from live file records (is_deleted = 0).
struct SymbolRegion {
    long long file_id = 0;
    std::string file_path;
    std::string name;
    std::string qualified_name; // symbols.qualified_name; = name at top level
    std::string symbol_type;
    std::string scope;
    long long start_line = 0;
    long long end_line = 0;
    bool has_body_hash = false; // false: legacy row predating SUM-01
    std::string body_hash;
    std::string file_content_hash; // files.content_hash of the owning record
    std::string signature;         // symbols.signature, when the parser recorded one
};

// Live symbols of one file, ordered by their position in the file.
std::vector<SymbolRegion> list_file_symbol_regions(knowledge_store::KnowledgeStore& store,
                                                   const std::string& repo_id,
                                                   const std::string& file_path);

// Resolve one symbol inside one file (SUM-01: never a LIKE guess, PAR-03).
// A query matching a qualified_name exactly ('cache::reset_cache',
// 'Config.init') picks that symbol; otherwise the query is compared with the
// bare name, so the qualified part may be omitted ('reset_cache' resolves
// 'cache::reset_cache' when unambiguous). An empty query lists everything.
// More than one result means ambiguity: the caller must report the candidates
// instead of silently picking one. When symbol_type is non-empty it filters
// the candidates (overload/same-name disambiguation).
std::vector<SymbolRegion> find_symbol_regions(knowledge_store::KnowledgeStore& store,
                                              const std::string& repo_id,
                                              const std::string& file_path,
                                              const std::string& query,
                                              const std::string& symbol_type = "");

// Search symbols by name. MCP-01: `symbol_type`, `scope_dir` and `file_type` are
// the same filters the repository_search schema declares for files, so a filter
// cannot honouredly narrow the file list while the symbol list in the same call
// ignores it. Empty disables one. `scope_dir` is a directory prefix (as produced
// by guarded_path). Results show the qualified name when it differs from the bare
// name (MCP-04 groundwork: that is the string to pass to symbol_summary to select
// the symbol unambiguously).
std::vector<std::string> search_symbols(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                                        const std::string& name,
                                        const std::string& symbol_type = "",
                                        const std::string& scope_dir = "",
                                        const std::string& file_type = "");

// Get symbols in a file
std::vector<std::string> get_file_symbols(knowledge_store::KnowledgeStore& store, const std::string& repo_id, const std::string& file_path);

// MCP-02: the documented pattern semantics of symbol_search. Tiers are ordered
// strongest first; a query is resolved at the strongest tier that matches
// anything, so an exact hit never competes with partial ones.
enum class SymbolMatchTier { exact_qualified = 0, exact_name = 1, substring = 2 };

// How strongly a query matches one region, in the documented tier order.
SymbolMatchTier symbol_region_match_tier(const std::string& query, const SymbolRegion& region);

// How a tier is named in a tool envelope: 'exact_qualified' (the query matched a
// qualified_name), 'exact_name' (matched a bare name), 'substring' (matched part
// of a name, either column): a resolution this weak is a hint, not a fact — the
// description and the envelope must both say so (PAR-03: never present an
// approximate match as a certain one).
const char* symbol_match_tier_name(SymbolMatchTier tier);

// Live symbols matching a query across a repository, resolved through the tier
// order above, optionally narrowed to one symbol type. Returns every symbol of
// the winning tier: symbol_search is a search, so several hits are listed (with
// their confidence) rather than one being guessed. Only find_symbol_regions,
// which keys a stored artifact to ONE symbol, must refuse to pick.
std::vector<SymbolRegion> query_symbol_details(knowledge_store::KnowledgeStore& store,
                                              const std::string& repo_id,
                                              const std::string& query,
                                              const std::string& symbol_type = "");

// The text block symbol_search has always returned for one symbol: name (type),
// signature, file with line range, scope. Kept as strings on purpose (decision:
// do not change the shape of existing search results); the caller adds the tier.
std::vector<std::string> format_symbol_details(const std::vector<SymbolRegion>& regions);

}
