// Read-only tool handlers: repository_search, symbol_search, file_content,
// dependency_graph, file_tree, code_analysis.

#include "server/tools_internal.h"

#include "engine/call_resolver.h"
#include "engine/content_hasher.h"
#include "engine/dependency_graph.h"
#include "engine/indexer.h"
#include "engine/summary_store.h"
#include "engine/symbol_index.h"
#include "engine/text_search.h"
#include "server/workspace_roots.h"
#include "utils/file_utils.h"
#include "utils/path_utils.h"
#include "utils/perf_metrics.h"
#include "utils/worker_pool.h"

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

        const bool use_fts = text_search::can_use_trigram(store, query);
        std::string sql;
        std::vector<std::string> params;
        if (use_fts) {
            sql = "SELECT f.path, f.language, f.line_count FROM files_fts "
                  "JOIN files f ON f.file_id = files_fts.rowid WHERE files_fts MATCH ? "
                  "AND f.repo_id = ? AND f.is_deleted = 0";
            params = {text_search::literal_trigram_query(query), repo_id};
        } else {
            sql = "SELECT f.path, f.language, f.line_count FROM files f "
                  "WHERE f.repo_id = ? AND f.is_deleted = 0 AND f.path LIKE ?";
            params = {repo_id, "%" + query + "%"};
        }
        if (!f_scope.applied.empty()) { sql += " AND f.path LIKE ?"; params.push_back(f_scope.applied + "%"); }
        if (!f_file_type.applied.empty()) { sql += " AND f.file_type = ?"; params.push_back(f_file_type.applied); }
        sql += " LIMIT 500";

        auto files = store.query(sql, params);
        for (const auto& f : files) {
            results["files"].push_back({{"path", f[0]}, {"language", f[1]}, {"line_count", std::stoi(f[2])}});
        }

        // Symbol matches within this repository, narrowed by the same filters.
        // The LIMIT push-down mirrors the files cap above (Phase 3.2).
        auto syms = symbol_index::search_symbols(store, repo_id, query, f_symbol_type.applied,
                                                 f_scope.applied, f_file_type.applied, 500);
        results["symbols"] = json(syms);
    } else {
        // No single repository resolved: search the registry, scoped to the
        // client-declared workspace roots when the client announced them.
        // Every result carries its repo_id so cross-repository hits stay
        // attributable instead of looking like one merged index.
        auto target_ids = search_target_repos(results);
        results["repositories_searched"] = static_cast<int>(target_ids.size());

        // Parallel fan-out: the registry lookups stay serial (one shared
        // connection), then each repository is searched on its OWN cached
        // connection in a worker slot. SQLite is single-threaded per
        // connection, and every worker touches a different one, so the
        // queries never share a connection. Results land in per-slot vectors
        // and are merged on the caller in registry order, so the answer is
        // deterministic regardless of worker scheduling.
        struct RepoSearchCtx {
            std::vector<std::string> target_ids;
            std::string query;
            std::string scope;
            std::string file_type;
            std::string symbol_type;
            std::vector<std::vector<json>> file_slots;
            std::vector<std::vector<std::string>> symbol_slots;
        };
        RepoSearchCtx search_ctx;
        search_ctx.target_ids = target_ids;
        search_ctx.query = query;
        search_ctx.scope = f_scope.value;
        search_ctx.file_type = f_file_type.applied;
        search_ctx.symbol_type = f_symbol_type.applied;
        search_ctx.file_slots.resize(target_ids.size());
        search_ctx.symbol_slots.resize(target_ids.size());

        auto search_one_repo = [](void* raw_ctx, int task_index) {
            auto& c = *static_cast<RepoSearchCtx*>(raw_ctx);
            const std::string& rid = c.target_ids[static_cast<size_t>(task_index)];
            repository::RepoInfo info = repository::lookup_repository(rid);
            if (info.repo_id.empty()) return;
            knowledge_store::KnowledgeStore* cached = repository::cached_repo_store(info.root_path);
            if (!cached) return;
            knowledge_store::KnowledgeStore& repo_store = *cached;

            // The same predicates as the single-repository branch, with the scope
            // resolved against THIS repository's root (a relative scope means
            // "inside each repository searched", not one shared absolute prefix).
            std::string scope_error;
            bool scope_missing = false;
            std::string scope_prefix = resolve_scope_filter(info, c.scope, scope_error, scope_missing);
            if (scope_prefix.empty() && !scope_error.empty()) return;
            if (scope_prefix.empty() && !c.scope.empty()) return; // no such directory in this repository

            const bool use_fts = text_search::can_use_trigram(repo_store, c.query);
            std::string sql;
            std::vector<std::string> params;
            if (use_fts) {
                sql = "SELECT f.path, f.language, f.line_count FROM files_fts "
                      "JOIN files f ON f.file_id = files_fts.rowid WHERE files_fts MATCH ? "
                      "AND f.is_deleted = 0";
                params = {text_search::literal_trigram_query(c.query)};
            } else {
                sql = "SELECT f.path, f.language, f.line_count FROM files f "
                      "WHERE f.path LIKE ? AND f.is_deleted = 0";
                params = {"%" + c.query + "%"};
            }
            if (!scope_prefix.empty()) { sql += " AND f.path LIKE ?"; params.push_back(scope_prefix + "%"); }
            if (!c.file_type.empty()) { sql += " AND f.file_type = ?"; params.push_back(c.file_type); }
            sql += " LIMIT 200";

            auto files = repo_store.query(sql, params);
            auto& file_out = c.file_slots[static_cast<size_t>(task_index)];
            for (const auto& f : files) {
                file_out.push_back({{"path", f[0]}, {"language", f[1]},
                                    {"line_count", std::stoi(f[2])}, {"repo_id", rid}});
            }

            // LIMIT push-down mirrors the files cap above (Phase 3.2).
            c.symbol_slots[static_cast<size_t>(task_index)] =
                symbol_index::search_symbols(repo_store, rid, c.query, c.symbol_type,
                                             scope_prefix, c.file_type, 200);
        };

        if (target_ids.size() > 1) {
            worker_pool::Pool pool;
            pool.run(search_one_repo, &search_ctx, static_cast<int>(target_ids.size()));
        } else if (target_ids.size() == 1) {
            search_one_repo(&search_ctx, 0);
        }

        // Merge in registry order: deterministic regardless of scheduling.
        for (size_t i = 0; i < target_ids.size(); ++i) {
            for (auto& f : search_ctx.file_slots[i]) results["files"].push_back(f);
            for (auto& s : search_ctx.symbol_slots[i]) results["symbols"].push_back(s);
        }
        // f_scope.applied: a scope that resolves against at least one searched
        // repository is reported as applied (report_filters). The serial loop
        // recorded the last repository that resolved it; any-resolution is the
        // same information without re-resolving every root after the fan-out.
        if (!f_scope.value.empty()) {
            for (const auto& rid : target_ids) {
                repository::RepoInfo info = repository::lookup_repository(rid);
                std::string scope_error;
                bool scope_missing = false;
                std::string scope_prefix = resolve_scope_filter(info, f_scope.value, scope_error, scope_missing);
                if (!scope_prefix.empty()) { f_scope.applied = scope_prefix; break; }
            }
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
            // Cached connection (see handle_repository_search): no per-call
            // store open in the cross-repository loop.
            knowledge_store::KnowledgeStore* cached = repository::cached_repo_store(info.root_path);
            if (!cached) continue;
            knowledge_store::KnowledgeStore& repo_store = *cached;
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
        call_resolver::Options caller_options;
        auto caller_graph = dependency_graph::get_call_graph(store, repo_id, name, /*outbound=*/false,
                                                              caller_options);
        json callers = json::array();
        json caller_edges = json::array();
        for (const auto& edge : caller_graph.edges) {
            std::string via;
            if (!edge.via.empty()) via = " via " + edge.via;
            else if (edge.receiver_kind == "named" && !edge.receiver.empty()) via = " via " + edge.receiver;
            callers.push_back(edge.caller + " (" + edge.caller_file + ")" + via);
            json item = {
                {"caller", edge.caller},
                {"caller_file", edge.caller_file},
                {"callee", edge.callee_display},
                {"resolution", call_resolver::resolution_state_name(edge.state)},
                {"match_mode", call_resolver::tier_name(caller_graph.query_tier)},
                {"call_line", edge.call_line},
                {"via", edge.via.empty() && edge.receiver_kind == "named" ? edge.receiver : edge.via},
                {"candidates", edge.candidates}
            };
            if (edge.reason != call_resolver::UnresolvedReason::none)
                item["reason"] = call_resolver::unresolved_reason_name(edge.reason);
            caller_edges.push_back(std::move(item));
        }
        result["callers"] = std::move(callers);
        result["caller_edges"] = std::move(caller_edges);
        if (!caller_graph.failure.empty()) {
            result["caller_graph_complete"] = false;
            result["caller_graph_error"] = caller_graph.failure;
        }
    }
    paginate_array(result["symbols"], arguments, result, "symbols", 50);
    if (result.contains("callers"))
        paginate_array(result["callers"], arguments, result, "callers", 50);
    if (result.contains("caller_edges"))
        paginate_array(result["caller_edges"], arguments, result, "caller_edges", 50);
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
        invalidate_repo_coverage_cache(repo_id);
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

    // MCP-03: which level answers this call. A level, not a size: an agent that
    // wants a signature or a cached summary used to receive (and pay for) the
    // whole file because that was the only shape this tool had.
    static const std::vector<std::string> kModes = {"outline", "metadata", "signature",
                                                    "summary", "source", "full"};
    const ReadMode read = resolve_read_mode(arguments, kModes, "outline", "source");
    const std::string& mode = read.mode;
    result["mode"] = mode;
    result["mode_decided_by"] = read.decided_by;

    bool want_symbols = false;  // identity inventory (no signature text)
    bool want_signature = false;
    bool want_summary_text = false;
    bool want_summary_state = false;
    bool want_content = false;
    if (mode == "full") {
        want_symbols = want_signature = want_summary_text = want_summary_state = want_content = true;
    } else if (mode == "outline") {
        want_symbols = want_summary_state = true;
    } else if (mode == "signature") {
        want_symbols = want_signature = true;
    } else if (mode == "summary") {
        want_summary_text = want_summary_state = want_symbols = true;
    } else if (mode == "source") {
        want_content = true;
    }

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

    // MCP-04: the symbol inventory carries the identity a per-symbol tool needs,
    // so the cheap levels of this tool are actually useful — an agent can pick a
    // symbol it already has knowledge about, or pass the name it sees straight to
    // symbol_summary / symbol_source. `symbol` is the composite key's qualified
    // spelling; symbol_id is never exposed as a reference (SUM-01: index_snapshot
    // recreates those rows on every re-index, so they identify nothing).
    //
    // list_file_symbol_regions replaces the two hand-written queries that used to
    // sit here: they selected name/type/lines/scope only, which is why the identity
    // columns (qualified_name, signature, body_hash) that the index already stores
    // were invisible to the agent, and it duplicated the region SQL in three places.
    auto regions = repo_id.empty()
                       ? symbol_index::list_file_symbol_regions_by_path(store, abs_path)
                       : symbol_index::list_file_symbol_regions(store, repo_id, abs_path);
    if (store.last_query_failed()) {
        // DB-01: an empty inventory from a failed read is not 'this file has no
        // symbols'. Say which it is rather than reporting a confident outline of
        // an unknowable file. The content itself is still readable below.
        result["symbol_inventory_error"] = store.get_error();
        regions.clear();
    }
    if (want_symbols || want_signature) {
        for (const auto& region : regions) {
            json entry{{"symbol", region.qualified_name},
                       {"name", region.name},
                       {"qualified_name", region.qualified_name},
                       {"symbol_type", region.symbol_type},
                       {"type", region.symbol_type}, // kept: pre-MCP-04 callers read "type"
                       {"start_line", region.start_line},
                       {"end_line", region.end_line},
                       {"scope", region.scope}};
            if (want_signature) entry["signature"] = region.signature.empty() ? region.name : region.signature;
            if (region.has_body_hash) entry["body_hash"] = region.body_hash;
            else entry["body_hash_verified"] = false; // pre-SUM-01 row: never assumed valid
            result["symbols"].push_back(entry);
        }
        paginate_array(result["symbols"], arguments, result, "symbols", 50);
        if (result.contains("symbols")) result["has_symbols"] = !result["symbols"].empty();
    }

    // Valid cached summary, with its provenance (SUM-04): the text is DERIVED
    // knowledge, attached to this file's content hash, so the reader must be able
    // to tell how current and how verified it is instead of treating it as source.
    //
    // MCP-03 splits the two halves of that: the STATE (is there a usable claim for
    // this file, and for each of its symbols?) is reported by every mode except
    // 'source'/'metadata', because it is what tells an agent to stop reading; the
    // TEXT is only paid for by 'summary' and 'full'.
    summary_store::FileSummaryInfo summary_info;
    std::string summary = summary_store::get_file_summary(store, repo_id, abs_path, summary_info);
    if (want_summary_state) {
        if (summary.empty()) {
            result["summary_status"] = summary_info.status;
            if (summary_info.has_summary_row) result["summary_stale"] = true;
        } else {
            result["summary_status"] = summary_info.status;
        }
    }
    if (want_summary_text && !summary.empty()) {
        result["summary"] = summary;
        result["summary_state"] = summary_info.status;
        result["summary_verification_state"] = summary_info.verification_state;
        if (!summary_info.model_version.empty()) result["summary_model_version"] = summary_info.model_version;
        if (!summary_info.prompt_version.empty()) result["summary_prompt_version"] = summary_info.prompt_version;
    }

    // MCP-03/IDX-04: the per-symbol states, which is where AI-Tools actually saves
    // tokens — a symbol with a valid summary needs no source read at all. State
    // only (no text) unless the mode asked for text.
    if (want_summary_state && !repo_id.empty() && !regions.empty() &&
        result.value("index_status", "") == "fresh") {
        auto inventory = summary_store::list_symbol_summaries(store, repo_id, abs_path);
        if (!inventory.empty()) {
            for (const auto& row : inventory) {
                json entry{{"symbol", row.region.qualified_name},
                          {"symbol_type", row.region.symbol_type},
                          {"summary", row.has_valid_summary ? "valid"
                                                           : (row.has_stale_summary ? "stale" : "none")}};
                if (row.has_valid_summary) {
                    entry["verification_state"] = row.verification_state;
                    if (want_summary_text && !row.summary_text.empty()) entry["text"] = row.summary_text;
                }
                result["symbol_summary_states"].push_back(entry);
            }
            paginate_array(result["symbol_summary_states"], arguments, result, "symbol_summary_states", 50);
        }
    }

    // MCP-03: the source. A range is honored exactly as before; WITHOUT a range it
    // is the whole file, which is a deliberate opt-in ('mode":"full", or a bare
    // 'source') and is named as such, because `outline` is what a caller gets by
    // default now and a whole file must never arrive silently.
    int start_line = arguments.contains("start_line") ? arguments["start_line"].get<int>() : 1;
    int end_line = arguments.contains("end_line") ? arguments["end_line"].get<int>() : -1;
    if (start_line < 1) return tool_error("start_line must be >= 1");
    if (end_line != -1 && end_line < start_line) return tool_error("end_line must be >= start_line");

    if (want_content) {
        auto lines = file_utils::read_lines(abs_path, start_line, end_line);
        std::string content;
        for (size_t i = 0; i < lines.size(); ++i) {
            content += lines[i];
            if (i + 1 < lines.size()) content += "\n";
        }
        const int64_t total = static_cast<int64_t>(content.size());
        const int64_t cap = output_byte_cap();
        if (cap >= 0 && total > cap) {
            // Capping must be visible: a body cut in half and presented as the
            // whole is a wrong answer, not a cheaper one (same honesty rule as
            // execute's output cap, SEC-01).
            content = content.substr(0, static_cast<size_t>(cap));
            result["content_truncated"] = true;
            result["content_bytes_total"] = total;
            result["content_bytes_returned"] = cap;
            // How many lines fit inside the cap: the exact place to resume from.
            int resumable = start_line;
            int64_t bytes = 0;
            for (size_t i = 0; i < lines.size(); ++i) {
                const int64_t next = static_cast<int64_t>(lines[i].size()) + 1;
                if (bytes + next > cap) break;
                bytes += next;
                ++resumable;
            }
            result["hint"] = "Content capped at " + std::to_string(cap) + " of " + std::to_string(total) +
                             " bytes. Read the rest with start_line=" + std::to_string(resumable) +
                             " (mode 'source'), or raise AI_TOOLS_FILE_CONTENT_MAX_BYTES.";
        } else if (!arguments.contains("start_line") && !arguments.contains("end_line")) {
            result["hint"] = "mode 'source' without a range returned the whole file (" +
                             std::to_string(lines.size()) + " lines). For less output: file_content with "
                             "mode 'outline' (identity + summary states), or symbol_source for one "
                             "symbol's body (symbol_summary first: a valid per-symbol summary needs no "
                             "source read at all).";
        }
        result["content"] = content;
        result["returned_lines"] = static_cast<int>(lines.size());
    } else {
        result["content_omitted"] = true;
        result["returned_lines"] = 0;
        if (mode == "outline") {
            result["hint"] = "No file text returned (mode 'outline'): metadata, symbol identities with "
                             "their line ranges and body hashes, and each symbol's summary state. Ask "
                             "mode 'source' with start_line/end_line for a range, symbol_source for one "
                             "symbol's body, or mode 'summary' for cached summaries before reading.";
        }
    }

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

// MCP-03/MCP-04: `symbol_source` answers the two questions the file-level tools
// could only answer badly before: "what exactly is this symbol?" (identity only,
// mode 'metadata') and "show me this symbol's body" (mode 'source'). Both select
// through the same composite identity every per-symbol tool uses
// (file_path + qualified_name + symbol_type), never through a name guess.
//
// Deliberately NOT behind ensure_repo_indexed(): the question is about one file's
// region, and a per-file answer does not depend on whether the repository as a
// whole has been scanned — the same rule symbol_summary already follows. What it
// DOES depend on is whether this file's index still matches the bytes on disk,
// which read_symbol_source() establishes by content hash (IDX-03/IDX-04) instead
// of assuming it.
std::string handle_symbol_source(const ToolContext& ctx) {
    PERF_SCOPE("handler.symbol_source");
    const json& arguments = ctx.arguments;
    const std::string& repo_id = ctx.repo_id;
    knowledge_store::KnowledgeStore& store = ctx.store;
    const repository::RepoInfo& repo = ctx.repo;

    if (repo_id.empty()) return tool_error("symbol_source requires repo_id");

    const std::string file_path = guarded_path(repo, arguments["file_path"].get<std::string>());
    if (file_path.empty())
        return tool_error("Path escapes repository boundary: " + arguments["file_path"].get<std::string>());
    const std::string symbol = arguments["symbol"].get<std::string>();
    if (symbol.empty()) return tool_error("symbol_source symbol must not be empty");
    const std::string symbol_type =
        arguments.contains("symbol_type") ? arguments["symbol_type"].get<std::string>() : std::string();

    static const std::vector<std::string> kModes = {"source", "metadata"};
    const ReadMode mode = resolve_read_mode(arguments, kModes, "source", "source");

    // Dep-03: same single update entry point as every other per-file tool. A
    // symbol read is a per-file read, so a file changed outside this server is
    // re-parsed here (through index_snapshot) and its dependents invalidated,
    // instead of answering from the superseded index.
    indexer::UpdateReport refreshed;
    if (indexer::needs_indexing(store, file_path, repo_id)) {
        invalidate_repo_coverage_cache(repo_id);
        refreshed = indexer::index_file(store, file_path, repo_id);
    }

    auto source = symbol_index::read_symbol_source(store, repo_id, file_path, symbol, symbol_type);

    json out = {{"path", file_path},
                {"repo_id", repo_id},
                {"symbol_mode", mode.mode},
                {"mode_decided_by", mode.decided_by}};

    auto status_of = [](symbol_index::SymbolStaleness staleness) -> std::string {
        // The documented vocabulary is the one symbol_summary already publishes
        // (symbol_index keeps the enum and never invents strings), so the two
        // per-symbol tools cannot disagree about the same state.
        using S = symbol_index::SymbolStaleness;
        switch (staleness) {
            case S::file_index_stale:   return std::string(summary_store::symbol_status::kStaleFile);
            case S::file_unindexable:   return std::string(summary_store::symbol_status::kNotIndexable);
            case S::symbol_not_indexed: return std::string(summary_store::symbol_status::kNotFound);
            case S::file_not_indexed:   return std::string(summary_store::symbol_status::kNoFile);
            case S::ambiguous:          return std::string(summary_store::symbol_status::kAmbiguous);
            case S::read_failed:        return std::string(summary_store::summary_status::kReadFailed);
            case S::none:               break;
        }
        return std::string(summary_store::symbol_status::kOk);
    };

    if (!source.ok) {
        const std::string status = status_of(source.staleness);
        out["symbol"] = symbol;
        out["status"] = status;
        out["found"] = false;
        if (!source.candidates.empty()) {
            json items = json::array();
            for (const auto& c : source.candidates)
                items.push_back({{"symbol", c.qualified_name},
                                 {"name", c.name},
                                 {"symbol_type", c.symbol_type},
                                 {"start_line", c.start_line},
                                 {"end_line", c.end_line}});
            out["candidates"] = items;
            out["hint"] = "Several symbols match this name (overload, same name in different scopes). "
                          "Repeat with one qualified symbol from candidates, or add symbol_type to filter.";
        } else if (source.staleness == symbol_index::SymbolStaleness::symbol_not_indexed) {
            auto symbols = symbol_index::list_file_symbol_regions(store, repo_id, file_path);
            json items = json::array();
            for (size_t i = 0; i < symbols.size() && i < 25; ++i)
                items.push_back({{"symbol", symbols[i].qualified_name},
                                 {"symbol_type", symbols[i].symbol_type},
                                 {"start_line", symbols[i].start_line}});
            out["available_symbols"] = items;
            out["hint"] = "No indexed symbol with this name in this file. Read one of available_symbols "
                          "(qualified names) instead of guessing.";
        } else if (source.staleness == symbol_index::SymbolStaleness::file_not_indexed) {
            out["hint"] = "This file has no live index record. Re-index it (index tool with file_path) "
                          "and read again.";
        } else if (source.staleness == symbol_index::SymbolStaleness::file_unindexable) {
            out["hint"] = "This file's type is outside the index (no parser owns this extension), so it "
                          "has no symbols to read. Read such a file with file_content (mode 'source').";
        } else if (source.staleness == symbol_index::SymbolStaleness::file_index_stale) {
            out["hint"] = "The file's bytes on disk no longer match its index record: its stored line "
                          "ranges may not be this symbol's region anymore, so no body was returned. "
                          "Call the index tool with file_path and read again.";
        } else {
            out["hint"] = "The file or its index could not be read. Check the path and retry.";
        }
        attach_dependents_report(out, refreshed);
        out["index_status"] = "index_stale";
        return tool_result(out);
    }

    out["found"] = true;
    out["status"] = summary_store::symbol_status::kOk;
    out["symbol"] = source.ref.qualified_name;
    out["name"] = source.name;
    out["qualified_name"] = source.ref.qualified_name;
    out["symbol_type"] = source.ref.symbol_type;
    out["match_type"] = source.match_type;
    out["start_line"] = source.ref.start_line;
    out["end_line"] = source.ref.end_line;
    out["body_hash"] = source.ref.body_hash;
    out["body_hash_verified"] = source.ref.body_hash_verified;
    out["index_status"] = "fresh"; // proven by content hash inside read_symbol_source (IDX-03/IDX-04)
    if (!source.scope.empty()) out["scope"] = source.scope;
    if (!source.ref.signature.empty()) out["signature"] = source.ref.signature;

    if (mode.mode == "source") {
        out["content"] = source.body;
        out["returned_lines"] = source.ref.end_line - source.ref.start_line + 1;
        // A symbol's region is bounded by the parser, so the cap rarely bites.
        // When it does (a generated body or a whole-file symbol), the truncation
        // is reported with the real size and the recovery range (MCP-03: never a
        // partial body presented as the complete one).
        const int64_t total = static_cast<int64_t>(source.body.size());
        const int64_t cap = output_byte_cap();
        if (cap >= 0 && total > cap) {
            out["content"] = source.body.substr(0, static_cast<size_t>(cap));
            out["content_truncated"] = true;
            out["content_bytes_total"] = total;
            out["content_bytes_returned"] = cap;
            out["hint"] = "The symbol's body was capped at " + std::to_string(cap) + " of " +
                          std::to_string(total) + " bytes. Read the remainder with file_content "
                          "(mode 'source') using a start_line above the returned prefix, or raise "
                          "AI_TOOLS_FILE_CONTENT_MAX_BYTES.";
        } else if (!source.ref.body_hash_verified) {
            out["hint"] = "This index record predates the stored body-hash column: body_hash was measured "
                          "from the verified content for this answer but is not yet a persisted claim "
                          "(body_hash_verified:false). Re-index the file to store it.";
        }
    } else {
        out["hint"] = "Identity only (mode 'metadata'): no symbol body was returned. Omit mode to read "
                      "the body, or use symbol_summary first — a valid summary answers most questions "
                      "without any source read.";
    }

    attach_dependents_report(out, refreshed);
    return tool_result(out);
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
        bool include_edges = arguments.value("include_edges", false);

        json result = {{"symbol", symbol}};
        // A call-graph query reads the persisted index: ensure it exists,
        // otherwise an empty result would look like "no callers" instead
        // of "not indexed".
        if (!ensure_repo_indexed(store, repo_id, repo, result)) return tool_result(result);

        call_resolver::Options opt;

        call_resolver::CallGraphResult callers_graph;
        call_resolver::CallGraphResult callees_graph;

        if (direction == "in" || direction == "both")
            callers_graph = dependency_graph::get_call_graph(store, repo_id, symbol, /*outbound=*/false, opt);
        if (direction == "out" || direction == "both")
            callees_graph = dependency_graph::get_call_graph(store, repo_id, symbol, /*outbound=*/true, opt);
        if (!callers_graph.failure.empty() || !callees_graph.failure.empty()) {
            const std::string& failure = !callers_graph.failure.empty()
                                             ? callers_graph.failure
                                             : callees_graph.failure;
            return tool_error("Call graph query failed: " + failure);
        }

        // Format callers and callees strings
        auto format_edge_via = [](const call_resolver::CallEdge& e) -> std::string {
            if (!e.via.empty()) return " via " + e.via;
            if (e.receiver_kind == "named" && !e.receiver.empty()) return " via " + e.receiver;
            return "";
        };

        if (direction == "out" || direction == "both") {
            std::vector<std::string> callees_list;
            for (const auto& e : callees_graph.edges) {
                callees_list.push_back(e.callee_display + " (" + e.caller_file + ")" + format_edge_via(e));
            }
            result["callees"] = json(callees_list);
        }
        if (direction == "in" || direction == "both") {
            std::vector<std::string> callers_list;
            for (const auto& e : callers_graph.edges) {
                callers_list.push_back(e.caller + " (" + e.caller_file + ")" + format_edge_via(e));
            }
            result["callers"] = json(callers_list);
        }

        // Determine primary query tier for match_mode
        call_resolver::Tier effective_tier = call_resolver::Tier::substring;
        if (direction == "in") {
            effective_tier = callers_graph.query_tier;
        } else if (direction == "out") {
            effective_tier = callees_graph.query_tier;
        } else {
            // "both": pick the stronger tier with edges, or callers
            if (!callers_graph.edges.empty() && callees_graph.edges.empty())
                effective_tier = callers_graph.query_tier;
            else if (callers_graph.edges.empty() && !callees_graph.edges.empty())
                effective_tier = callees_graph.query_tier;
            else if (!callers_graph.edges.empty() && !callees_graph.edges.empty())
                effective_tier = std::min(callers_graph.query_tier, callees_graph.query_tier);
            else
                effective_tier = callers_graph.query_tier;
        }
        result["match_mode"] = call_resolver::tier_name(effective_tier);
        if (effective_tier == call_resolver::Tier::substring) {
            result["hint"] = "Call graph matched by substring: verify the qualified symbol before treating it as an exact hit.";
        }

        // Aggregate resolution state across all returned edges
        bool is_ambiguous = callers_graph.ambiguous || callees_graph.ambiguous;
        result["ambiguous"] = is_ambiguous;

        std::vector<const call_resolver::CallEdge*> all_edges;
        if (direction == "in" || direction == "both")
            for (const auto& e : callers_graph.edges) all_edges.push_back(&e);
        if (direction == "out" || direction == "both")
            for (const auto& e : callees_graph.edges) all_edges.push_back(&e);

        if (all_edges.empty()) {
            result["resolution"] = "none";
        } else if (is_ambiguous) {
            result["resolution"] = "ambiguous";
        } else {
            auto aggregate_state = [](call_resolver::ResolutionState state) -> const char* {
                switch (state) {
                    case call_resolver::ResolutionState::resolved_declared:
                    case call_resolver::ResolutionState::resolved_via_declaration_initializer:
                        return "declared";
                    case call_resolver::ResolutionState::resolved_base_declared:
                        return "declared_base";
                    case call_resolver::ResolutionState::narrowed_arity:
                        return "narrowed_arity";
                    case call_resolver::ResolutionState::ambiguous_candidates:
                        return "ambiguous";
                    case call_resolver::ResolutionState::spelling:
                    case call_resolver::ResolutionState::unresolved:
                    case call_resolver::ResolutionState::legacy_unknown:
                        return "spelling";
                }
                return "spelling";
            };
            auto first_state = all_edges[0]->state;
            bool uniform = true;
            for (const auto* e : all_edges) {
                if (aggregate_state(e->state) != aggregate_state(first_state)) { uniform = false; break; }
            }
            if (uniform) {
                result["resolution"] = aggregate_state(first_state);
            } else {
                result["resolution"] = "mixed";
            }
        }

        // Aggregate candidates
        json candidates_json = json::array();
        ankerl::unordered_dense::set<std::string> seen_cands;
        auto add_candidate = [&](const std::string& c) {
            if (seen_cands.insert(c).second) candidates_json.push_back(c);
        };
        for (const auto& c : callers_graph.candidates)
            add_candidate(c.file_path + " | " + c.qualified_name + " (" + c.symbol_type + ")");
        for (const auto& c : callees_graph.candidates)
            add_candidate(c.file_path + " | " + c.qualified_name + " (" + c.symbol_type + ")");
        for (const auto* e : all_edges)
            for (const auto& c : e->candidates) add_candidate(c);
        result["candidates"] = candidates_json;

        // Unresolved reason aggregate counts
        std::map<std::string, int> reason_counts;
        for (const auto* e : all_edges) {
            if (e->reason != call_resolver::UnresolvedReason::none) {
                reason_counts[call_resolver::unresolved_reason_name(e->reason)]++;
            }
        }
        json unresolved_reasons_json = json::array();
        for (const auto& [r_name, r_cnt] : reason_counts) {
            unresolved_reasons_json.push_back({{"reason", r_name}, {"count", r_cnt}});
        }
        result["unresolved_reasons"] = unresolved_reasons_json;

        // Documented fixed limitation string
        result["limitation"] = "Overload by argument type, dispatch beyond declared bases, auto/typedef deduction, template args, function pointers, and indirect calls are not resolved; type resolution is C/C++/CUDA only (Python and regex are spelling-only).";

        // Structured edges array (when include_edges is requested)
        if (include_edges) {
            json edges_json = json::array();
            for (const auto* e : all_edges) {
                const std::string via = !e->via.empty()
                                            ? e->via
                                            : (e->receiver_kind == "named" ? e->receiver : std::string());
                json edge_item = {
                    {"caller", e->caller},
                    {"caller_file", e->caller_file},
                    {"callee", e->callee_display},
                    {"receiver", e->receiver},
                    {"receiver_kind", e->receiver_kind},
                    {"call_kind", e->call_kind},
                    {"call_line", e->call_line},
                    {"arg_count", e->arg_count},
                    {"state", call_resolver::resolution_state_name(e->state)},
                    {"resolution", call_resolver::resolution_state_name(e->state)},
                    {"candidates", e->candidates},
                    {"via", via}
                };
                if (e->reason != call_resolver::UnresolvedReason::none) {
                    edge_item["reason"] = call_resolver::unresolved_reason_name(e->reason);
                }
                if (!e->resolved_qualified_name.empty()) {
                    edge_item["resolved_qualified_name"] = e->resolved_qualified_name;
                }
                edges_json.push_back(edge_item);
            }
            result["edges"] = edges_json;
            paginate_array(result["edges"], arguments, result, "edges", 100);
        }

        if (result.contains("callees"))
            paginate_array(result["callees"], arguments, result, "callees", 100);
        if (result.contains("callers"))
            paginate_array(result["callers"], arguments, result, "callers", 100);

        // MCP-01/MCP-02: depth>1 is a file-graph property (transitive
        // include/import). The call graph (PAR-02) resolves direct edges only
        // — by the call-site spelling recorded at indexing time (qualified
        // name + receiver), not by type analysis — so a caller asking for
        // depth>1 here gets direct edges and is TOLD so, instead of seeing an
        // unlabelled result it may believe is transitive — the same honesty
        // the file branch now shows.
        if (arguments.contains("depth")) {
            const int symbol_depth = arguments["depth"].get<int>();
            if (symbol_depth > 1) {
                result["depth"] = symbol_depth;
                result["depth_applied"] = 1;
                result["depth_not_applied"] = true;
                result["depth_hint"] = "depth>1 traverses include/import edges between files; the "
                                       "call graph resolves direct call edges between symbols only "
                                       "(qualified-name + receiver resolution; syntactic, not type-"
                                       "semantic). Call dependency_graph with file_path for "
                                       "transitive file reachability.";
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
        invalidate_repo_coverage_cache(repo_id);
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
