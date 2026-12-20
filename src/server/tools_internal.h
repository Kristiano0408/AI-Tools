#pragma once

// Internal shared declarations for the tool layer. Not part of the public
// MCP API (that is tools.h); these are the building blocks the per-tool
// handler files (tools_query.cpp, tools_actions.cpp) share.

#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

#include "engine/knowledge_store.h"
#include "engine/repository.h"
#include "engine/indexer.h"

namespace tools {

using nlohmann::json;
// Shared per-call context: the resolved repository, its opened store, and
// the tool arguments. Built once by call_tool() and passed to each handler.
struct ToolContext {
    knowledge_store::KnowledgeStore& store;
    const std::string& repo_id;
    const repository::RepoInfo& repo;
    const json& arguments;
};

// ---- shared helpers (implemented in tools_support.cpp) ----

std::string tool_result(const json& payload);
std::string tool_error(const std::string& message);

// ---- argument contract (MCP-01 / MCP-02) ----
//
// The tool JSON Schemas published by list_tools() are the single source of
// truth for what each tool accepts, and every tools/call is checked against
// them before dispatch. Previously the schema was only a listing and each
// handler re-read the arguments by hand, so a declared parameter could drift
// from the code reading it (MCP-01: `symbol_type` was declared, never applied;
// MCP-02: descriptions promised a flexibility the handlers did not implement).

// The published schema entry for one tool, or nullptr for an unknown tool.
// Implemented in tools.cpp, where the schemas live.
const json* find_tool_schema(const std::string& tool_name);

// Argument names actually consumed by the tool handler (not derived from its
// schema). The tests compare this set with the published properties.
std::vector<std::string> honored_arguments_for(const std::string& tool_name);

// Every argument name this tool honours: handler-owned names plus repo_id
// (repository routing is common to all tools).
json accepted_arguments(const std::string& tool_name);

// Check a tools/call payload against that tool's schema. Returns an empty
// string when the arguments are usable, else a message naming the offending
// argument, what the schema expects, and the accepted names. Never throws:
// a bad argument must not travel to the JSON-RPC layer as a transport error.
std::string validate_arguments(const std::string& tool_name, const json& arguments);

// True when a value sent for one of this tool's declared optional properties is
// an explicit null. Several handlers read optionals as `contains(key) ? get<T>()`,
// which throws on null — while null already means "not provided" for handlers using
// value(key, default). call_tool() drops those nulls once, up front, so every
// handler sees each argument as either absent or correctly typed. Clients and MCP
// scaffolding routinely send explicit nulls for unused optionals (`"depth": null`);
// that is a shape of the client's request, not a bad argument.
std::optional<json> drop_null_optionals(const std::string& tool_name, const json& arguments);

// ---- progressive retrieval modes (MCP-03) ----
//
// A read tool must not default to the most expensive shape. `file_content` used
// to return the whole file whenever no line range was given, so an agent that
// only needed a signature or a summary still paid for the full source. Each read
// tool now declares its levels as a schema enum, and ONE documented rule decides
// which one answers:
//   1. an explicit `mode` always wins;
//   2. otherwise a line range implies the range level (`source` for file_content),
//      so every ranged call written before this change behaves exactly as before;
//   3. otherwise the cheapest level that still answers the common question
//      (`outline` for file_content; `source` for symbol_source, whose whole
//      purpose is one symbol's body).
// validate_arguments() already rejects a value outside the declared enum before a
// handler runs; this resolver only decides the default, and reports which rule
// applied so the envelope never leaves an agent guessing why the answer came back
// at the level it did.
struct ReadMode {
    std::string mode;       // the level that will answer
    std::string decided_by; // "explicit" | "line_range" | "default"
};

// Implemented in tools_support.cpp; shared by every tool with progressive levels
// so the rule above cannot drift between two handlers.
ReadMode resolve_read_mode(const json& arguments, const std::vector<std::string>& allowed,
                          const std::string& default_mode, const std::string& range_mode);

// Byte cap for the source a read tool returns (MCP-03). Like execute's limits
// (SEC-01), it comes from the environment, never from the arguments: a client
// cannot widen the bound it is subject to. AI_TOOLS_FILE_CONTENT_MAX_BYTES
// overrides the default; 0 disables the cap. A value <= 0 is returned as -1 and
// means "no cap"; a capped answer must always report the real size alongside
// `content_truncated`, because a truncated body presented as a complete one is
// a wrong answer, not a cheaper one.
int64_t output_byte_cap();

std::vector<std::string> registered_repo_ids();

// Gate for repository-level queries: guarantees that the persisted index
// really covers the whole repository before a repo-level query reads it, and
// describes the coverage in the result (index_status + index_coverage).
// Returns false when the query must not be answered from the index.
bool ensure_repo_indexed(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                         const repository::RepoInfo& repo, json& result);

// Drop a cached full-fresh coverage check after any server-known index write.
void invalidate_repo_coverage_cache(const std::string& repo_id);

// Attach the current coverage of a repository index to a tool result so an
// agent can tell a complete index from a partial or stale one.
void report_index_coverage(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                           json& result, const std::string* status_override = nullptr);

// Attach what a single-file re-index invalidated (DEP-03): the transitive
// dependents whose symbols/summaries were dropped and whose records are now
// marked stale. Used by every tool that re-indexes one file (index with
// file_path, edit, file_content, summary, code_analysis) so the propagation
// is visible from every entry point, not only from edit.
void attach_dependents_report(json& result, const indexer::UpdateReport& report,
                              bool always = false);

void paginate_array(json& arr, const json& arguments, json& result,
                    const std::string& prefix, int default_limit);

std::string resolve_repo(const json& arguments, knowledge_store::KnowledgeStore*& store);

// When several registered repositories match the client-declared workspace
// roots, resolve_repo picks one and records the alternatives here so the
// tool layer can surface them (the agent should then pass repo_id).
json& workspace_ambiguity_hints();

// Repositories an unscoped query may read: those matching the client's MCP
// workspace roots when announced, else all registered ones. Tags `result`
// with search_scope/workspace_roots and any ambiguity candidates.
std::vector<std::string> search_target_repos(json& result);

std::string guarded_path(const repository::RepoInfo& repo, const std::string& file_path);

// ---- tool handlers (query tools in tools_query.cpp, action tools in tools_actions.cpp) ----

std::string handle_repository_search(const ToolContext& ctx);
std::string handle_symbol_search(const ToolContext& ctx);
std::string handle_file_content(const ToolContext& ctx);
std::string handle_symbol_source(const ToolContext& ctx);
std::string handle_dependency_graph(const ToolContext& ctx);
std::string handle_file_tree(const ToolContext& ctx);
std::string handle_code_analysis(const ToolContext& ctx);

std::string handle_summary(const ToolContext& ctx);
std::string handle_symbol_summary(const ToolContext& ctx);
std::string handle_index(const ToolContext& ctx);
std::string handle_edit(const ToolContext& ctx);
std::string handle_execute(const ToolContext& ctx);

}
