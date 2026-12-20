// Mutating tool handlers: summary, symbol summary, index, edit, execute.

#include "server/tools_internal.h"

#include "engine/indexer.h"
#include "engine/summary_store.h"
#include "engine/symbol_index.h"
#include "utils/file_utils.h"
#include "utils/path_utils.h"
#include "utils/perf_metrics.h"
#include "utils/process_runner.h"

#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

namespace tools {

std::string handle_summary(const ToolContext& ctx) {
    PERF_SCOPE("handler.summary");
    const json& arguments = ctx.arguments;
    const std::string& repo_id = ctx.repo_id;
    knowledge_store::KnowledgeStore& store = ctx.store;
    const repository::RepoInfo& repo = ctx.repo;

    if (repo_id.empty()) return tool_error("summary requires repo_id");
    if (!arguments.contains("write") &&
        (arguments.contains("model_version") || arguments.contains("prompt_version")))
        return tool_error("summary model_version and prompt_version describe a generated summary and "
                          "are accepted only with write.");

    if (arguments.contains("file_path")) {
        std::string file_path = guarded_path(repo, arguments["file_path"].get<std::string>());
        if (file_path.empty()) return tool_error("Invalid file path");

        // A summary is attached to the file's indexed content hash, so the
        // file must exist in the index. Self-heal a stale/missing entry; if
        // the file type is not indexable, report it instead of silently
        // claiming the summary was stored. The self-heal goes through the one
        // update entry point, so a file whose content changed here also
        // invalidates what was derived from the superseded version (DEP-03).
        indexer::UpdateReport refresh;
        if (indexer::needs_indexing(store, file_path, repo_id)) {
            invalidate_repo_coverage_cache(repo_id);
            refresh = indexer::index_file(store, file_path, repo_id);
        }
        auto indexed = store.query("SELECT file_id FROM files WHERE repo_id = ? AND path = ?", repo_id, file_path);
        if (indexed.empty()) {
            // DB-01: distinguish 'not indexable' (skip: unsupported type or
            // unreadable) from 'indexing failed' (a storage failure rolled the
            // write back): the recovery step is different (re-scan, not give-up).
            if (!refresh.indexed && !refresh.skipped_language && !refresh.unreadable)
                return tool_error("Index update failed for " + file_path + " (" +
                                  (refresh.error.empty() ? "storage failure" : refresh.error) +
                                  "): cannot attach a summary to knowledge that was not written. "
                                  "Call the index tool with file_path and retry.");
            return tool_error("File is not indexable (unsupported type or unreadable); cannot attach a summary: " + file_path);
        }

        const std::string model_version = arguments.contains("model_version")
                                              ? arguments["model_version"].get<std::string>() : std::string();
        const std::string prompt_version = arguments.contains("prompt_version")
                                              ? arguments["prompt_version"].get<std::string>() : std::string();

        if (arguments.contains("write")) {
            // DB-01: store_file_summary is transactional and reports failure.
            // On false nothing was applied — reporting {"stored":true} would
            // make the agent believe a summary exists when it does not.
            if (!summary_store::store_file_summary(store, repo_id, file_path,
                                                   arguments["write"].get<std::string>(),
                                                   model_version, prompt_version))
                return tool_error("Failed to store summary for " + file_path +
                                  " (storage failure): the previous summary was not replaced.");
            json written = {{"stored", true}, {"path", file_path},
                            {"summary_status", summary_store::summary_status::kOk},
                            // A write claims the text; nobody has verified it yet.
                            {"verification_state", "unverified"}};
            if (!model_version.empty()) written["model_version"] = model_version;
            if (!prompt_version.empty()) written["prompt_version"] = prompt_version;
            attach_dependents_report(written, refresh);
            return tool_result(written);
        }
        summary_store::FileSummaryInfo info;
        std::string summary = summary_store::get_file_summary(store, repo_id, file_path, info);
        json read_out = {{"path", file_path},
                         {"summary", summary},
                         {"valid", !summary.empty()},
                         {"summary_status", info.status}};
        if (!summary.empty()) read_out["content_hash"] = info.content_hash;
        if (!info.stored_hash.empty()) read_out["stored_content_hash"] = info.stored_hash;
        if (info.has_summary_row) {
            read_out["verification_state"] = info.verification_state;
            read_out["created_at"] = info.created_at;
            if (!info.model_version.empty()) read_out["model_version"] = info.model_version;
            if (!info.prompt_version.empty()) read_out["prompt_version"] = info.prompt_version;
        }
        if (info.status == summary_store::summary_status::kOk) {
            read_out["hint"] = "valid means this text describes the file's current content hash; it "
                               "is derived knowledge, not the source. For per-function knowledge use "
                               "the symbol_summary tool.";
        } else if (info.status == summary_store::summary_status::kStaleFile) {
            read_out["hint"] = "A stored summary exists but describes a different version of this "
                               "file (stored_content_hash is not the file's current hash): re-read the "
                               "file and store an updated summary, which re-attaches to the current "
                               "content hash.";
        } else if (info.status == summary_store::summary_status::kNone) {
            read_out["hint"] = "No summary stored for this file yet: read it, then store one.";
        } else if (info.status == summary_store::summary_status::kInvalidated) {
            read_out["hint"] = "A stored summary matches this file's current content hash but a cache "
                               "invalidation or a tombstone reaped it: it is not served until the next "
                               "re-index of the file revalidates it. Call the index tool with file_path "
                               "(or let a repository scan settle the index); the claim comes back without "
                               "being rewritten. Storing a new summary also works and re-anchors it.";
        } else if (info.status == summary_store::summary_status::kReadFailed) {
            read_out["hint"] = "The stored summary could not be read (storage error): not the same as "
                               "'no summary stored'. Retry after an index scan.";
        }
        attach_dependents_report(read_out, refresh);
        return tool_result(read_out);
    }

    // ---- repository-level summary (SUM-02) ----
    //
    // The claim is anchored to the repository KNOWLEDGE REVISION: a hash of every
    // live file record's content_hash. repo_id is not a version (it never
    // changes), so storing and re-verifying repo_id — the shape this tool used to
    // have — kept a repository summary readable forever, whatever the files,
    // symbols and dependencies it described had since become.
    //
    // What makes the state readable instead of guessable:
    //   - knowledge_revision / stored_content_hash make the drift measurable;
    //   - summary_status distinguishes 'nothing stored' from 'a claim exists that
    //     describes a superseded revision' from 'nothing indexed yet' — the IDX-04
    //     rule, an unreadable claim must never look like an empty result;
    //   - index_coverage says whether that revision still describes the repository
    //     ON DISK. A matching revision proves 'summary matches the index', not
    //     'summary matches the filesystem', and the two are reported side by side
    //     instead of one being assumed from the other. Repo summaries do not go
    //     through the coverage gate on purpose: reading a stored overview must not
    //     cost a full repository scan.
    const std::string model_version = arguments.contains("model_version")
                                          ? arguments["model_version"].get<std::string>() : std::string();
    const std::string prompt_version = arguments.contains("prompt_version")
                                          ? arguments["prompt_version"].get<std::string>() : std::string();

    if (arguments.contains("write")) {
        summary_store::RepoSummaryInfo info;
        // DB-01: the repo summary write is checked: on failure nothing was
        // stored, and {"stored":true} would be a false claim.
        if (!summary_store::store_repo_summary(store, repo_id, arguments["write"].get<std::string>(),
                                               model_version, prompt_version, &info)) {
            json failed = {{"stored", false},
                           {"repo_id", repo_id},
                           {"summary_status", info.status}};
            if (info.status == summary_store::summary_status::kNoRecords) {
                failed["hint"] = "The repository has no live indexed records, so there is no "
                                 "knowledge version to summarize. Call the index tool with repo_id "
                                 "first, then store the summary.";
            } else if (info.status == summary_store::summary_status::kReadFailed) {
                failed["hint"] = "The repository knowledge revision could not be measured (storage "
                                 "error): nothing was written. Retry after an index scan.";
            } else {
                failed["hint"] = "Storage failure: the summary was not saved and no previous summary "
                                 "was replaced. Retry.";
            }
            return tool_result(failed);
        }
        json written = {{"stored", true},
                        {"repo_id", repo_id},
                        {"summary_status", summary_store::summary_status::kOk},
                        {"knowledge_revision", info.knowledge_revision},
                        // A write claims the text; nobody has verified it yet.
                        {"verification_state", "unverified"}};
        if (!model_version.empty()) written["model_version"] = model_version;
        if (!prompt_version.empty()) written["prompt_version"] = prompt_version;
        report_index_coverage(store, repo_id, written);
        written["hint"] = "read back with the summary tool (repo_id, no file_path, no write). The "
                          "claim is valid exactly while knowledge_revision equals the revision the "
                          "index holds, and becomes valid again if a previously summarized state of "
                          "the repository returns. index_coverage says whether that revision still "
                          "describes the repository on disk.";
        return tool_result(written);
    }

    summary_store::RepoSummaryInfo info;
    std::string summary = summary_store::get_repo_summary(store, repo_id, info);
    json read_out = {{"repo_id", repo_id},
                     {"summary", summary},
                     {"valid", !summary.empty()},
                     {"summary_status", info.status},
                     {"knowledge_revision", info.knowledge_revision}};
    if (info.has_summary_row) {
        read_out["stored_content_hash"] = info.stored_revision;
        read_out["verification_state"] = info.verification_state;
        read_out["created_at"] = info.created_at;
        if (!info.model_version.empty()) read_out["model_version"] = info.model_version;
        if (!info.prompt_version.empty()) read_out["prompt_version"] = info.prompt_version;
    }
    report_index_coverage(store, repo_id, read_out);
    if (info.status == summary_store::summary_status::kOk) {
        read_out["hint"] = "valid means this text describes the knowledge the index holds at "
                           "knowledge_revision; it is derived knowledge, not the source. "
                           "index_coverage says whether that revision still matches the repository on "
                           "disk.";
    } else if (info.status == summary_store::summary_status::kStaleRepo) {
        read_out["hint"] = "A stored repository summary describes a SUPERSEDED knowledge version: it "
                           "was written at stored_content_hash, the index now stands at "
                           "knowledge_revision. The outdated text is not returned because it would "
                           "misdescribe the repository. Read the repository overview (repo index "
                           "resource, symbol_search, file_tree) and store an updated summary.";
    } else if (info.status == summary_store::summary_status::kInvalidated) {
        read_out["hint"] = "A stored repository summary matches the current knowledge revision but a "
                           "reap in the index marked it invalid: it is not served until a repository "
                           "scan or a file re-index settles the index again. Store an updated summary "
                           "to make it readable now.";
    } else if (info.status == summary_store::summary_status::kNone) {
        read_out["hint"] = "No repository summary stored yet: read the repo index resource, then "
                           "store one with the summary tool (repo_id, no file_path, write).";
    } else if (info.status == summary_store::summary_status::kReadFailed) {
        read_out["hint"] = "The stored summary or the knowledge revision could not be read (storage "
                           "error): not the same as 'no summary stored'. Retry after an index scan.";
    }
    return tool_result(read_out);
}

// SUM-01 — summaries per symbol.
//
// Three modes, chosen by which arguments are present:
//   write  : file_path + symbol + write
//   read   : file_path + symbol
//   list   : file_path (every symbol of that file, with its state)
//            no file_path (every indexed symbol of the repository with a summary)
//
// The point of the tool is that a symbol's knowledge is answerable without
// reading its body, and that a missing/outdated summary is stated as such —
// never an empty result indistinguishable from 'no such symbol' (the IDX-04
// lesson applied to knowledge instead of coverage).
std::string handle_symbol_summary(const ToolContext& ctx) {
    PERF_SCOPE("handler.symbol_summary");
    const json& arguments = ctx.arguments;
    const std::string& repo_id = ctx.repo_id;
    knowledge_store::KnowledgeStore& store = ctx.store;
    const repository::RepoInfo& repo = ctx.repo;

    if (repo_id.empty()) return tool_error("symbol_summary requires repo_id");

    const bool has_file = arguments.contains("file_path");
    const bool has_symbol = arguments.contains("symbol") &&
                            !arguments["symbol"].get<std::string>().empty();
    const bool has_write = arguments.contains("write");
    const std::string symbol_type =
        arguments.contains("symbol_type") ? arguments["symbol_type"].get<std::string>() : std::string();

    if (!has_write && (arguments.contains("model_version") || arguments.contains("prompt_version")))
        return tool_error("symbol_summary model_version and prompt_version describe a generated summary "
                          "and are accepted only with write.");
    if ((has_symbol || has_write) && (arguments.contains("limit") || arguments.contains("offset")))
        return tool_error("symbol_summary limit and offset paginate list/inventory modes only; omit symbol "
                          "to list symbols or summaries.");

    // ---- repo-wide listing: every stored symbol summary that still matches a
    // live symbol. Reads the persisted index across the whole repository, so it
    // goes through the coverage gate like the other repo-level queries (IDX-01):
    // without a certified full scan, 'this summary still matches' could not be
    // claimed, and an envelope of matches from a partial index would be exactly
    // the silent-partial-result shape that gate exists to prevent. ----
    if (!has_file) {
        if (has_write)
            return tool_error("symbol_summary write requires file_path and symbol");
        if (has_symbol)
            return tool_error("symbol_summary read requires file_path with a symbol "
                              "(omit symbol to list the repository's symbol summaries)");

        json result = {{"repo_id", repo_id}};
        if (!ensure_repo_indexed(store, repo_id, repo, result)) return tool_result(result);

        auto rows = summary_store::list_repo_symbol_summaries(store, repo_id);
        if (rows.empty() && store.last_query_failed()) {
            result["error"] = "cannot read the symbol summary inventory: " + store.get_error();
            result["hint"] = "Retry after an index scan of the repository.";
            return tool_result(result);
        }
        json items = json::array();
        for (const auto& r : rows) {
            if (!symbol_type.empty() && r.region.symbol_type != symbol_type) continue;
            items.push_back(json{
                {"file_path", r.region.file_path},
                {"symbol", r.region.qualified_name},
                {"name", r.region.name},
                {"symbol_type", r.region.symbol_type},
                {"start_line", r.region.start_line},
                {"end_line", r.region.end_line},
                {"body_hash", r.region.body_hash},
                {"state", r.has_valid_summary ? "valid" : "stale"},
                {"summary", r.summary_text},
                {"model_version", r.model_version},
                {"prompt_version", r.prompt_version},
                {"verification_state", r.verification_state},
                {"created_at", r.created_at}});
        }
        result["symbol_summaries"] = items;
        paginate_array(result["symbol_summaries"], arguments, result, "symbol_summaries", 50);
        result["hint"] = "state 'valid' means the stored text still matches the live symbol body; "
                         "'stale' means the symbol's bytes changed since it was written. Omit nothing "
                         "to get a summary: file_path + symbol reads one, file_path alone lists that "
                         "file's symbols with each symbol's state.";
        return tool_result(result);
    }

    std::string file_path = guarded_path(repo, arguments["file_path"].get<std::string>());
    if (file_path.empty()) return tool_error("Invalid file path");
    if (!path_utils::file_exists(file_path)) return tool_error("File not found: " + file_path);

    // Same self-heal as the file-level summary tool: a summary can only attach
    // to indexed knowledge, so a stale or never-indexed file is re-parsed first,
    // through the ONE update entry point (which propagates to dependents, DEP-03)
    // and, at the same time, fills the identity/body-hash columns the whole
    // feature reads and writes against.
    indexer::UpdateReport refresh;
    if (indexer::needs_indexing(store, file_path, repo_id)) {
        invalidate_repo_coverage_cache(repo_id);
        refresh = indexer::index_file(store, file_path, repo_id);
    }

    auto report_refresh = [&](json& out) { attach_dependents_report(out, refresh); };

    // ---- list mode: every symbol of this file, with whether its summary is
    // cached, stale, or absent. This is what lets an agent pick a symbol it
    // already has knowledge about instead of reading the file. ----
    if (!has_symbol && !has_write) {
        auto rows = summary_store::list_symbol_summaries(store, repo_id, file_path);
        if (rows.empty() && store.last_query_failed()) {
            json out = {{"path", file_path},
                        {"error", "cannot read the symbol inventory: " + store.get_error()}};
            report_refresh(out);
            return tool_result(out);
        }
        json items = json::array();
        for (const auto& r : rows) {
            if (!symbol_type.empty() && r.region.symbol_type != symbol_type) continue;
            json item{{"symbol", r.region.qualified_name},
                      {"name", r.region.name},
                      {"symbol_type", r.region.symbol_type},
                      {"start_line", r.region.start_line},
                      {"end_line", r.region.end_line},
                      {"state", r.has_valid_summary ? "valid"
                                                    : (r.has_stale_summary ? "stale" : "none")}};
            if (!r.region.body_hash.empty()) item["body_hash"] = r.region.body_hash;
            else item["body_hash_verified"] = false; // pre-SUM-01 row: hash not computed yet
            if (r.has_valid_summary) {
                item["summary"] = r.summary_text;
                item["model_version"] = r.model_version;
                item["prompt_version"] = r.prompt_version;
                item["verification_state"] = r.verification_state;
                item["created_at"] = r.created_at;
            }
            items.push_back(item);
        }
        json out = {{"path", file_path}, {"symbols", items}};
        paginate_array(out["symbols"], arguments, out, "symbols", 50);
        out["has_symbols"] = !items.empty();
        out["hint"] = "state 'valid' = a summary is readable for that symbol (read it with file_path + "
                      "symbol); 'stale' = a summary exists but the symbol's body changed; 'none' = write "
                      "one with file_path + symbol + write.";
        report_refresh(out);
        return tool_result(out);
    }

    if (!has_symbol) return tool_error("symbol_summary write requires symbol");
    const std::string symbol = arguments["symbol"].get<std::string>();

    summary_store::SymbolSummaryInfo info;
    if (has_write) {
        bool stored = summary_store::store_symbol_summary(
            store, repo_id, file_path, symbol, symbol_type,
            arguments["write"].get<std::string>(),
            arguments.contains("model_version") ? arguments["model_version"].get<std::string>() : std::string(),
            arguments.contains("prompt_version") ? arguments["prompt_version"].get<std::string>() : std::string(),
            info);
        if (!stored) {
            json err_payload{{"stored", false},
                             {"path", file_path},
                             {"symbol", symbol},
                             {"status", info.status},
                             {"error", "cannot store the symbol summary"}};
            // DB-01: 'stored: false' plus the reason, never a bare failure —
            // the agent must know whether to disambiguate, re-index the file,
            // or pick another symbol.
            if (info.status == summary_store::symbol_status::kAmbiguous) {
                json cands = json::array();
                for (const auto& c : info.candidates) {
                    cands.push_back(json{{"symbol", c.qualified_name},
                                         {"symbol_type", c.symbol_type},
                                         {"start_line", c.start_line},
                                         {"end_line", c.end_line}});
                }
                err_payload["candidates"] = cands;
                err_payload["hint"] = "Several symbols match this name (overload, same name in "
                                      "different scopes). Repeat with one qualified symbol from "
                                      "candidates, or add symbol_type to filter.";
            } else if (info.status == summary_store::symbol_status::kNotFound) {
                auto symbols = symbol_index::list_file_symbol_regions(store, repo_id, file_path);
                json cands = json::array();
                for (size_t i = 0; i < symbols.size() && i < 25; ++i)
                    cands.push_back(json{{"symbol", symbols[i].qualified_name},
                                         {"symbol_type", symbols[i].symbol_type},
                                         {"start_line", symbols[i].start_line}});
                err_payload["available_symbols"] = cands;
                err_payload["hint"] = "No indexed symbol with this name in this file. Write a summary "
                                      "for one of available_symbols (qualified names).";
            } else if (info.status == summary_store::symbol_status::kNoFile) {
                err_payload["hint"] = "This file has no live index record. Re-index it with the index "
                                      "tool (file_path) and retry.";
            } else {
                err_payload["hint"] = "The file's index does not match its content or the write failed. "
                                      "Re-index the file with the index tool (file_path) and retry.";
            }
            report_refresh(err_payload);
            return tool_error(err_payload.dump());
        }
        json written = {{"stored", true},
                        {"path", file_path},
                        {"symbol", info.symbol_key},
                        {"name", info.name},
                        {"symbol_type", info.symbol_type},
                        {"start_line", info.start_line},
                        {"end_line", info.end_line},
                        {"body_hash", info.body_hash},
                        {"model_version", info.model_version},
                        {"prompt_version", info.prompt_version},
                        {"verification_state", info.verification_state},
                        {"valid", true}};
        report_refresh(written);
        return tool_result(written);
    }

    std::string text = summary_store::get_symbol_summary(store, repo_id, file_path, symbol, symbol_type, info);
    json out = {{"path", file_path},
                {"symbol", info.symbol_key.empty() ? symbol : info.symbol_key},
                {"valid", !text.empty()},
                {"status", info.status}};
    if (!text.empty()) {
        out["summary"] = text;
        out["name"] = info.name;
        out["symbol_type"] = info.symbol_type;
        out["start_line"] = info.start_line;
        out["end_line"] = info.end_line;
        out["body_hash"] = info.body_hash;
        out["model_version"] = info.model_version;
        out["prompt_version"] = info.prompt_version;
        out["verification_state"] = info.verification_state;
        out["created_at"] = info.created_at;
    } else if (info.status == summary_store::symbol_status::kStaleBody) {
        // 'A summary exists but describes a different version of this symbol'
        // must never read like 'nothing was ever stored': the recovery step is
        // to re-read the symbol's region (its live line range is here) and write
        // a new summary.
        auto live = symbol_index::find_symbol_regions(store, repo_id, file_path, symbol, symbol_type);
        if (live.size() == 1) {
            out["symbol"] = live[0].qualified_name;
            out["start_line"] = live[0].start_line;
            out["end_line"] = live[0].end_line;
            if (!info.body_hash.empty()) out["body_hash"] = info.body_hash;
        }
        out["hint"] = "A summary is stored for this symbol but its body changed since. Re-read the "
                      "symbol's current body with symbol_source (file_path + symbol, mode 'source') and "
                      "write an updated summary (file_path + symbol + write).";
    } else if (info.status == summary_store::symbol_status::kAmbiguous) {
        json cands = json::array();
        for (const auto& c : info.candidates) {
            cands.push_back(json{{"symbol", c.qualified_name},
                                 {"symbol_type", c.symbol_type},
                                 {"start_line", c.start_line},
                                 {"end_line", c.end_line}});
        }
        out["candidates"] = cands;
        out["hint"] = "Several symbols match this name. Repeat with a qualified symbol from candidates "
                      "or add symbol_type.";
    } else if (info.status == summary_store::symbol_status::kStaleFile) {
        out["hint"] = "The file is not in the persisted index or its bytes are newer than its index "
                      "record: re-index it (index tool with file_path) and read again.";
    } else if (info.status == summary_store::symbol_status::kNone) {
        out["hint"] = "No summary is stored for this symbol. Read its body (symbol_source with file_path "
                      "+ symbol) and store one (file_path + symbol + write).";
    } else {
        out["hint"] = "This file has no indexed symbol with that name.";
    }
    report_refresh(out);
    return tool_result(out);
}

std::string handle_index(const ToolContext& ctx) {
    PERF_SCOPE("handler.index");
    const json& arguments = ctx.arguments;
    const std::string& repo_id = ctx.repo_id;
    knowledge_store::KnowledgeStore& store = ctx.store;
    const repository::RepoInfo& repo = ctx.repo;

    if (repo_id.empty()) return tool_error("index requires repo_id or path");

    if (arguments.contains("file_path")) {
        std::string file_path = guarded_path(repo, arguments["file_path"].get<std::string>());
        if (file_path.empty()) return tool_error("Invalid file path");
        // One update entry point (DEP-03): index_snapshot writes this file's
        // knowledge and invalidates everything derived from the version it
        // replaced, in the same transaction. Indexing a changed header through
        // this tool never leaves its includers with stale symbols/summaries.
        invalidate_repo_coverage_cache(repo_id);
        auto report = indexer::index_file(store, file_path, repo_id);
        json single = {{"indexed", file_path}};
        if (!report.indexed && (report.skipped_language || report.unreadable))
            single["skipped"] = report.skipped_language ? "unsupported file type" : "file unreadable";
        // DB-01: a storage failure is NOT a skip and not a success. The file's
        // knowledge was not written (its transaction rolled back), so saying
        // 'indexed' would be a lie: report the failure with its cause and do
        // not leave the indexed claim in the envelope.
        if (!report.indexed && !report.skipped_language && !report.unreadable) {
            single.erase("indexed");
            single["status"] = "index_failed";
            single["hint"] = "The file's knowledge could not be stored: " +
                             (report.error.empty() ? "storage failure" : report.error) +
                             ". Nothing was written (the update was rolled back); call index again.";
        }
        attach_dependents_report(single, report);
        // Indexing one file alone never makes the repository index complete:
        // report the coverage the repository index currently has (IDX-01).
        report_index_coverage(store, repo_id, single);
        single["note"] = "Single-file indexing is partial; run the index tool without file_path "
                         "for a complete repository scan.";
        return tool_result(single);
    }

    invalidate_repo_coverage_cache(repo_id);
    indexer::FullScanResult scan = indexer::index_repository(store, repo_id);
    json result = {{"repo_id", repo_id}, {"root_path", repo.root_path}};
    if (!scan.ok) {
        result["status"] = "index_failed";
        // DB-01: the real cause of the stopped scan, not just the fact that it
        // stopped. Without it the agent cannot distinguish 'the repository root
        // is wrong' from 'a write failed halfway through the re-index'.
        result["hint"] = "The repository scan did not complete"
                        + (scan.error.empty() ? "" : ": " + scan.error) +
                        "; the index is not trusted for repository-level queries. "
                        "Check the repository root path and retry the index tool.";
        report_index_coverage(store, repo_id, result);
        return tool_result(result);
    }
    result["status"] = "indexed";
    result["files_refreshed"] = scan.files_refreshed; // files actually re-parsed (unchanged skipped)
    // IDX-04: unchanged files are not just skipped — their content was compared
    // and the verification stamp was refreshed in place, which is what makes the
    // coverage revalidate as full_fresh after this scan instead of as stale.
    result["files_verified"] = scan.files_verified;
    // Records the scan found gone from disk and reconciled out of the index
    // (tombstoned, with their symbols/summaries/edges dropped) (IDX-02).
    if (scan.files_reconciled > 0)
        result["files_reconciled_deleted"] = scan.files_reconciled;
    // DEP-03: dependents the scan invalidated (through deleted files or
    // through a re-parsed include/import) and the dependents it then re-parsed
    // to settle the chain before certifying coverage.
    if (scan.dependents_invalidated > 0)
        result["dependents_invalidated"] = scan.dependents_invalidated;
    if (scan.dependents_refreshed > 0)
        result["dependents_refreshed"] = scan.dependents_refreshed;
    if (scan.stabilization_passes > 0)
        result["stabilization_passes"] = scan.stabilization_passes;
    report_index_coverage(store, repo_id, result, nullptr);
    // Flat mirror of the coverage the just-completed scan certified, so
    // existing clients keep working while the authoritative data lives in
    // index_coverage.
    if (result.contains("index_coverage")) {
        const json& c = result["index_coverage"];
        result["files_indexed"] = c.value("files_indexed", 0);
        result["files_total"] = c.value("files_total", scan.files_total);
    } else {
        result["files_total"] = scan.files_total;
    }
    return tool_result(result);
}

std::string handle_edit(const ToolContext& ctx) {
    PERF_SCOPE("handler.edit");
    const json& arguments = ctx.arguments;
    const std::string& repo_id = ctx.repo_id;
    knowledge_store::KnowledgeStore& store = ctx.store;
    const repository::RepoInfo& repo = ctx.repo;

    // file_path/start_line/end_line/new_content are required by edit's schema, so
    // call_tool() has already refused a call missing any of them; only the
    // repository boundary is this handler's own condition to state.
    if (repo_id.empty()) return tool_error("edit requires repo_id or path");

    std::string file_path = guarded_path(repo, arguments["file_path"].get<std::string>());
    if (file_path.empty()) return tool_error("Path escapes repository boundary");

    int start_line = arguments["start_line"].get<int>();
    int end_line = arguments["end_line"].get<int>();
    std::string new_content = arguments["new_content"].get<std::string>();

    if (start_line < 1) return tool_error("start_line must be >= 1");
    if (end_line < start_line) return tool_error("end_line must be >= start_line");

    auto lines = file_utils::read_lines(file_path, 1, -1);
    if (lines.empty() && !path_utils::file_exists(file_path)) return tool_error("File not found: " + file_path);
    if (start_line > static_cast<int>(lines.size())) return tool_error("start_line beyond end of file");
    // Out-of-range ranges are rejected, never silently clamped (README: "Invalid line
    // ranges are rejected"). This also retires the old implicit append (start_line ==
    // last_line + 1 relied on the clamp): an append must now target the last real
    // line explicitly, e.g. replace the trailing line with itself + new content.
    if (end_line > static_cast<int>(lines.size()))
        return tool_error("end_line beyond end of file (file has " +
                          std::to_string(lines.size()) + " lines)");

    // Splice: keep [1, start_line), insert new content, keep (end_line, ...]
    std::vector<std::string> replacement;
    std::istringstream stream(new_content);
    std::string line;
    while (std::getline(stream, line)) replacement.push_back(line);
    if (new_content.empty()) replacement.clear();

    std::vector<std::string> out;
    out.insert(out.end(), lines.begin(), lines.begin() + (start_line - 1));
    out.insert(out.end(), replacement.begin(), replacement.end());
    if (end_line < static_cast<int>(lines.size()))
        out.insert(out.end(), lines.begin() + end_line, lines.end());

    std::string joined;
    for (size_t i = 0; i < out.size(); ++i) {
        joined += out[i];
        joined += "\n";
    }

    if (!file_utils::write_file(file_path, joined)) return tool_error("Failed to write file: " + file_path);

    // Re-index straight from the content just written, held in memory: the
    // snapshot is hashed and parsed from the same buffer (IDX-03), and its
    // fresh edges rebuild what the invalidation dropped for this file.
    //
    // DEP-01/DEP-02/DEP-03: this single call is the whole invalidation flow.
    // index_snapshot collects the transitive dependent set (header includes
    // and Python imports) while the edges still exist, drops their symbols
    // and summaries and marks those records stale, and only then writes this
    // file's new knowledge — all inside one transaction. The handler no
    // longer sequences a separate cache pass, so the correct order is a
    // property of the module instead of a rule this function must remember.
    // force_propagate keeps the documented edit guarantee (an edit always
    // reconciles its dependents) even when the new bytes happen to match what
    // was already stored.
    invalidate_repo_coverage_cache(repo_id);
    auto invalidated = indexer::index_snapshot(store, file_path, repo_id, joined,
                                               /*force_propagate=*/true);

    // DB-01: the write of the edited file's knowledge succeeded or was rolled
    // back as one unit. If it failed, the file ON DISK is already changed (the
    // edit tool wrote it before re-indexing), so the index is now behind the
    // content: say so explicitly instead of returning the normal edit envelope,
    // and give the agent the recovery step (index the file or run a full scan).
    if (!invalidated.indexed) {
        json failed = {
            {"path", file_path},
            {"replaced_lines", {start_line, end_line}},
            {"new_line_count", static_cast<int>(out.size())},
            {"cache_invalidated", false},
            {"status", "index_failed"},
            {"hint", "The file was edited on disk but its index update failed (" +
                     (invalidated.error.empty() ? "storage failure" : invalidated.error) +
                     "): the knowledge update was rolled back, so the stored index no longer "
                     "describes this file. Call the index tool with file_path to re-index it."}};
        return tool_result(failed);
    }

    json data = {
        {"path", file_path},
        {"replaced_lines", {start_line, end_line}},
        {"new_line_count", static_cast<int>(out.size())},
        {"cache_invalidated", true}};
    attach_dependents_report(data, invalidated, /*always=*/true);
    return tool_result(data);
}

// ---- execute (SEC-01 / SEC-02) ----
//
// `execute` runs a shell command for build/test/verification. It is NOT a
// sandbox: the command runs with the privileges of the process hosting
// AI-Tools. What it now guarantees, instead of nothing (the previous
// std::system path applied no limits at all):
//   - the working directory is the repository root, not an arbitrary path;
//   - a wall-clock timeout: a command that outlives it is SIGKILLed together
//     with its whole process group, so nothing keeps running after the reply;
//   - RLIMIT_NOFILE always applied; RLIMIT_AS / RLIMIT_CPU / RLIMIT_FSIZE
//     opt-in through the environment (RLIMIT_AS trips up legitimate heavy
//     builds, so it is not on by default);
//   - stdout/stderr clamped to a byte cap, with the true sizes reported.
// The limits come from the environment, never from the tool arguments: a
// client must not be able to weaken the guard it is subject to. Only the
// timeout may be lowered by the caller (it can extend it up to a hard cap).
//
// SEC-02: the wait status is classified instead of guessed. Termination has
// its own field with four honest kinds — exited / signaled / timed_out /
// spawn_failed — and exit_code is present ONLY for a normal exit, so a
// command killed by a signal is no longer reported as the truncated residue
// WEXITSTATUS produced from a signaled status.
namespace {

// Environment-sourced bound; unset or unparseable -> fallback.
long long env_number(const char* name, long long fallback) {
    const char* raw = std::getenv(name);
    if (!raw || !*raw) return fallback;
    errno = 0;
    char* end = nullptr;
    long long v = std::strtoll(raw, &end, 10);
    if (errno != 0 || end == raw) return fallback;
    return v;
}

// Kill switch: AI_TOOLS_ALLOW_EXECUTE=0|false|off disables the tool entirely.
bool execute_allowed_by_environment() {
    const char* raw = std::getenv("AI_TOOLS_ALLOW_EXECUTE");
    if (!raw) return true;
    std::string v(raw);
    for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return !(v == "0" || v == "false" || v == "off" || v == "no");
}

} // namespace

std::string handle_execute(const ToolContext& ctx) {
    PERF_SCOPE("handler.execute");
    const json& arguments = ctx.arguments;
    const repository::RepoInfo& repo = ctx.repo;

    // execute runs arbitrary shell commands: require an explicit repo_id
    // so the repository boundary is always intentional (no auto-detect).
    if (!arguments.contains("repo_id") || arguments["repo_id"].is_null() || repo.repo_id.empty())
        return tool_error("execute requires repo_id (commands run in the repository root)");

    // SEC-01 opt-out: an operator who does not want arbitrary commands executed
    // at all can turn the tool off; the refusal is explicit, not a silent error.
    if (!execute_allowed_by_environment())
        return tool_error("execute is disabled by AI_TOOLS_ALLOW_EXECUTE: this server does not "
                          "run shell commands. Unset that variable to re-enable the tool.");

    constexpr int kTimeoutFloorMs = 100;
    constexpr int kTimeoutCeilingMs = 600000;

    process_runner::Options options;
    options.cwd = repo.root_path;
    options.timeout_ms = static_cast<int>(env_number("AI_TOOLS_EXECUTE_TIMEOUT_MS", options.timeout_ms));
    options.max_output_bytes = env_number("AI_TOOLS_EXECUTE_MAX_OUTPUT_BYTES", options.max_output_bytes);
    options.memory_mb = env_number("AI_TOOLS_EXECUTE_MAX_MEMORY_MB", 0);
    options.cpu_seconds = static_cast<int>(env_number("AI_TOOLS_EXECUTE_MAX_CPU_SECONDS", 0));
    options.max_file_mb = env_number("AI_TOOLS_EXECUTE_MAX_FILE_MB", 0);
    options.max_open_files = static_cast<int>(env_number("AI_TOOLS_EXECUTE_MAX_OPEN_FILES", options.max_open_files));
    if (options.timeout_ms < 0) options.timeout_ms = 0;

    // An agent may shorten the bound for a quick command, or extend it for a
    // long build — but only within hard bounds, and never past what the
    // operator configured: the caller can only tighten an operator's limit.
    if (arguments.contains("timeout_ms") && arguments["timeout_ms"].is_number_integer()) {
        int requested = arguments["timeout_ms"].get<int>();
        if (requested < kTimeoutFloorMs) requested = kTimeoutFloorMs;
        if (requested > kTimeoutCeilingMs) requested = kTimeoutCeilingMs;
        if (options.timeout_ms <= 0 || requested < options.timeout_ms)
            options.timeout_ms = requested;
    }

    process_runner::Report report = process_runner::run_shell(arguments["command"].get<std::string>(), options);

    json result = {
        {"command", arguments["command"].get<std::string>()},
        {"working_directory", repo.root_path},
        {"termination", report.termination},
        {"duration_ms", report.duration_ms},
        {"stdout", report.stdout_text},
        {"stdout_truncated", report.stdout_truncated},
        {"stdout_bytes_total", report.stdout_bytes_total},
        {"stderr", report.stderr_text},
        {"stderr_truncated", report.stderr_truncated},
        {"stderr_bytes_total", report.stderr_bytes_total},
        {"limits", {{"timeout_ms", options.timeout_ms},
                    {"max_output_bytes", options.max_output_bytes},
                    {"max_memory_mb", options.memory_mb},
                    {"max_cpu_seconds", options.cpu_seconds},
                    {"max_file_mb", options.max_file_mb},
                    {"max_open_files", options.max_open_files}}}};

    // exit_code means one specific thing now: the 0..255 a process returned by
    // exiting normally. It is absent for every other way a run can end.
    if (report.termination == "exited")
        result["exit_code"] = report.exit_code;
    else
        result["exit_code"] = nullptr;

    if (report.termination == "signaled" || report.termination == "timed_out") {
        result["signal"] = report.signal_no;
        result["signal_name"] = report.signal_name;
    }
    if (report.termination == "spawn_failed") {
        result["errno"] = report.errno_value;
        if (!report.errno_message.empty()) result["errno_message"] = report.errno_message;
    }
    if (!report.hint.empty()) result["hint"] = report.hint;
    else if (report.termination == "exited" && report.exit_code != 0)
        result["hint"] = "The command exited with a nonzero code: that is the command's result, "
                         "not a failure of this tool. Read stderr (stderr_bytes_total is the full "
                         "size even when stderr_truncated is true).";

    // SEC-01: the privilege boundary is part of the answer, so no client can
    // mistake a bounded execution for an isolated one.
    result["isolation"] = "none: the command runs with the privileges of the AI-Tools process "
                          "(no filesystem or network isolation); timeout, resource limits and "
                          "output caps are enforced";
    return tool_result(result);
}

}
