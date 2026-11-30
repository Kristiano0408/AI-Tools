// Read-only tool handlers: repository_search, symbol_search, file_content,
// dependency_graph, file_tree, code_analysis.

#include "server/tools_internal.h"

#include "engine/content_hasher.h"
#include "engine/dependency_graph.h"
#include "engine/indexer.h"
#include "engine/summary_store.h"
#include "engine/symbol_index.h"
#include "server/workspace_roots.h"
#include "utils/file_utils.h"
#include "utils/path_utils.h"
#include "utils/perf_metrics.h"

#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <string>

namespace tools {

namespace {

// One repository_search/symbol_search filter: the argument as the client sent
// it, and the value actually usable by a query.
struct Filter {
    std::string name;
    std::string value;   // empty = not sent
    std::string applied; // empty = sent but is not usable for this tool/branch
    std::string reason;  // why it is not usable, when it is not

    Filter(std::string n, std::string v, std::string a = "", std::string r = "")
        : name(std::move(n)), value(std::move(v)), applied(std::move(a)), reason(std::move(r)) {}
};

// MCP-01: report exactly which declared filters shaped the answer. Without this,
// a client that sends a filter cannot tell 'the filter matched nothing' from
// 'the filter was ignored' — the two look identical in the result, which is the
// failure mode this issue is about.
void report_filters(json& out, const std::vector<Filter>& filters) {
    json applied = json::array();
    json ignored = json::array();
    for (const auto& f : filters) {
        if (f.value.empty()) continue;
        if (!f.applied.empty()) {
            applied.push_back(f.name);
            continue;
        }
        ignored.push_back({{"filter", f.name},
                           {"value", f.value},
                           {"reason", f.reason.empty() ? "this tool does not apply that filter to its results" : f.reason}});
    }
    if (!applied.empty()) out["filters_applied"] = applied;
    if (!ignored.empty()) out["filters_ignored"] = ignored;
}

} // namespace

// Declared directory-scope filter -> a path prefix usable against the stored
// paths. A relative scope resolves against the repository root. A scope naming a
// directory that does not exist is NOT an error (it simply matches nothing) but
// is reported, so a typo is visible instead of looking like an empty repository.
// Only a scope outside the repository boundary is an error, mirroring how
// guarded_path treats file_path.
std::string resolve_scope_filter(const repository::RepoInfo& repo, const std::string& scope,
                                 std::string& error, bool& missing) {
    missing = false;
    if (scope.empty()) return "";
    std::filesystem::path candidate(scope);
    std::error_code ec;
    if (!candidate.is_absolute() && !repo.root_path.empty())
        candidate = std::filesystem::path(repo.root_path) / candidate;
    std::filesystem::path abs = std::filesystem::weakly_canonical(candidate, ec);
    if (ec) { error = "scope could not be resolved: " + scope; return ""; }
    if (!repo.root_path.empty() && !path_utils::is_within_repository(repo.root_path, abs.string())) {
        error = "scope escapes the repository boundary: " + abs.string() +
                " (repository root: " + repo.root_path + ")";
        return "";
    }
    if (!std::filesystem::is_directory(abs)) missing = true;
    std::string prefix = abs.string();
    if (!prefix.empty() && prefix.back() != '/') prefix += '/';
    return prefix;
}

std::string handle_repository_search(const ToolContext& ctx) {
    PERF_SCOPE("handler.repository_search");
    const json& arguments = ctx.arguments;
    const std::string& repo_id = ctx.repo_id;
    knowledge_store::KnowledgeStore& store = ctx.store;
    const repository::RepoInfo& repo = ctx.repo;

    std::string query = arguments.value("query", "");

    // MCP-01: the filters are read once, here, and applied to BOTH result sets
    // (files and symbols) in BOTH branches (single repository and cross-repository).
    // The old code read scope/file_type only for the file query of the
    // single-repository branch, and applied nothing at all to the cross-repository
    // branch — so the same call answered differently depending on whether the
    // client happened to pass repo_id, while the description promised the filters.
    Filter f_scope{"scope", arguments.value("scope", ""), ""};
    Filter f_file_type{"file_type", arguments.value("file_type", ""), ""};
    Filter f_symbol_type{"symbol_type", arguments.value("symbol_type", ""), ""};
    f_file_type.applied = f_file_type.value;
    f_symbol_type.applied = f_symbol_type.value;

    // A declared scope becomes a path prefix usable against the stored absolute
    // paths. Against one resolved repository it is checked against that
    // repository's boundary (like file_path is); unscoped it is matched per
    // candidate repository below.
    json results = json::object();

    if (!repo_id.empty()) {
        results["repo_id"] = repo_id;
        if (!ensure_repo_indexed(store, repo_id, repo, results)) return tool_result(results);

        std::string scope_error;
        bool scope_missing = false;
        std::string scope_prefix = resolve_scope_filter(repo, f_scope.value, scope_error, scope_missing);
        if (!scope_error.empty()) return tool_error(scope_error);
        f_scope.applied = scope_prefix;
        // A scope naming no directory here is not an error: it matches nothing,
        // and saying so is better than an empty result that looks like no hits.
        if (!scope_prefix.empty() && scope_missing)
            f_scope.reason = "no directory matching " + f_scope.value + " in this repository: the filter matches nothing";

        std::string sql = "SELECT path, language, line_count FROM files WHERE repo_id = ? AND is_deleted = 0 AND path LIKE ?";
        std::vector<std::string> params = {repo_id, "%" + query + "%"};
        if (!f_scope.applied.empty()) { sql += " AND path LIKE ?"; params.push_back(f_scope.applied + "%"); }
        if (!f_file_type.applied.empty()) { sql += " AND file_type = ?"; params.push_back(f_file_type.applied); }
        sql += " LIMIT 500";

        auto files = store.query(sql, params);
        for (const auto& f : files) {
            results["files"].push_back({{"path", f[0]}, {"language", f[1]}, {"line_count", std::stoi(f[2])}});
        }

        // Symbol matches within this repository, narrowed by the same filters.
        auto syms = symbol_index::search_symbols(store, repo_id, query, f_symbol_type.applied,
                                                 f_scope.applied, f_file_type.applied);
        results["symbols"] = json(syms);
    } else {
        // No single repository resolved: search the registry, scoped to the
        // client-declared workspace roots when the client announced them.
        // Every result carries its repo_id so cross-repository hits stay
        // attributable instead of looking like one merged index.
        auto target_ids = search_target_repos(results);
        results["repositories_searched"] = static_cast<int>(target_ids.size());
        for (const auto& rid : target_ids) {
            repository::RepoInfo info = repository::lookup_repository(rid);
            if (info.repo_id.empty()) continue;
            knowledge_store::KnowledgeStore repo_store;
            if (!repository::open_repo_store(info.root_path, repo_store)) continue;

            // The same predicates as the single-repository branch, with the scope
            // resolved against THIS repository's root (a relative scope means
            // "inside each repository searched", not one shared absolute prefix).
            std::string scope_error;
            bool scope_missing = false;
            std::string scope_prefix = resolve_scope_filter(info, f_scope.value, scope_error, scope_missing);
            if (scope_prefix.empty() && !scope_error.empty()) { scope_error.clear(); continue; }
            if (scope_prefix.empty() && !f_scope.value.empty()) continue; // no such directory in this repository
            if (!scope_prefix.empty()) f_scope.applied = scope_prefix;

            std::string sql = "SELECT path, language, line_count FROM files WHERE path LIKE ? AND is_deleted = 0";
            std::vector<std::string> params{"%" + query + "%"};
            if (!scope_prefix.empty()) { sql += " AND path LIKE ?"; params.push_back(scope_prefix + "%"); }
            if (!f_file_type.applied.empty()) { sql += " AND file_type = ?"; params.push_back(f_file_type.applied); }
            sql += " LIMIT 200";

            auto files = repo_store.query(sql, params);
            for (const auto& f : files) {
                results["files"].push_back({{"path", f[0]}, {"language", f[1]},
                                            {"line_count", std::stoi(f[2])}, {"repo_id", rid}});
            }

            auto syms = symbol_index::search_symbols(repo_store, rid, query, f_symbol_type.applied,
                                                     scope_prefix, f_file_type.applied);
            for (const auto& s : syms) results["symbols"].push_back(s);
        }
    }

    paginate_array(results["files"], arguments, results, "files", 50);
    paginate_array(results["symbols"], arguments, results, "symbols", 50);
    report_filters(results, {f_scope, f_file_type, f_symbol_type});
    results["search_contract"] = "substring match on indexed paths and symbol names; "
                                 "scope and file_type filter both files and symbols, symbol_type filters "
                                 "symbols only. This searches indexed metadata, not file contents.";
    if (!workspace_ambiguity_hints().empty() && !results.contains("workspace_repo_candidates"))
        results["workspace_repo_candidates"] = workspace_ambiguity_hints();
    return tool_result(results);
}

std::string handle_symbol_search(const ToolContext& ctx) {
    PERF_SCOPE("handler.symbol_search");
    const json& arguments = ctx.arguments;
    const std::string& repo_id = ctx.repo_id;
    knowledge_store::KnowledgeStore& store = ctx.store;
    const repository::RepoInfo& repo = ctx.repo;

    std::string name = arguments.value("name", "");
    const std::string symbol_type = arguments.value("symbol_type", "");

    json result = json::object();
    if (!repo_id.empty()) {
        result["repo_id"] = repo_id;
        if (!ensure_repo_indexed(store, repo_id, repo, result)) return tool_result(result);
    }
    if (repo_id.empty()) {
        // No single repository resolved: search the registry, scoped to the
        // client-declared workspace roots when the client announced them.
        auto target_ids = search_target_repos(result);
        result["repositories_searched"] = static_cast<int>(target_ids.size());
        bool have_match = false;
        symbol_index::SymbolMatchTier weakest_tier = symbol_index::SymbolMatchTier::exact_qualified;
        for (const auto& rid : target_ids) {
            repository::RepoInfo info = repository::lookup_repository(rid);
            if (info.repo_id.empty()) continue;
            knowledge_store::KnowledgeStore repo_store;
            if (!repository::open_repo_store(info.root_path, repo_store)) continue;
            auto regions = symbol_index::query_symbol_details(repo_store, rid, name, symbol_type);
            if (regions.empty()) continue;
            // Report the weakest tier across repositories as the confidence the
            // caller has to work with; each text hit also carries its own tier.
            auto tier = symbol_index::symbol_region_match_tier(name, regions.front());
            if (!have_match || tier > weakest_tier) weakest_tier = tier;
            have_match = true;
            for (const auto& d : symbol_index::format_symbol_details(regions)) {
                result["symbols"].push_back(d + "\n  Matched: " +
                                            symbol_index::symbol_match_tier_name(tier));
            }
        }
        result["match_mode"] = have_match ? symbol_index::symbol_match_tier_name(weakest_tier) : "none";
        if (!symbol_type.empty()) {
            result["symbol_type"] = symbol_type;
            result["filters_applied"] = json::array({"symbol_type"});
        }
        if (weakest_tier == symbol_index::SymbolMatchTier::substring)
            result["hint"] = "At least one result matched only part of its name; inspect its qualified "
                             "name and file before treating it as the intended symbol.";
    } else {
        auto regions = symbol_index::query_symbol_details(store, repo_id, name, symbol_type);
        // MCP-02: the description says "by name or pattern". Which of the two this
        // call resolved through is now part of the answer, so an approximate hit
        // is never mistaken for a certain one (PAR-03's confidence rule).
        if (!regions.empty()) {
            auto tier = symbol_index::symbol_region_match_tier(name, regions.front());
            result["match_mode"] = symbol_index::symbol_match_tier_name(tier);
            if (tier == symbol_index::SymbolMatchTier::substring) {
                result["hint"] = "These matched only part of a symbol name (substring of name or "
                                 "qualified_name). They are leads, not identifications: re-run with "
                                 "the exact qualified name shown in the result, or with symbol_type to "
                                 "narrow them, before acting on one.";
            }
        } else {
            result["match_mode"] = "none";
        }
        if (!symbol_type.empty()) {
            result["symbol_type"] = symbol_type;
            result["filters_applied"] = json::array({"symbol_type"});
        }
        result["symbols"] = json(symbol_index::format_symbol_details(regions));
        auto callers = dependency_graph::get_callers(store, repo_id, name);
        result["callers"] = json(callers);
    }
    paginate_array(result["symbols"], arguments, result, "symbols", 50);
    if (result.contains("callers"))
        paginate_array(result["callers"], arguments, result, "callers", 50);
    if (!workspace_ambiguity_hints().empty() && !result.contains("workspace_repo_candidates"))
        result["workspace_repo_candidates"] = workspace_ambiguity_hints();
    return tool_result(result);
}

std::string handle_file_content(const ToolContext& ctx) {
    PERF_SCOPE("handler.file_content");
    const json& arguments = ctx.arguments;
    const std::string& repo_id = ctx.repo_id;
    knowledge_store::KnowledgeStore& store = ctx.store;
    const repository::RepoInfo& repo = ctx.repo;

    std::string file_path = arguments["file_path"].get<std::string>();

    std::string abs_path = file_path;
    if (!repo_id.empty()) {
        abs_path = guarded_path(repo, file_path);
        if (abs_path.empty()) return tool_error("Path escapes repository boundary: " + file_path);
    }

    if (!path_utils::file_exists(abs_path)) return tool_error("File not found: " + abs_path);

    // Lazy self-healing: a stale or never-indexed file is re-parsed inline
    // (cheap, single file) so results are always fresh without requiring an
    // explicit index call. The cheap path is now also the safe path
    // (DEP-03): index_file goes through index_snapshot, which propagates to
    // every file whose knowledge was derived from the version it replaces,
    // in the same transaction. Re-indexing a header read here never leaves
    // its includers holding symbols from the superseded content. Propagation
    // is keyed on the content actually being superseded, so refreshing a
    // record that is only stale-flagged (its own bytes unchanged) does not
    // re-invalidate the file that made it stale — the two directions of one
    // include chain cannot ping-pong each other.
    indexer::UpdateReport refreshed;
    std::string reindex_failure; // DB-01: set when a self-heal re-index failed at the storage layer
    if (!repo_id.empty() && indexer::needs_indexing(store, abs_path, repo_id)) {
        refreshed = indexer::index_file(store, abs_path, repo_id);
        // The self-heal failed at the storage layer (not a skip): the index
        // still does not describe this file. The content itself is read from
        // disk below and remains correct, but symbol/metadata results would
        // come from missing or superseded knowledge — say so instead of
        // returning them unmarked.
        if (!refreshed.indexed && !refreshed.skipped_language && !refreshed.unreadable) {
            reindex_failure = refreshed.error.empty() ? "storage failure" : refreshed.error;
        }
    }

    json result = json::object();
    result["path"] = abs_path;

    // Cached metadata when indexed and fresh
    auto rows = store.query(
        "SELECT language, file_type, size_bytes, line_count, content_hash FROM files WHERE repo_id = ? AND path = ? AND is_deleted = 0 ORDER BY last_indexed_at DESC LIMIT 1",
        abs_path);
    if (!repo_id.empty() && rows.empty()) {
        // Fallback for a store that has no repo match (e.g. records written by
        // an older code path): never surface knowledge of a tombstoned file.
        rows = store.query(
            "SELECT language, file_type, size_bytes, line_count, content_hash FROM files WHERE path = ? AND is_deleted = 0 ORDER BY last_indexed_at DESC LIMIT 1",
            abs_path);
    }
    std::string stored_hash;
    if (!rows.empty()) {
        result["language"] = rows[0][0];
        result["file_type"] = rows[0][1];
        result["size_bytes"] = std::stoll(rows[0][2]);
        result["line_count"] = std::stoi(rows[0][3]);
        stored_hash = rows[0][4];
        std::string current_hash = content_hasher::compute_file_hash(abs_path);
        result["content_hash"] = current_hash;
        result["index_status"] = (current_hash == stored_hash) ? "fresh" : "stale";
    } else {
        result["index_status"] = repo_id.empty() ? "not_indexed" : "fresh";
    }

    // Symbols from the index
    auto symbols = store.query(
        "SELECT name, symbol_type, start_line, end_line, scope FROM symbols "
        "WHERE file_id IN (SELECT file_id FROM files WHERE repo_id = ? AND path = ? AND is_deleted = 0) ORDER BY start_line",
        abs_path);
    if (!repo_id.empty() && symbols.empty()) {
        symbols = store.query(
            "SELECT name, symbol_type, start_line, end_line, scope FROM symbols "
            "WHERE file_id IN (SELECT file_id FROM files WHERE path = ? AND is_deleted = 0) ORDER BY start_line",
            abs_path);
    }
    for (const auto& s : symbols) {
        result["symbols"].push_back({{"name", s[0]}, {"type", s[1]}, {"start_line", std::stoi(s[2])}, {"end_line", std::stoi(s[3])}, {"scope", s[4]}});
    }

    // Valid cached summary, with its provenance (SUM-04): the text is DERIVED
    // knowledge, attached to this file's content hash, so the reader must be able
    // to tell how current and how verified it is instead of treating it as source.
    summary_store::FileSummaryInfo summary_info;
    std::string summary = summary_store::get_file_summary(store, repo_id, abs_path, summary_info);
    if (!summary.empty()) {
        result["summary"] = summary;
        result["summary_state"] = summary_info.status;
        result["summary_verification_state"] = summary_info.verification_state;
        if (!summary_info.model_version.empty()) result["summary_model_version"] = summary_info.model_version;
        if (!summary_info.prompt_version.empty()) result["summary_prompt_version"] = summary_info.prompt_version;
    }

    // Content, optionally ranged
    int start_line = arguments.contains("start_line") ? arguments["start_line"].get<int>() : 1;
    int end_line = arguments.contains("end_line") ? arguments["end_line"].get<int>() : -1;
    if (start_line < 1) return tool_error("start_line must be >= 1");
    if (end_line != -1 && end_line < start_line) return tool_error("end_line must be >= start_line");

    auto lines = file_utils::read_lines(abs_path, start_line, end_line);
    std::string content;
    for (size_t i = 0; i < lines.size(); ++i) {
        content += lines[i];
        if (i + 1 < lines.size()) content += "\n";
    }
    result["content"] = content;
    result["returned_lines"] = static_cast<int>(lines.size());

    // DEP-03: when the self-heal above superseded a different version of this
    // file, say what that invalidated — otherwise the agent has no signal that
    // other files in the repository now hold stale knowledge.
    attach_dependents_report(result, refreshed);

    // DB-01: a self-heal that failed at the storage layer means the index
    // fields above (metadata/symbols) come from missing or superseded
    // knowledge while the file's content is current. Mark that explicitly:
    // 'index_status: fresh/partial' with a reindex_error is distinguishable
    // from a clean read, and the hint gives the recovery step.
    if (!reindex_failure.empty()) {
        result["reindex_error"] = reindex_failure;
        result["index_status"] = "reindex_failed";
        result["hint"] = "This file's content is read from disk and is correct, but re-indexing "
                         "it failed (" + reindex_failure + "): the stored knowledge shown above may be "
                         "missing or out of date. Call the index tool with file_path to retry.";
    }

    return tool_result(result);
}

std::string handle_dependency_graph(const ToolContext& ctx) {
    PERF_SCOPE("handler.dependency_graph");
    const json& arguments = ctx.arguments;
    const std::string& repo_id = ctx.repo_id;
    knowledge_store::KnowledgeStore& store = ctx.store;
    const repository::RepoInfo& repo = ctx.repo;

    std::string direction = arguments.contains("direction") ? arguments["direction"].get<std::string>() : "both";
    int depth = arguments.contains("depth") ? arguments["depth"].get<int>() : 1;
    if (depth < 1) return tool_error("depth must be >= 1");

    if (arguments.contains("file_path") && arguments.contains("symbol"))
        return tool_error("dependency_graph accepts exactly one target: choose file_path for the "
                          "include/import graph or symbol for the call graph.");

    // Symbol-level call graph query
    if (arguments.contains("symbol")) {
        if (repo_id.empty()) return tool_error("symbol dependency query requires repo_id (the call graph is per repository)");
        std::string symbol = arguments["symbol"].get<std::string>();

        json result = {{"symbol", symbol}};
        // A call-graph query reads the persisted index: ensure it exists,
        // otherwise an empty result would look like "no callers" instead
        // of "not indexed".
        if (!ensure_repo_indexed(store, repo_id, repo, result)) return tool_result(result);
        if (direction == "out" || direction == "both")
            result["callees"] = json(dependency_graph::get_callees(store, repo_id, symbol));
        if (direction == "in" || direction == "both")
            result["callers"] = json(dependency_graph::get_callers(store, repo_id, symbol));
        if (result.contains("callees"))
            paginate_array(result["callees"], arguments, result, "callees", 100);
        if (result.contains("callers"))
            paginate_array(result["callers"], arguments, result, "callers", 100);

        // MCP-01/MCP-02: depth>1 is a file-graph property (transitive
        // include/import). The name-based call graph (PAR-02) resolves direct
        // edges only, so a caller asking for depth>1 here gets direct edges and
        // is TOLD so, instead of seeing an unlabelled result it may believe is
        // transitive — the same honesty the file branch now shows.
        if (arguments.contains("depth")) {
            const int symbol_depth = arguments["depth"].get<int>();
            if (symbol_depth > 1) {
                result["depth"] = symbol_depth;
                result["depth_applied"] = 1;
                result["depth_not_applied"] = true;
                result["depth_hint"] = "depth>1 traverses include/import edges between files; the "
                                       "call graph resolves direct call edges between symbols only "
                                       "(name-based resolution). Call dependency_graph with file_path "
                                       "for transitive file reachability.";
            }
        }
        return tool_result(result);
    }

    // dependency_graph answers two different questions and needs exactly one of
    // two inputs; the schema cannot express that union, so the rule lives here:
    // file_path for the file graph, symbol for the call graph.
    if (!arguments.contains("file_path") && !arguments.contains("symbol"))
        return tool_error("dependency_graph requires file_path (include/import graph between files) "
                          "or symbol (call graph between symbols). Accepted arguments: file_path, "
                          "symbol, repo_id, path, direction, depth, limit, offset.");

    std::string file_path = arguments["file_path"].get<std::string>();
    if (!repo_id.empty()) {
        std::string abs = guarded_path(repo, file_path);
        if (abs.empty()) return tool_error("Path escapes repository boundary: " + file_path);
        file_path = abs;
    } else {
        std::error_code ec;
        file_path = std::filesystem::weakly_canonical(file_path, ec).string();
    }

    json result = json::object();
    if (!repo_id.empty()) {
        result["repo_id"] = repo_id;
        if (!ensure_repo_indexed(store, repo_id, repo, result)) return tool_result(result);
    }
    // MCP-01: depth>1 now really widens BOTH directions. Only `out` was
    // transitive before, so 'dependents at depth 3' silently answered at depth 1
    // while the schema offered one depth argument for both.
    const bool transitive = depth > 1;
    result["traversal"] = transitive ? "transitive_bfs" : "direct_edges";
    if (direction == "out" || direction == "both") {
        if (transitive) {
            auto walked = dependency_graph::get_all_dependencies(store, repo_id, file_path);
            result["dependencies"] = json(walked.paths);
            if (walked.truncated) {
                result["dependencies_truncated_by_cap"] = true;
                result["traversal_hint"] = "The forward traversal stopped at the safety cap: more "
                                           "dependencies exist than were reported.";
            }
        } else {
            result["dependencies"] = json(dependency_graph::get_dependencies(store, repo_id, file_path));
        }
    }
    if (direction == "in" || direction == "both") {
        if (transitive) {
            auto walked = dependency_graph::get_all_dependents(store, repo_id, file_path);
            result["dependents"] = json(walked.paths);
            if (walked.truncated) {
                result["dependents_truncated_by_cap"] = true;
                result["traversal_hint"] = "The reverse traversal stopped at the safety cap: more "
                                           "dependents exist than were reported.";
            }
        } else {
            result["dependents"] = json(dependency_graph::get_dependents(store, repo_id, file_path));
        }
    }
    if (result.contains("dependencies"))
        paginate_array(result["dependencies"], arguments, result, "dependencies", 100);
    if (result.contains("dependents"))
        paginate_array(result["dependents"], arguments, result, "dependents", 100);
    return tool_result(result);
}

std::string handle_file_tree(const ToolContext& ctx) {
    PERF_SCOPE("handler.file_tree");
    const json& arguments = ctx.arguments;
    const repository::RepoInfo& repo = ctx.repo;

    std::string path;
    if (arguments.find("path") != arguments.end() && !arguments["path"].is_null()) {
        path = arguments["path"].get<std::string>();
    } else if (!repo.root_path.empty()) {
        path = repo.root_path; // default to the resolved repository root
    } else {
        return tool_error("Missing required argument: path (or a resolvable repo_id)");
    }
    int max_depth = arguments.contains("max_depth") ? arguments["max_depth"].get<int>() : 4;

    std::filesystem::path root(path);
    if (!std::filesystem::is_directory(root)) return tool_error("Not a directory: " + path);

    auto walk = [&](auto&& self, const std::filesystem::path& dir, int depth) -> json {
        json entries = json::array();
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            std::string name = entry.path().filename().string();
            if (name == ".git" || name == "build" || name == "node_modules" || name == "__pycache__") continue;
            json item = {{"name", name}};
            if (entry.is_directory()) {
                item["type"] = "directory";
                if (depth < max_depth) item["children"] = self(self, entry.path(), depth + 1);
            } else {
                item["type"] = "file";
            }
            entries.push_back(item);
        }
        std::sort(entries.begin(), entries.end(), [](const json& a, const json& b) {
            if (a["type"] != b["type"]) return a["type"] == "directory";
            return a["name"] < b["name"];
        });
        return entries;
    };

    return tool_result(json{{"path", path}, {"tree", walk(walk, root, 1)}});
}

std::string handle_code_analysis(const ToolContext& ctx) {
    PERF_SCOPE("handler.code_analysis");
    const json& arguments = ctx.arguments;
    const std::string& repo_id = ctx.repo_id;
    knowledge_store::KnowledgeStore& store = ctx.store;
    const repository::RepoInfo& repo = ctx.repo;

    if (arguments.find("file_path") == arguments.end()) return tool_error("Missing required argument: file_path");
    std::string file_path = arguments["file_path"].get<std::string>();
    if (!repo_id.empty()) {
        file_path = guarded_path(repo, file_path);
        if (file_path.empty()) return tool_error("Path escapes repository boundary");
    }
    if (!path_utils::file_exists(file_path)) return tool_error("File not found: " + file_path);

    const std::string analysis_type = arguments.value("analysis_type", "");
    const bool want_stats = analysis_type.empty() || analysis_type == "stats";
    const bool want_symbols = analysis_type.empty() || analysis_type == "symbols";

    // Symbol statistics read the index: self-heal a stale/missing entry so
    // counts are never silently empty for an out-of-date file. The self-heal
    // propagates like every other re-indexing path (DEP-03).
    indexer::UpdateReport refreshed;
    std::string reindex_failure; // DB-01: storage failure of the self-heal (DB-01)
    if (want_symbols && !repo_id.empty() && indexer::needs_indexing(store, file_path, repo_id)) {
        refreshed = indexer::index_file(store, file_path, repo_id);
        // Same shape as file_content: the symbol counts below read the index,
        // and a failed self-heal means those counts are not trustworthy.
        if (!refreshed.indexed && !refreshed.skipped_language && !refreshed.unreadable) {
            reindex_failure = refreshed.error.empty() ? "storage failure" : refreshed.error;
        }
    }

    json result = {{"file", file_path}, {"analysis", json::array()}};

    // MCP-01: analysis_type is an argument the schema declares and the description
    // names. It was read by nobody: the tool always returned both analyses, so a
    // client asking for one paid for (and got) both. The enum is honoured now.
    result["analysis"] = analysis_type.empty() ? json::array({"stats", "symbols"})
                                               : json::array({analysis_type});

    if (want_stats) {
        auto lines = file_utils::read_lines(file_path, 1, -1);
        int code_lines = 0, comment_lines = 0, blank_lines = 0;
        for (const auto& line : lines) {
            size_t first = line.find_first_not_of(" \t");
            if (first == std::string::npos) { blank_lines++; continue; }
            std::string t = line.substr(first);
            if (t.rfind("//", 0) == 0 || t.rfind("#", 0) == 0 || t.rfind("/*", 0) == 0 || t.rfind("*", 0) == 0)
                comment_lines++;
            else
                code_lines++;
        }
        result["total_lines"] = static_cast<int>(lines.size());
        result["code_lines"] = code_lines;
        result["comment_lines"] = comment_lines;
        result["blank_lines"] = blank_lines;
    }

    // Symbol statistics from the index. MCP-01/IDX-02: the old query joined on
    // path alone with neither repo_id nor is_deleted = 0, so a tombstoned record
    // — or the same relative path in a different repository — contributed symbol
    // counts to this file's analysis.
    if (want_symbols) {
        std::vector<std::vector<std::string>> rows;
        if (!repo_id.empty()) {
            rows = store.query(
                "SELECT symbol_type, COUNT(*) FROM symbols WHERE file_id IN "
                "(SELECT file_id FROM files WHERE repo_id = ? AND path = ? AND is_deleted = 0) GROUP BY symbol_type",
                repo_id, file_path);
        } else {
            rows = store.query(
                "SELECT symbol_type, COUNT(*) FROM symbols WHERE file_id IN "
                "(SELECT file_id FROM files WHERE path = ? AND is_deleted = 0) GROUP BY symbol_type",
                file_path);
        }
        if (store.last_query_failed())
            result["symbols_error"] = store.get_error();
        for (const auto& c : rows) result["symbols"][c[0]] = std::stoi(c[1]);
    }

    // DB-01: line statistics were computed from the file on disk and are
    // correct; symbol statistics come from the index and are untrustworthy if
    // the self-heal failed. Report that instead of returning empty/old counts
    // as if they were the truth about the file.
    // DB-01: line statistics are computed from the file on disk and are exact;
    // symbol statistics come from the index and are untrustworthy when the
    // self-heal failed. Say which is which instead of returning old or empty
    // counts as if they were the truth about the file.
    if (!reindex_failure.empty()) {
        result["reindex_error"] = reindex_failure;
        if (want_symbols) {
            result["symbols_note"] = "Symbol counts may be missing or stale: re-indexing this file failed (" +
                                     reindex_failure + "). Call the index tool with file_path and retry.";
        }
        if (want_stats)
            result["stats_note"] = "Line counts are exact: read from the file on disk, not from the index.";
    }

    attach_dependents_report(result, refreshed);
    return tool_result(result);
}

}
