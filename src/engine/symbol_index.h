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

// The same read for a caller that resolved no repository (file_content answering a
// path-only call): keyed on the path alone, exactly as the query it replaces.
// A tombstoned record still never answers.
std::vector<SymbolRegion> list_file_symbol_regions_by_path(knowledge_store::KnowledgeStore& store,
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
// `limit` is pushed down into the SQL (LIMIT ?) so a broad match on a large repo
// cannot hand the caller an unbounded vector; the default mirrors the files-query
// cap used by repository_search. `limit <= 0` means no cap.
std::vector<std::string> search_symbols(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                                        const std::string& name,
                                        const std::string& symbol_type = "",
                                        const std::string& scope_dir = "",
                                        const std::string& file_type = "",
                                        int limit = 500);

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

// MCP-04: the documented symbol reference. An agent never needs an opaque id —
// the identity is the file plus the symbol's qualified spelling and parser type,
// carried by every tool that reads or writes per-symbol knowledge:
//   file_path + qualified_name + symbol_type, versioned by body_hash.
// symbol_id (AUTOINCREMENT) is never an identity: index_snapshot() deletes and
// recreates every symbol row on each re-index (SUM-01).
struct SymbolRef {
    std::string file_path;
    std::string qualified_name;
    std::string symbol_type;
    long long start_line = 0;
    long long end_line = 0;
    std::string body_hash;          // empty when the live row predates SUM-01
    bool body_hash_verified = false;
    std::string signature;          // symbols.signature, when the parser recorded one
};

SymbolRef symbol_ref_from_region(const SymbolRegion& region);

// MCP-03: 'source di un simbolo o intervallo'. The exact body of ONE symbol in
// ONE file, selected through the composite identity above, read through the same
// hash-proves-freshness policy the per-symbol summaries use (IDX-03/IDX-04):
// nothing is ever assumed from a timestamp.
//
// `query` is the qualified_name ('cache::reset_cache', 'Config.init') or the bare
// name when that is unambiguous; `symbol_type` narrows an otherwise ambiguous
// match. Several matches mean ambiguity: the candidates are listed and NO guess
// is made (PAR-02/PAR-03 discipline, as find_symbol_regions documents).
//
// `body` comes from the one buffer read for this call, and `body_hash` is the
// SHA-256 of exactly that buffer's slice [start_line..end_line]; a post-SUM-01
// row is answered without touching the disk because its stored hash already
// binds the region to the indexed bytes.
//
// Two independent questions, answered apart because they have different fixes:
//   * does a LIVE index record exist for this file (files.is_deleted = 0)? Every
//     symbol query here filters tombstoned records, so without this fact 'this
//     file was deleted' would read as 'no symbol with that name'.
//   * is the file indexable at all? A file whose extension maps to no parser
//     (or a text/binary file outside the indexed set) never has a record by
//     nature: that is not a staleness an index call could recover from.
struct SymbolFileIndex {
    bool has_live_record = false;
    bool indexable = true;  // false: nothing to re-index here, and nothing is stale
    std::string language;   // recorded language of the live record ('' when none)
};

SymbolFileIndex inspect_file_index(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                                   const std::string& file_path);

// The reason a request cannot be answered. The values are deliberately not
// strings here: the MCP layer maps them onto the documented status names the
// per-symbol tools already publish (summary_store::symbol_status), so one call
// site owns that vocabulary and the engine below cannot invent a fourth spelling.
// A failed store read is never reported as 'not indexed' (DB-01).
enum class SymbolStaleness {
    none = 0,           // ok: body describes the live indexed bytes
    file_index_stale,   // an indexable file whose index no longer matches the bytes on disk
    file_unindexable,   // the file's type is not part of the index: nothing to re-index
    symbol_not_indexed, // the file is indexed; no live symbol matches the query
    file_not_indexed,   // indexable, but no live record yet: re-index it
    read_failed,        // the file could not be read (or the store read failed)
    ambiguous,          // several symbols match: candidates list them
};

struct SymbolSource {
    bool ok = false;
    SymbolStaleness staleness = SymbolStaleness::none;
    SymbolRef ref;
    std::string name;
    std::string scope;                   // SymbolRegion::scope: the enclosing symbol
    std::string match_type;              // exact_qualified | exact_name
    std::string body;
    std::vector<SymbolRegion> candidates; // filled when the query matched several symbols
};

SymbolSource read_symbol_source(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                                const std::string& file_path, const std::string& query,
                                const std::string& symbol_type = "");

}
