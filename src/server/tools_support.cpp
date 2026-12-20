// Shared helpers for the MCP tool layer: result envelopes, repository
// resolution, boundary guarding, self-healing index gate, and pagination.

#include "server/tools_internal.h"

#include "engine/indexer.h"
#include "server/workspace_roots.h"
#include "utils/path_utils.h"
#include "utils/perf_metrics.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <sstream>
#include <chrono>
#include <mutex>
#include <unordered_map>

namespace tools {

// ---- result envelopes ----

std::string tool_result(const json& payload) {
    json wrapper;
    wrapper["content"] = json::array({{{"type", "text"}, {"text", payload.dump()}}});
    wrapper["isError"] = false;
    return wrapper.dump();
}

std::string tool_error(const std::string& message) {
    json wrapper;
    wrapper["content"] = json::array({{{"type", "text"}, {"text", message}}});
    wrapper["isError"] = true;
    return wrapper.dump();
}

// ---- repository resolution ----

json& workspace_ambiguity_hints() {
    thread_local json hints = json::object();
    return hints;
}

// Registered repositories (repo_id) from the global registry.
// The registry connection is cached (repository::registry_store()): opening
// registry.db per call was a repeated sqlite3_open + WAL/busy_timeout/
// foreign_keys PRAGMA bootstrap on every resolve_repo() and every unscoped
// search.
std::vector<std::string> registered_repo_ids() {
    std::vector<std::string> ids;
    knowledge_store::KnowledgeStore& registry = repository::registry_store();
    if (registry.is_open()) {
        for (const auto& row : registry.query("SELECT repo_id FROM repositories")) {
            if (!row.empty()) ids.push_back(row[0]);
        }
    }
    return ids;
}

// Resolve a repository: prefer explicit repo_id, else derive from a path
// argument (walking up to a registered root, or auto-registering the
// directory), then fall back to the client-declared MCP workspace roots
// (roots/list), then the server's cwd, then — only when the client announced
// no roots — the single registered repository. The last fallback is skipped
// once roots are known so unrelated projects never leak into results.
//
// Returns the identity and fills `store` from the CACHED per-repository
// connection (repository::cached_repo_store): opening it per call was a
// repeated sqlite3_open + PRAGMA bootstrap + schema check on every tool call.
// Returns "" when no repository could be resolved; the caller then uses a
// closed fallback store, exactly as a failed open used to.
std::string resolve_repo(const json& arguments, knowledge_store::KnowledgeStore*& store) {
    PERF_SCOPE("tools.resolve_repo");
    workspace_ambiguity_hints() = json::object(); // recompute per call
    if (arguments.contains("repo_id") && !arguments["repo_id"].is_null()) {
        PERF_COUNTER("tools.resolve_repo.by_repo_id");
        std::string repo_id = arguments["repo_id"].get<std::string>();
        repository::RepoInfo info = repository::lookup_repository(repo_id);
        if (info.repo_id.empty()) return "";
        knowledge_store::KnowledgeStore* cached = repository::cached_repo_store(info.root_path);
        if (!cached) return "";
        store = cached;
        return repo_id;
    }
    if (arguments.contains("path") && !arguments["path"].is_null()) {
        PERF_COUNTER("tools.resolve_repo.by_path");
        std::string path = arguments["path"].get<std::string>();
        std::error_code ec;
        std::filesystem::path p = std::filesystem::weakly_canonical(path, ec);
        if (ec) return "";
        std::string root = std::filesystem::is_directory(p) ? p.string() : p.parent_path().string();

        // If the path lives inside an already-registered repository, resolve
        // to that repository instead of creating a nested one.
        for (const auto& id : registered_repo_ids()) {
            repository::RepoInfo info = repository::lookup_repository(id);
            if (info.repo_id.empty()) continue;
            if (path_utils::is_within_repository(info.root_path, root)) {
                knowledge_store::KnowledgeStore* cached = repository::cached_repo_store(info.root_path);
                if (!cached) return "";
                store = cached;
                return info.repo_id;
            }
        }

        repository::RepoInfo info = repository::get_or_create_repository(root);
        if (info.repo_id.empty()) return "";
        knowledge_store::KnowledgeStore* cached = repository::cached_repo_store(info.root_path);
        if (!cached) return "";
        store = cached;
        return info.repo_id;
    }

    // Auto-detect: a client-declared MCP workspace root (roots/list) wins
    // over the server's working directory. When roots are announced, only
    // repositories matching them are eligible (a registered repository inside
    // a workspace root, or a workspace root inside a repository root, both
    // count) and unrelated projects never leak into results.
    PERF_COUNTER("tools.resolve_repo.autodetect");
    auto registered = registered_repo_ids();
    const bool have_roots = !workspace_roots::empty();

    if (have_roots) {
        // Several repositories may match the workspace roots: prefer the
        // deepest containment (closest to the folder the client opened) and
        // surface the alternatives so the agent can disambiguate with an
        // explicit repo_id.
        auto matches = workspace_roots::workspace_matching_repos();
        auto containment = [&](const std::string& id) -> size_t {
            repository::RepoInfo info = repository::lookup_repository(id);
            size_t best = 0;
            for (const auto& wr : workspace_roots::roots()) {
                if (path_utils::is_within_repository(info.root_path, wr))
                    best = std::max(best, wr.size() - info.root_path.size());
                else if (path_utils::is_within_repository(wr, info.root_path))
                    best = std::max(best, info.root_path.size() - wr.size());
            }
            return best;
        };
        std::sort(matches.begin(), matches.end(), [&](const std::string& a, const std::string& b) {
            return containment(a) > containment(b);
        });
        if (matches.size() > 1) {
            json hints = json::array();
            for (size_t i = 1; i < matches.size(); ++i) {
                repository::RepoInfo info = repository::lookup_repository(matches[i]);
                hints.push_back({{"repo_id", matches[i]}, {"root_path", info.root_path}});
            }
            workspace_ambiguity_hints() = hints;
        }
        if (!matches.empty()) {
            repository::RepoInfo info = repository::lookup_repository(matches[0]);
            if (!info.repo_id.empty()) {
                knowledge_store::KnowledgeStore* cached = repository::cached_repo_store(info.root_path);
                if (cached) { store = cached; return info.repo_id; }
            }
        }
        return ""; // roots announced but no registered repository matches them
    }

    // No roots announced: legacy cwd-based fallback — the registered
    // repository containing the server's working directory ...
    std::error_code ec;
    std::string cwd = std::filesystem::weakly_canonical(std::filesystem::current_path(), ec).string();
    if (!ec) {
        for (const auto& id : registered) {
            repository::RepoInfo info = repository::lookup_repository(id);
            if (info.repo_id.empty()) continue;
            if (path_utils::is_within_repository(info.root_path, cwd)) {
                knowledge_store::KnowledgeStore* cached = repository::cached_repo_store(info.root_path);
                if (cached) { store = cached; return info.repo_id; }
            }
        }
    }
    // ... else the only registered repository (clients like VS Code without
    // roots support never need to manage repo identities).
    if (registered.size() == 1) {
        repository::RepoInfo info = repository::lookup_repository(registered[0]);
        if (!info.repo_id.empty()) {
            knowledge_store::KnowledgeStore* cached = repository::cached_repo_store(info.root_path);
            if (cached) { store = cached; return info.repo_id; }
        }
    }
    return "";
}

// Repository ids an unscoped query may read: the repositories matching the
// client-declared workspace roots when roots are announced; otherwise every
// registered repository (legacy behavior). Sets search_scope on `result`.
std::vector<std::string> search_target_repos(json& result) {
    std::vector<std::string> ids;
    if (!workspace_roots::empty()) {
        ids = workspace_roots::workspace_matching_repos();
        result["search_scope"] = "workspace_roots";
        result["workspace_roots"] = workspace_roots::roots();
    } else {
        ids = registered_repo_ids();
        result["search_scope"] = "all_registered";
    }
    if (const json& hints = workspace_ambiguity_hints(); !hints.empty())
        result["workspace_repo_candidates"] = hints;
    return ids;
}

// Validate that file_path stays inside the repository root; returns the
// canonical absolute path or an empty string when out of bounds.
std::string guarded_path(const repository::RepoInfo& repo, const std::string& file_path) {
    std::filesystem::path candidate;
    if (std::filesystem::path(file_path).is_absolute()) {
        candidate = file_path;
    } else {
        candidate = std::filesystem::path(repo.root_path) / file_path;
    }

    std::error_code ec;
    std::filesystem::path abs = std::filesystem::weakly_canonical(candidate, ec);
    if (ec) return "";
    if (!path_utils::is_within_repository(repo.root_path, abs.string())) return "";
    return abs.string();
}

// ---- argument contract validation (MCP-01 / MCP-02) ----

namespace {

// A property's declared JSON type, as published in the schema.
std::string declared_type(const json& prop) {
    auto it = prop.find("type");
    if (it == prop.end() || !it->is_string()) return "";
    return it->get<std::string>();
}

// Values a property's enum declares, or an empty array when it has none.
json allowed_values(const json& prop) {
    auto it = prop.find("enum");
    if (it == prop.end() || !it->is_array()) return json::array();
    return *it;
}

// What a domain violation costs. Stated per argument because an enum is where a
// tool's behaviour is most easily guessed wrong, and MCP-02 is about exactly that.
std::string enum_violation_note(const std::string& key) {
    if (key == "direction")
        return "'out' follows what the target includes or imports, 'in' what includes or imports "
               "the target, 'both' the union.";
    if (key == "analysis_type")
        return "'stats' answers only line and comment counts, 'symbols' only per-type symbol counts; "
               "omit it for both.";
    return "Values this tool understands are the ones listed; anything else is refused rather than "
           "answered as if a filter had been applied.";
}

// Does the value match the declared type? `null` is accepted as "argument not
// provided": several handlers test `contains(...)`, so a client that sends an
// explicit null for an optional argument already behaved as if it had omitted
// it. Rejecting that would be noise, not information.
bool type_matches(const std::string& type, const json& value) {
    if (value.is_null()) return true;
    if (type == "string") return value.is_string();
    if (type == "integer") return value.is_number_integer();
    if (type == "number") return value.is_number();
    if (type == "boolean") return value.is_boolean();
    if (type == "array") return value.is_array();
    if (type == "object") return value.is_object();
    return true; // Undeclared/unrecognised type description: nothing to check.
}

std::string type_name(const json& value) {
    if (value.is_object()) return "object";
    if (value.is_array()) return "array";
    if (value.is_string()) return "string";
    if (value.is_boolean()) return "boolean";
    if (value.is_number_integer()) return "integer";
    if (value.is_number()) return "number";
    if (value.is_null()) return "null";
    return "unknown";
}

std::string joined(const json& arr, const std::string& separator) {
    std::ostringstream out;
    for (size_t i = 0; i < arr.size(); ++i) {
        if (i) out << separator;
        out << arr[i].dump();
    }
    return out.str();
}

} // namespace

// MCP-01: the argument names each handler really reads, listed per tool. The two
// lists — published schema and this table — are cross-checked at every call, and
// the tools test asserts them equal for every argument each tool answers. An
// argument cannot be advertised while nothing applies it, which is MCP-01's exact
// failure: an agent sends `symbol_type`, believes it filtered, and receives
// unfiltered results. When a handler starts honouring a parameter, add it here in
// the same change.
std::vector<std::string> honored_arguments_for(const std::string& tool_name) {
    static const std::map<std::string, std::vector<std::string>> honored = {
        {"repository_search", {"query", "scope", "file_type", "symbol_type", "limit", "offset"}},
        {"symbol_search", {"name", "symbol_type", "limit", "offset"}},
        // MCP-03: `mode` is the retrieval level, `limit`/`offset` paginate the
        // symbol inventory that the cheap levels return instead of the file body.
        {"file_content", {"file_path", "start_line", "end_line", "mode", "limit", "offset"}},
        // MCP-04: file_path + symbol (+ symbol_type) is the documented composite
        // identity; `mode` selects identity-only vs. identity+body.
        {"symbol_source", {"file_path", "symbol", "symbol_type", "mode"}},
        {"dependency_graph", {"file_path", "symbol", "direction", "depth", "include_edges", "limit", "offset"}},
        {"summary", {"file_path", "write", "model_version", "prompt_version"}},
        {"symbol_summary", {"file_path", "symbol", "symbol_type", "write", "model_version",
                            "prompt_version", "limit", "offset"}},
        {"index", {"path", "file_path"}},
        {"file_tree", {"path", "max_depth"}},
        {"edit", {"file_path", "start_line", "end_line", "new_content"}},
        {"execute", {"command", "timeout_ms"}},
        {"code_analysis", {"file_path", "analysis_type"}},
    };
    auto it = honored.find(tool_name);
    if (it == honored.end()) return {};
    std::vector<std::string> arguments = it->second;
    if (std::find(arguments.begin(), arguments.end(), "path") == arguments.end())
        arguments.push_back("path"); // shared repository-root routing, read by resolve_repo()
    return arguments;
}

// The declared properties of a tool, or an empty object when it declares none.
json declared_properties(const std::string& tool_name) {
    const json* schema = find_tool_schema(tool_name);
    if (!schema || !schema->contains("inputSchema")) return json::object();
    const json& input_schema = schema->at("inputSchema");
    return input_schema.contains("properties") ? input_schema["properties"] : json::object();
}

// Every argument name this tool honours: handler-owned names plus repo_id/path,
// which resolve_repo() reads before dispatch for every tool.
json accepted_arguments(const std::string& tool_name) {
    json accepted = json::array({"repo_id"});
    for (const auto& name : honored_arguments_for(tool_name)) accepted.push_back(name);
    return accepted;
}

// Declared in the published schema but absent from this table: the drift the
// guard exists to catch. Refusing the call is the only honest answer — applying
// nothing while returning results would reproduce MCP-01.
std::string unimplemented_argument(const std::string& tool_name, const json& properties,
                                   const std::string& key) {
    if (!properties.contains(key)) return ""; // not declared: an unknown argument, reported as such
    for (const auto& name : honored_arguments_for(tool_name))
        if (name == key) return ""; // the handler reads it
    if (key == "repo_id" || key == "path") return ""; // honoured globally, or as the tool's own input
    return "Tool " + tool_name + " declares \"" + key + "\" in its input schema, but this build has no "
         "handler reading it: the argument would be silently ignored, so the call is refused instead "
         "of answered with unfiltered results. Accepted arguments: "
         + accepted_arguments(tool_name).dump() + ".";
}

// A declared optional argument sent as an explicit null means "not provided".
// Several handlers read optionals as contains(key) ? get<T>(), which throws on
// null, while handlers using value(key, default) already treat null as absent.
// Dropping the nulls once, here, means no handler has to test for them, and a
// client (or MCP scaffolding) that serialises unused optionals as null is not
// rejected for the shape of its request. Unknown null arguments stay visible so
// validate_arguments() can still name them.
std::optional<json> drop_null_optionals(const std::string& tool_name, const json& arguments) {
    if (!arguments.is_object()) return std::nullopt;
    const json properties = declared_properties(tool_name);
    bool has_droppable_null = false;
    for (auto it = arguments.begin(); it != arguments.end(); ++it) {
        const std::string key = it.key();
        const bool mcp_metadata = !key.empty() && key[0] == '_';
        if (!mcp_metadata && it.value().is_null() && properties.contains(key))
            has_droppable_null = true;
    }
    if (!has_droppable_null) return std::nullopt;

    json kept = arguments;
    for (auto it = kept.begin(); it != kept.end();) {
        const std::string key = it.key();
        const bool mcp_metadata = !key.empty() && key[0] == '_';
        if (!mcp_metadata && it.value().is_null() && properties.contains(key))
            it = kept.erase(it);
        else
            ++it;
    }
    return kept;
}

std::string validate_arguments(const std::string& tool_name, const json& arguments) {
    const json* schema = find_tool_schema(tool_name);
    if (!schema) return ""; // Unknown tools are rejected by call_tool() with their own message.

    if (!arguments.is_object())
        return "Invalid arguments for " + tool_name + ": expected an object of named arguments, got "
               + type_name(arguments) + ".";

    const json accepted = accepted_arguments(tool_name);
    const std::string accepted_list = joined(accepted, ", ");
    const json properties = declared_properties(tool_name);
    const json required = schema->contains("inputSchema") && schema->at("inputSchema").contains("required")
                              ? schema->at("inputSchema")["required"] : json::array();

    // 1. Unknown arguments, and declared-but-unimplemented ones. MCP-01's root
    //    cause is silent acceptance: an agent sends a filter it believes applies
    //    and the server ignores it. Both shapes are refused, with different
    //    messages. Keys prefixed '_' are MCP client metadata (`_meta`,
    //    `_progressToken`), not tool input.
    for (auto it = arguments.begin(); it != arguments.end(); ++it) {
        const std::string key = it.key();
        if (!key.empty() && key[0] == '_') continue;
        std::string drift = unimplemented_argument(tool_name, properties, key);
        if (!drift.empty()) return drift;
        bool known = false;
        for (const auto& name : accepted)
            if (name.get<std::string>() == key) { known = true; break; }
        if (known) continue;
        std::string message = "Unknown argument for " + tool_name + ": \"" + key
                            + "\" is not an argument this tool reads. Accepted arguments: "
                            + accepted_list + ".";
        // Suggest the closest accepted name: `symboltype` or `symbol_types` is
        // almost always meant to be a filter the tool does implement, and naming
        // it is more actionable than listing them all.
        auto fold = [](std::string s) {
            for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (s.size() > 3 && s.back() == 's') s.pop_back(); // plural typo: symbol_types -> symbol_type
            return s;
        };
        std::string best;
        size_t best_prefix = 0;
        size_t best_distance = 0;
        for (const auto& name : accepted) {
            const std::string candidate = name.get<std::string>();
            std::string left = fold(key), right = fold(candidate);
            if (left.empty() || right.empty()) continue;
            size_t common = 0;
            while (common < left.size() && common < right.size() && left[common] == right[common]) ++common;
            if (common < 3) continue; // too little in common to be more than a coincidence
            size_t distance = left.size() > right.size() ? left.size() - right.size()
                                                         : right.size() - left.size();
            if (common > best_prefix || (common == best_prefix && distance < best_distance)) {
                best = candidate; best_prefix = common; best_distance = distance;
            }
        }
        if (!best.empty()) message += " Did you mean \"" + best + "\"?";
        return message;
    }

    // 2. Declared argument with the wrong JSON type. A handler reading it with
    //    get<T>() would throw, and the exception would reach the JSON-RPC layer as
    //    a transport-level -32600 — an error an agent cannot act on.
    for (auto it = arguments.begin(); it != arguments.end(); ++it) {
        if (!properties.contains(it.key())) continue;
        const std::string type = declared_type(properties[it.key()]);
        if (type.empty() || type_matches(type, it.value())) continue;
        std::string message = "Invalid argument for " + tool_name + ": \"" + it.key() + "\" must be of type "
                    + type + " (as declared by this tool's schema); received "
                            + type_name(it.value()) + ".";
        if (type == "integer") message += " Send the number unquoted, e.g. \"" + it.key() + "\": 50.";
        return message;
    }

    // repo_id is honoured for every tool (see accepted_arguments), so its type is
    // checked here even though it is not a per-tool schema property.
    if (arguments.contains("repo_id") && !arguments["repo_id"].is_null() && !arguments["repo_id"].is_string())
        return "Invalid argument for " + tool_name + ": \"repo_id\" must be a string; received "
             + type_name(arguments["repo_id"]) + ".";

    // 3. Enum-valued argument outside its declared domain. MCP-02 asked for
    //    descriptions to match behaviour: a value outside the domain cannot do
    //    what the tool describes, so it is named instead of answered as if a
    //    valid filter had been applied.
    for (auto it = arguments.begin(); it != arguments.end(); ++it) {
        if (!properties.contains(it.key())) continue;
        const json& prop = properties[it.key()];
        const json& value = it.value();
        const json allowed = allowed_values(prop);
        if (allowed.empty() || value.is_null()) continue;
        bool ok = false;
        for (const auto& candidate : allowed) {
            if (candidate == value) { ok = true; break; }
        }
        if (ok) continue;
        return "Invalid argument for " + tool_name + ": \"" + it.key() + "\" must be one of: "
             + joined(allowed, ", ") + "; received " + value.dump() + ". "
             + enum_violation_note(it.key());
    }

    // 4. Missing required argument. A distinct shape, because the fix is to add
    //    the field the message names.
    for (const auto& name : required) {
        const std::string key = name.get<std::string>();
        if (arguments.contains(key) && !arguments[key].is_null()) continue;
        std::string message = "Missing required argument for " + tool_name + ": \"" + key + "\".";
        auto prop_it = properties.find(key);
        if (prop_it != properties.end() && prop_it->contains("description"))
            message += " " + prop_it->at("description").get<std::string>();
        message += " Accepted arguments: " + accepted_list + ".";
        return message;
    }

    return "";
}

// ---- progressive retrieval modes (MCP-03) ----

// Decide which declared level answers one read call, with the rule that caused
// it. An out-of-domain `mode` never reaches here: validate_arguments() rejects it
// against the tool's enum first, so a wrong level is an error naming the accepted
// ones rather than a silent fall-back to an expensive one.
ReadMode resolve_read_mode(const json& arguments, const std::vector<std::string>& allowed,
                          const std::string& default_mode, const std::string& range_mode) {
    auto one_of = [&](const std::string& candidate) {
        return std::find(allowed.begin(), allowed.end(), candidate) != allowed.end();
    };

    ReadMode decided;
    if (arguments.contains("mode")) {
        const std::string requested = arguments["mode"].get<std::string>();
        if (one_of(requested)) {
            decided.mode = requested;
            decided.decided_by = "explicit";
            return decided;
        }
    }
    // No explicit level: a requested line range is itself a statement of intent —
    // the caller wants that text. Held as the second rule (not folded into the
    // default) so a ranged call written before modes existed keeps returning
    // exactly what it used to, and the envelope can say which rule applied.
    const bool ranged = arguments.contains("start_line") || arguments.contains("end_line");
    if (ranged && one_of(range_mode)) {
        decided.mode = range_mode;
        decided.decided_by = "line_range";
        return decided;
    }
    decided.mode = default_mode;
    decided.decided_by = "default";
    return decided;
}

// Byte cap for a tool's `content` field (MCP-03). Mirrors SEC-01's rule that a
// guard an agent can weaken is not a guard: only the environment sets it.
int64_t output_byte_cap() {
    constexpr int64_t kDefaultCap = 262144; // 256 KiB of source text
    const char* raw = std::getenv("AI_TOOLS_FILE_CONTENT_MAX_BYTES");
    if (!raw || !*raw) return kDefaultCap;
    errno = 0;
    char* end = nullptr;
    const long long value = std::strtoll(raw, &end, 10);
    if (errno != 0 || end == raw) return kDefaultCap; // unparsable: keep the operator's default
    if (value <= 0) return -1;                        // explicitly disabled
    return value;
}

// ---- self-healing index gate ----

namespace {

// Repositories above this size are never auto-indexed implicitly: the caller
// has to ask for it explicitly instead of being blocked by a long scan.
int auto_index_limit() {
    constexpr int kDefaultLimit = 60000;
    const char* raw = std::getenv("AI_TOOLS_AUTO_INDEX_LIMIT");
    if (!raw || !*raw) return kDefaultLimit;
    char* end = nullptr;
    const long value = std::strtol(raw, &end, 10);
    if (end == raw || *end != '\0' || value <= 0 || value > 10000000)
        return kDefaultLimit;
    return static_cast<int>(value);
}

int coverage_gate_ttl_ms() {
    // 60s: the coverage gate walks the repository to re-verify the index. On
    // large repos that walk (plus canonicalisation of every kept path) cost
    // tens of seconds, and a 10s TTL made every query over that threshold pay
    // it. 60s keeps staleness detection prompt while making the walk a
    // once-a-minute cost instead of a once-per-query cost.
    constexpr int kDefaultTtl = 60000;
    const char* raw = std::getenv("AI_TOOLS_COVERAGE_GATE_MS");
    if (!raw || !*raw) return kDefaultTtl;
    char* end = nullptr;
    const long value = std::strtol(raw, &end, 10);
    if (end == raw || *end != '\0' || value < 0 || value > 3600000)
        return kDefaultTtl;
    return static_cast<int>(value);
}

struct CoverageCacheEntry {
    indexer::Coverage coverage;
    std::chrono::steady_clock::time_point checked_at;
};

std::mutex& coverage_cache_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<std::string, CoverageCacheEntry>& coverage_cache() {
    static std::unordered_map<std::string, CoverageCacheEntry> entries;
    return entries;
}

void coverage_json(const indexer::Coverage& cov, json& out) {
    json c;
    c["coverage"] = indexer::coverage_name(cov.coverage);
    c["complete"] = (cov.coverage == indexer::IndexCoverage::full_fresh);
    c["files_indexed"] = cov.files_indexed;
    c["files_total"] = cov.files_total;
    if (cov.full_index_covered >= 0) c["files_covered_by_last_full_scan"] = cov.full_index_covered;
    if (cov.stale_records > 0) c["stale_files"] = cov.stale_records;
    if (cov.tombstoned_records > 0) c["tombstoned_files"] = cov.tombstoned_records;
    if (cov.walk_truncated) c["walk_truncated"] = true;
    if (cov.walk_failed) c["walk_failed"] = true;
    // IDX-04: records whose stored knowledge no longer matches the bytes on
    // disk, with a capped sample, so a blocked query is diagnosable instead
    // of an empty result.
    if (cov.touched_records > 0) {
        c["touched_files"] = cov.touched_records;
        if (!cov.touched_sample.empty()) c["touched_paths"] = cov.touched_sample;
    }
    if (!cov.coverage_certified_at.empty()) c["coverage_certified_at"] = cov.coverage_certified_at;
    if (!cov.last_full_index_at.empty()) c["last_full_index_at"] = cov.last_full_index_at;
    if (!cov.last_error.empty()) c["last_scan_error"] = cov.last_error;
    // DEP-03: re-indexing one file invalidates the records derived from it, so
    // a per-file update can leave the repository coverage non-fresh even though
    // the updated file itself is now correct. Without the hint the agent sees
    // stale counts with no explanation of what to call next.
    if (cov.stale_records > 0) {
        c["hint"] = std::to_string(cov.stale_records) +
                    " tracked file(s) hold knowledge derived from content that changed (an include or "
                    "import of theirs was re-indexed). They are re-parsed on next access, or now: call "
                    "the index tool with repo_id and no file_path to settle the whole repository.";
    }
    out["index_coverage"] = c;
}

} // namespace

// Report what one single-file update invalidated (DEP-03): the transitive
// dependents whose derived knowledge was dropped. Every re-indexing entry
// point answers with the same shape, so an agent does not have to guess which
// tool propagates and which one silently re-indexes a single file.
// Emitted when the update propagated; `always` keeps the documented edit
// envelope shape even when a leaf file invalidated nobody.
void attach_dependents_report(json& result, const indexer::UpdateReport& report, bool always) {
    if (!always && !report.propagated) return;
    result["dependents_invalidated"] = static_cast<int>(report.dependents.size());
    result["dependents"] = json::array();
    for (size_t i = 0; i < report.dependents.size() && i < 50; ++i)
        result["dependents"].push_back(report.dependents[i]);
    if (report.dependents.size() > 50) result["dependents_truncated"] = true;
    if (report.truncated) {
        result["dependents_capped"] = true;
        result["note_capped"] = "Dependent collection stopped at the safety cap; run a full index scan to reconcile the rest.";
    }
}

void report_index_coverage(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                           json& result, const std::string* status_override) {
    if (repo_id.empty()) return;
    indexer::Coverage cov = indexer::repo_coverage(store, repo_id, 0);
    coverage_json(cov, result);
    result["index_status"] = status_override ? *status_override : indexer::coverage_name(cov.coverage);
}

// Gate for repository-level queries. The persisted index may only be read
// when a completed full scan actually covers the repository: the mere
// presence of indexed rows is never treated as proof of a complete index
// (IDX-01). An index produced by on-demand single-file indexing is reported
// as partial and triggers a full scan; a full scan whose coverage no longer
// matches the repository (files added, removed, or edited outside the
// server) triggers a re-scan.
//
// Returns false when the query must not be answered from the index; the
// result then carries the coverage and a hint on what to call next.
bool ensure_repo_indexed(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                         const repository::RepoInfo& repo, json& result) {
    PERF_SCOPE("tools.ensure_repo_indexed");
    if (repo_id.empty() || repo.root_path.empty()) return true; // nothing to ensure

    const int ttl_ms = coverage_gate_ttl_ms();
    if (ttl_ms > 0) {
        std::lock_guard<std::mutex> lock(coverage_cache_mutex());
        auto it = coverage_cache().find(repo_id);
        if (it != coverage_cache().end() &&
            std::chrono::steady_clock::now() - it->second.checked_at <
                std::chrono::milliseconds(ttl_ms) &&
            it->second.coverage.coverage == indexer::IndexCoverage::full_fresh) {
            coverage_json(it->second.coverage, result);
            result["index_status"] = "index_full";
            PERF_COUNTER("tools.ensure_repo_indexed.coverage_cache_hit");
            return true;
        }
    }

    // Ground truth walk, bounded: never let a huge repository turn a query
    // into a minutes-long scan. The bound is only a guard here; the full scan
    // itself uses the real coverage.
    const int kBudget = auto_index_limit();

    indexer::Coverage before = indexer::repo_coverage(store, repo_id, kBudget);
    if (before.coverage == indexer::IndexCoverage::full_fresh) {
        PERF_COUNTER("tools.ensure_repo_indexed.full_covered");
        if (ttl_ms > 0) {
            std::lock_guard<std::mutex> lock(coverage_cache_mutex());
            coverage_cache()[repo_id] = {before, std::chrono::steady_clock::now()};
        }
        coverage_json(before, result);
        result["index_status"] = "index_full";
        return true;
    }

    coverage_json(before, result);
    PERF_COUNTER("tools.ensure_repo_indexed.needs_full_scan");
    PERF_COUNTER(std::string("tools.ensure_repo_indexed.") + indexer::coverage_name(before.coverage));

    if (before.walk_failed) {
        result["index_status"] = "index_failed";
        result["hint"] = "The repository root cannot be read; a complete index cannot be verified. "
                         "Check repo_id/root_path and retry.";
        return false;
    }

    if (before.walk_truncated || before.files_total > kBudget) {
        // Repository larger than the implicit-index budget, with or without a
        // partial index: say so instead of blocking the call with a scan whose
        // cost nobody asked for.
        result["index_status"] = "not_indexed";
        result["hint"] = "Repository has at least " + std::to_string(before.files_total) +
                         " indexable files and needs a complete index before repo-level queries are "
                         "trustworthy. Call the index tool with repo_id to run the full scan.";
        return false;
    }

    indexer::FullScanResult scan = indexer::index_repository(store, repo_id);
    if (!scan.ok) {
        // DB-01: name the cause the scan reported (scan.error recorded by
        // FullScanResult, mirrored into indexing_state.last_error and shown in
        // index_coverage.last_scan_error). 'The scan did not complete' without
        // the cause is not actionable.
        result["index_status"] = "index_failed";
        result["hint"] = "The full scan did not complete"
                        + (scan.error.empty() ? "" : ": " + scan.error) +
                        ". Answering from this index would report results from an "
                        "incomplete index. Call the index tool with repo_id and retry.";
        return false;
    }

    indexer::Coverage after = indexer::repo_coverage(store, repo_id, kBudget);
    if (after.coverage == indexer::IndexCoverage::full_fresh && ttl_ms > 0) {
        std::lock_guard<std::mutex> lock(coverage_cache_mutex());
        coverage_cache()[repo_id] = {after, std::chrono::steady_clock::now()};
    }
    coverage_json(after, result);
    if (before.coverage == indexer::IndexCoverage::partial) {
        result["note"] = "The index only covered individual files; a full repository scan was run first.";
    }

    if (after.coverage == indexer::IndexCoverage::full_fresh) {
        result["index_status"] = (before.coverage == indexer::IndexCoverage::not_indexed)
                                     ? "auto_indexed"
                                     : "reindexed_full";
        return true;
    }

    // IDX-04 guard: the scan completed, yet the re-validated coverage is still
    // not provably fresh. That used to surface as an empty result identical to
    // a search without hits, and every later query re-ran the same inconclusive
    // scan. State it explicitly instead, with the records that block the gate:
    // a repeated gate failure is a condition to report, not to reiterate.
    result["index_status"] = "index_stale_after_scan";
    std::string why = after.touched_records > 0
                          ? std::to_string(after.touched_records) + " tracked file(s) whose stored "
                                "knowledge no longer matches the content on disk"
                          : after.walk_failed ? "the repository root could not be re-read"
                                              : "the tracked records no longer match the certified coverage";
    result["hint"] = "A full scan just completed but coverage is still not verifiable: " + why +
                     ". Repo-level results were not answered from the index. Per-file tools "
                     "(file_content, summary) remain reliable. Check the touched paths above "
                     "(edited, moved, or unreadable since the scan) and call the index tool "
                     "with repo_id to re-scan.";
    return false;
}

void invalidate_repo_coverage_cache(const std::string& repo_id) {
    std::lock_guard<std::mutex> lock(coverage_cache_mutex());
    coverage_cache().erase(repo_id);
}

// ---- pagination ----

// In-memory pagination for result arrays: keeps responses token-lean.
// Adds <prefix>_total/_returned/_truncated/_next_offset when paging applies.
void paginate_array(json& arr, const json& arguments, json& result,
                    const std::string& prefix, int default_limit) {
    int limit = (arguments.contains("limit") && arguments["limit"].is_number_integer())
                    ? arguments["limit"].get<int>() : default_limit;
    int offset = (arguments.contains("offset") && arguments["offset"].is_number_integer())
                     ? arguments["offset"].get<int>() : 0;
    if (limit < 0) limit = 0;
    if (offset < 0) offset = 0;

    int total = static_cast<int>(arr.size());
    json page = json::array();
    for (int i = offset; i < total && static_cast<int>(page.size()) < limit; ++i)
        page.push_back(arr[i]);
    int returned = static_cast<int>(page.size());
    bool truncated = offset + returned < total;
    bool paged = truncated || offset > 0 ||
                 arguments.contains("limit") || arguments.contains("offset");

    arr = std::move(page);
    if (paged) {
        result[prefix + "_total"] = total;
        result[prefix + "_returned"] = returned;
        result[prefix + "_truncated"] = truncated;
        if (truncated) result[prefix + "_next_offset"] = offset + returned;
    }
}

}
