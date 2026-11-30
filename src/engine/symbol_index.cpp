#include "engine/symbol_index.h"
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
                                        const std::string& scope_dir, const std::string& file_type) {
    std::vector<std::string> results;
    auto rows = store.query(
        std::string(
            "SELECT s.name, s.qualified_name, s.symbol_type, f.path, s.start_line FROM symbols s "
            "JOIN files f ON f.file_id = s.file_id "
            "WHERE f.repo_id = ? AND f.is_deleted = 0 AND (s.name LIKE ? OR s.qualified_name LIKE ?) "
            "AND (? = '' OR s.symbol_type = ?) AND (? = '' OR f.path LIKE ?) "
            "AND (? = '' OR f.file_type = ?)"),
        repo_id, "%" + name + "%", "%" + name + "%", symbol_type, symbol_type, scope_dir, scope_dir + "%",
        file_type, file_type);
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
    std::vector<std::string> params = {repo_id, query, query, "%" + query + "%", "%" + query + "%"};
    std::string sql = std::string(kRegionColumns) +
        "WHERE f.repo_id = ? AND f.is_deleted = 0 AND "
        "(s.qualified_name = ? OR s.name = ? OR s.qualified_name LIKE ? OR s.name LIKE ?)";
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

}
