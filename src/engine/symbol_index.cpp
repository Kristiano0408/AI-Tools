#include "engine/symbol_index.h"

#include "engine/content_hasher.h"
#include "engine/parser.h"
#include "engine/text_search.h"
#include "utils/file_utils.h"
#include "utils/path_utils.h"
#include "utils/perf_metrics.h"

#include <sstream>

namespace symbol_index {

namespace {

const char* kRegionColumns =
    "SELECT s.file_id, f.path, s.name, s.qualified_name, s.symbol_type, s.scope, "
    "s.start_line, s.end_line, s.body_hash, f.content_hash, s.signature "
    "FROM symbols s JOIN files f ON f.file_id = s.file_id ";

SymbolRegion to_region(const std::vector<std::string>& row) {
    SymbolRegion r;
    if (row.size() < 10) return r;
    r.file_id = std::stoll(row[0]);
    r.file_path = row[1];
    r.name = row[2];
    r.qualified_name = row[3].empty() ? row[2] : row[3]; // pre-SUM-01 rows: name alone
    r.symbol_type = row[4];
    r.scope = row[5];
    r.start_line = std::stoll(row[6]);
    r.end_line = std::stoll(row[7]);
    r.has_body_hash = !row[8].empty();
    r.body_hash = row[8];
    r.file_content_hash = row[9];
    if (row.size() > 10) r.signature = row[10];
    return r;
}

} // namespace

SymbolFileIndex inspect_file_index(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                                   const std::string& file_path) {
    SymbolFileIndex info;
    if (repo_id.empty()) {
        // No repository resolved: nothing can be said about its index, and a
        // per-symbol tool requires one (the MCP layer refuses the call first).
        info.indexable = false;
        return info;
    }

    // The recorded language answers both questions at once. A live row exists only
    // for a file the index actually parsed, and only for an indexable extension:
    // index_snapshot() skips unsupported types before reading them, so a file with
    // no row and an unsupported extension is 'not part of the index', while a file
    // with a supported extension and no row is simply not indexed yet.
    auto rows = store.query(
        "SELECT language FROM files WHERE repo_id = ? AND path = ? AND is_deleted = 0 "
        "ORDER BY last_indexed_at DESC LIMIT 1",
        repo_id, file_path);
    if (store.last_query_failed()) {
        // DB-01: a failed read cannot certify either answer.
        info.indexable = false;
        return info;
    }
    if (!rows.empty() && !rows[0].empty()) {
        info.has_live_record = true;
        info.language = rows[0][0];
        return info;
    }

    const std::string language = parser::get_language_from_extension(path_utils::get_extension(file_path));
    if (language == "unknown") {
        info.indexable = false; // no parser owns this file: there is no record to look for
        return info;
    }
    return info; // indexable and currently unindexed: re-indexing is the fix
}

std::vector<SymbolRegion> list_file_symbol_regions(knowledge_store::KnowledgeStore& store,
                                                   const std::string& repo_id,
                                                   const std::string& file_path) {
    std::vector<SymbolRegion> out;
    auto rows = store.query(
        std::string(kRegionColumns) +
        "WHERE f.repo_id = ? AND f.path = ? AND f.is_deleted = 0 ORDER BY s.start_line, s.symbol_id",
        repo_id, file_path);
    if (store.last_query_failed()) return out; // DB-01: a failed read is not 'no symbols'
    for (const auto& row : rows) out.push_back(to_region(row));
    return out;
}

// Fallback for a caller that resolved no repository (file_content answering a
// path-only call): the same live-symbol read keyed on the path alone, exactly as
// the query this replaces always did. A tombstoned record still never answers.
std::vector<SymbolRegion> list_file_symbol_regions_by_path(knowledge_store::KnowledgeStore& store,
                                                            const std::string& file_path) {
    std::vector<SymbolRegion> out;
    auto rows = store.query(
        std::string(kRegionColumns) +
        "WHERE f.path = ? AND f.is_deleted = 0 ORDER BY s.start_line, s.symbol_id",
        file_path);
    if (store.last_query_failed()) return out; // DB-01: a failed read is not 'no symbols'
    for (const auto& row : rows) out.push_back(to_region(row));
    return out;
}

std::vector<SymbolRegion> find_symbol_regions(knowledge_store::KnowledgeStore& store,
                                              const std::string& repo_id,
                                              const std::string& file_path,
                                              const std::string& query,
                                              const std::string& symbol_type) {
    auto all = list_file_symbol_regions(store, repo_id, file_path);
    if (all.empty()) return all;

    std::vector<SymbolRegion> matches;
    for (const auto& r : all) {
        if (!query.empty() && r.qualified_name != query && r.name != query) continue;
        if (!symbol_type.empty() && r.symbol_type != symbol_type) continue;
        matches.push_back(r);
    }
    // Qualified spellings win: an exact qualified_name match must not compete
    // with a bare-name hit on a different symbol.
    std::vector<SymbolRegion> qualified;
    for (const auto& r : matches)
        if (!query.empty() && r.qualified_name == query) qualified.push_back(r);
    return qualified.empty() ? matches : qualified;
}

// MCP-01: the filters the `repository_search` schema declares are applied here
// instead of being read and discarded. An empty filter string disables that
// predicate, so existing three-argument call sites (tests, repository_search's
// unfiltered path) keep working unchanged.
std::vector<std::string> search_symbols(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                                        const std::string& name, const std::string& symbol_type,
                                        const std::string& scope_dir, const std::string& file_type,
                                        int limit) {
    std::vector<std::string> results;
    std::vector<std::string> params;
    std::string sql = "SELECT s.name, s.qualified_name, s.symbol_type, f.path, s.start_line FROM ";
    if (text_search::can_use_trigram(store, name)) {
        sql += "symbols_fts JOIN symbols s ON s.symbol_id = symbols_fts.rowid "
               "JOIN files f ON f.file_id = s.file_id WHERE symbols_fts MATCH ? AND ";
        params.push_back(text_search::literal_trigram_query(name));
    } else {
        sql += "symbols s JOIN files f ON f.file_id = s.file_id WHERE ";
    }
    sql += "f.repo_id = ? AND f.is_deleted = 0 AND ";
    params.push_back(repo_id);
    if (!text_search::can_use_trigram(store, name)) {
        sql += "(s.name LIKE ? OR s.qualified_name LIKE ?) AND ";
        params.push_back("%" + name + "%");
        params.push_back("%" + name + "%");
    }
    sql += "(? = '' OR s.symbol_type = ?) AND (? = '' OR f.path LIKE ?) "
           "AND (? = '' OR f.file_type = ?)";
    params.insert(params.end(), {symbol_type, symbol_type, scope_dir, scope_dir + "%",
                                 file_type, file_type});
    // Phase 3.2: LIMIT push-down. The cap goes into the SQL text, not the bind
    // list, because knowledge_store binds every parameter as text and SQLite
    // accepts a numeric literal in LIMIT. `limit <= 0` disables the cap.
    if (limit > 0) sql += " LIMIT " + std::to_string(limit);
    auto rows = store.query(sql, params);
    if (store.last_query_failed()) return results; // DB-01: a failed read is not 'no matches'
    for (const auto& row : rows) {
        // MCP-04 groundwork: when a symbol has a qualified identity different
        // from its bare name, the answer shows the qualified spelling. That is
        // the string an agent must pass to symbol_summary to select this symbol
        // unambiguously; only showing the bare name pushes it to guess.
        const std::string& display = row[1].empty() || row[1] == row[0] ? row[0] : row[1];
        std::ostringstream oss;
        oss << display << " (" << row[2] << ") in "
            << row[3] << ":" << row[4];
        results.push_back(oss.str());
    }
    return results;
}

std::vector<std::string> get_file_symbols(knowledge_store::KnowledgeStore& store, const std::string& repo_id, const std::string& file_path) {
    std::vector<std::string> results;
    auto rows = store.query(
        "SELECT s.name, s.symbol_type, s.start_line FROM symbols s "
        "JOIN files f ON f.file_id = s.file_id "
        "WHERE f.repo_id = ? AND f.path = ? AND f.is_deleted = 0",
        repo_id, file_path
    );
    for (const auto& row : rows) {
        std::ostringstream oss;
        oss << row[1] << " " << row[0] << " at line " << row[2];
        results.push_back(oss.str());
    }
    return results;
}

// MCP-02: `symbol_search` is described as a lookup "by name or pattern", yet the
// old implementation was an exact match on the bare name only — so a qualified
// spelling (`ui::Widget::draw`), already valid in dependency_graph's call graph
// and in symbol_summary, answered nothing here. Same entity, three semantics.
// The tiers below make one documented order, strongest match first, and report
// which tier answered so an agent can tell a certain hit from a partial one.
// This is a SEARCH tool, so a tier with several results lists them all: only
// the per-symbol artifact lookup (find_symbol_regions, SUM-01) must refuse to
// pick one.
SymbolMatchTier symbol_region_match_tier(const std::string& query, const SymbolRegion& region) {
    if (!query.empty() && region.qualified_name == query && region.qualified_name != region.name)
        return SymbolMatchTier::exact_qualified;
    if (!query.empty() && region.name == query) return SymbolMatchTier::exact_name;
    return SymbolMatchTier::substring;
}

const char* symbol_match_tier_name(SymbolMatchTier tier) {
    switch (tier) {
        case SymbolMatchTier::exact_qualified: return "exact_qualified";
        case SymbolMatchTier::exact_name: return "exact_name";
        case SymbolMatchTier::substring: return "substring";
    }
    return "substring";
}

std::vector<SymbolRegion> query_symbol_details(knowledge_store::KnowledgeStore& store,
                                               const std::string& repo_id,
                                               const std::string& query,
                                               const std::string& symbol_type) {
    // SQL narrows to the union of the three tiers, so the whole symbol table is
    // not loaded per call; the C++ pass below decides the tier for each row and
    // drops the weaker tiers when a stronger one matched (the tier order is the
    // documented contract, and SQL cannot express "exact beats substring" over
    // two columns).
    const bool use_fts = text_search::can_use_trigram(store, query);
    std::vector<std::string> params;
    std::string sql;
    if (use_fts) {
        sql = "SELECT s.file_id, f.path, s.name, s.qualified_name, s.symbol_type, s.scope, "
              "s.start_line, s.end_line, s.body_hash, f.content_hash, s.signature "
              "FROM symbols_fts JOIN symbols s ON s.symbol_id = symbols_fts.rowid "
              "JOIN files f ON f.file_id = s.file_id WHERE symbols_fts MATCH ? AND ";
        params.push_back(text_search::literal_trigram_query(query));
    } else {
        sql = kRegionColumns;
        sql += "WHERE ";
    }
    sql += "f.repo_id = ? AND f.is_deleted = 0";
    params.push_back(repo_id);
    if (!use_fts) {
        sql += " AND (s.qualified_name = ? OR s.name = ? OR s.qualified_name LIKE ? OR s.name LIKE ?)";
        params.insert(params.end(), {query, query, "%" + query + "%", "%" + query + "%"});
    }
    if (!symbol_type.empty()) { sql += " AND s.symbol_type = ?"; params.push_back(symbol_type); }
    sql += " ORDER BY s.start_line, s.symbol_id";

    auto rows = store.query(sql, params);
    if (store.last_query_failed()) return {}; // DB-01: a failed read is not 'no symbol'

    std::vector<SymbolRegion> best;
    SymbolMatchTier best_tier = SymbolMatchTier::substring;
    for (const auto& row : rows) {
        SymbolRegion region = to_region(row);
        SymbolMatchTier tier = symbol_region_match_tier(query, region);
        if (best.empty() || tier < best_tier) { best.clear(); best_tier = tier; }
        if (tier <= best_tier) best.push_back(region);
    }
    // symbol_region_match_tier() never reports a tier above `best_tier` for a
    // kept row, so `best` holds exactly the strongest matches.
    return best;
}

std::vector<std::string> format_symbol_details(const std::vector<SymbolRegion>& regions) {
    std::vector<std::string> results;
    results.reserve(regions.size());
    for (const auto& region : regions) {
        std::ostringstream oss;
        // The qualified spelling whenever it says more than the bare name:
        // `draw` alone does not tell the agent which class it belongs to, and
        // summary/call-graph tools key on the qualified name.
        oss << (region.qualified_name.empty() ? region.name : region.qualified_name)
            << " (" << region.symbol_type << ")\n";
        if (!region.signature.empty()) oss << "  Signature: " << region.signature << "\n";
        else oss << "  Signature: " << region.name << "\n";
        oss << "  File: " << region.file_path << ":" << region.start_line << "-" << region.end_line << "\n"
            << "  Scope: " << region.scope;
        results.push_back(oss.str());
    }
    return results;
}

SymbolRef symbol_ref_from_region(const SymbolRegion& region) {
    SymbolRef ref;
    ref.file_path = region.file_path;
    ref.qualified_name = region.qualified_name;
    ref.symbol_type = region.symbol_type;
    ref.start_line = region.start_line;
    ref.end_line = region.end_line;
    ref.body_hash = region.body_hash;
    ref.body_hash_verified = region.has_body_hash;
    ref.signature = region.signature;
    return ref;
}

// MCP-03/MCP-04: the body of one symbol, selected by the composite identity and
// verified exactly the way a symbol summary is (summary_store::live_body_hash
// applies the same policy on the summary side): freshness is proven by the hash,
// never presumed from a timestamp (IDX-04), and every derived artifact — the
// whole-file hash, the body slice, the body hash — comes from ONE buffer read
// once (IDX-03). Order matters here for that reason: read the file a single
// time, hash THAT buffer, compare it with the record's content_hash, and only
// then slice the body out of the same buffer. Hashing the file separately and
// reading it again would reopen the window IDX-03 closed.
//
// The body is the file's own text for `start_line..end_line`, verbatim. For a
// member function declared inside a class body the receiver is on the class's
// declaration, not inside the symbol's own region, so the returned text may
// legitimately not contain the qualified spelling the query used — the envelope
// reports the identity that was matched (`qualified_name`) instead of rewriting
// the source text to look like the query.
SymbolSource read_symbol_source(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                                const std::string& file_path, const std::string& query,
                                const std::string& symbol_type) {
    PERF_SCOPE("symbol_index.read_symbol_source");
    SymbolSource out;

    auto matches = find_symbol_regions(store, repo_id, file_path, query, symbol_type);
    const bool read_failed = store.last_query_failed();

    if (matches.size() > 1) {
        // Overloads, homonyms in two scopes, or a bare name used by several
        // classes: the caller chooses from the candidates. Picking one would be
        // exactly the LIKE-guess PAR-03 refuses (and symbol_summary already
        // answers the same way, so the two tools cannot disagree).
        out.staleness = SymbolStaleness::ambiguous;
        out.candidates = matches;
        return out;
    }
    if (matches.empty()) {
        // Three situations with three different fixes, plus a failed read that is
        // none of them: the file's type is outside the index (nothing to look for,
        // and re-indexing cannot help); indexable but not indexed yet (re-index it);
        // indexed but holding no symbol with that name (choose another symbol).
        if (read_failed) {
            out.staleness = SymbolStaleness::read_failed;
            return out;
        }
        const SymbolFileIndex index = inspect_file_index(store, repo_id, file_path);
        if (!index.has_live_record && !index.indexable) {
            out.staleness = SymbolStaleness::file_unindexable;
            return out;
        }
        if (!index.has_live_record) {
            out.staleness = SymbolStaleness::file_not_indexed;
            return out;
        }
        out.staleness = SymbolStaleness::symbol_not_indexed;
        return out;
    }

    const SymbolRegion& region = matches[0];
    out.match_type = (!query.empty() && region.qualified_name == query) ? "exact_qualified" : "exact_name";
    out.name = region.name;
    out.scope = region.scope;
    out.ref = symbol_ref_from_region(region);

    std::string content;
    if (!parser::detail::read_file_content(file_path, content)) {
        out.staleness = SymbolStaleness::read_failed;
        return out;
    }
    const std::string live_hash = content_hasher::compute_string_hash(content);
    if (!region.file_content_hash.empty() && region.file_content_hash != live_hash) {
        // The file's index is superseded: its stored line ranges may no longer be
        // the symbols' regions, so nothing is sliced and nothing is guessed.
        out.staleness = SymbolStaleness::file_index_stale;
        return out;
    }

    out.body = file_utils::slice_lines(content, static_cast<int>(region.start_line),
                                       static_cast<int>(region.end_line));
    if (region.has_body_hash) {
        // The stored hash already binds this region to the bytes just verified,
        // because index_snapshot wrote both from the same snapshot.
        out.ref.body_hash = region.body_hash;
        out.ref.body_hash_verified = true;
    } else {
        // Pre-SUM-01 row: the hash is measured from the same verified buffer, so
        // it is trustworthy for this answer but NOT written back (a read-only
        // tool never invents persisted knowledge). The next re-index fills the
        // column, mirroring SUM-01's rule that a missing body_hash means
        // 'not yet stored', never 'invalid'.
        out.ref.body_hash = content_hasher::compute_string_hash(out.body);
        out.ref.body_hash_verified = false;
    }
    out.ok = true;
    out.staleness = SymbolStaleness::none;
    return out;
}

}
