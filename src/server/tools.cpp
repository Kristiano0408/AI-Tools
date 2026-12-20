// MCP tool router: schema listing and dispatch to the per-tool handlers.
// Shared helpers live in tools_support.cpp; query handlers in tools_query.cpp;
// mutating handlers in tools_actions.cpp.

#include "server/tools.h"
#include "server/tools_internal.h"

#include "engine/knowledge_store.h"
#include "engine/repository.h"
#include "utils/perf_metrics.h"

#include <nlohmann/json.hpp>
#include <string>

using namespace nlohmann;

namespace tools {

namespace {

// MCP-01/MCP-02: the tool JSON Schemas are the SINGLE source of truth for what
// each tool accepts. Before this, the schema lived only inside list_tools() and
// every handler re-derived the argument list by hand, so a declared parameter
// could drift away from the code that reads it (the structural cause of MCP-01:
// an agent sending `symbol_type` believed it filtered, and nothing applied it).
// `call_tool()` now validates every call against this table before dispatching,
// so an unusable argument is rejected as a tool error naming it, instead of
// being silently ignored or raising a transport-level -32600.
const json& tool_schemas() {
    static const json schemas = json::parse(R"json([
        {
            "name": "repository_search",
            "description": "Search indexed file paths and symbol names by substring; this searches indexed metadata, not file contents. scope and file_type filter both file and symbol results; symbol_type filters symbol results. With repo_id the search is limited to one repository; otherwise it is scoped to MCP workspace roots (roots/list), or all registered repositories if no roots were announced. Cross-repository results include repo_id. Only declared arguments are accepted.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "query": {"type": "string", "description": "Search query (substring match on paths and symbol names)"},
                    "repo_id": {"type": "string", "description": "Repository ID (recommended; omit to search repositories matching the client workspace roots, or all registered ones when no roots are announced)"},
                    "path": {"type": "string", "description": "Repository root used to resolve the target repository when repo_id is omitted."},
                    "scope": {"type": "string", "description": "Directory subtree to limit the search"},
                    "file_type": {"type": "string", "description": "Filter by file type (source, header, etc.)"},
                    "symbol_type": {"type": "string", "enum": ["class", "function", "async_function", "namespace", "enum", "struct", "union", "typedef", "using", "variable", "decorator", "kernel", "device_function", "host_function"], "description": "Filter symbols by parser type (class, function, async_function, namespace, enum, struct, union, typedef, using, variable, decorator, kernel, device_function, host_function)."},
                    "limit": {"type": "integer", "description": "Max results per array (default 50)"},
                    "offset": {"type": "integer", "description": "Result offset for pagination"}
                },
                "required": ["query"]
            }
        },
        {
            "name": "symbol_search",
            "description": "Search indexed symbols by name: exact qualified_name first, then exact bare name, then substring of either. Returns only the strongest matching tier and reports match_mode; the qualified spelling shown in the results is the exact `symbol` argument accepted by `symbol_summary` and `symbol_source` to target that symbol unambiguously; substring results are approximate leads, not an identity claim. symbol_type filters candidates. With repo_id it also returns call-graph callers resolved by qualified name and recorded receiver (syntactic; member calls are annotated 'via <receiver>'); semantic overload resolution is not provided. Without repo_id, results are scoped to MCP workspace roots, or all registered repositories when no roots were announced. Only declared arguments are accepted.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "name": {"type": "string", "description": "Symbol name or pattern"},
                    "repo_id": {"type": "string", "description": "Repository ID (optional; workspace-root scoped when omitted)"},
                    "path": {"type": "string", "description": "Repository root used to resolve the target repository when repo_id is omitted."},
                    "symbol_type": {"type": "string", "enum": ["class", "function", "async_function", "namespace", "enum", "struct", "union", "typedef", "using", "variable", "decorator", "kernel", "device_function", "host_function"], "description": "Filter by parser symbol type."},
                    "limit": {"type": "integer", "description": "Max results per array (default 50)"},
                    "offset": {"type": "integer", "description": "Result offset for pagination"}
                },
                "required": ["name"]
            }
        },
        {
            "name": "file_content",
            "description": "Inspect + read a file at the level you ask for. mode values: 'outline' (DEFAULT: metadata, indexed symbols with their stable identity (qualified name, type, lines, body hash) and each symbol summary's state, WITHOUT any file or symbol text), 'metadata' (only path/language/size/hash/index status), 'signature' (identity plus declared signature per symbol), 'summary' (cached semantic summary text for the file and its symbols, with state and provenance), 'source' (file text: the requested line range, or the whole file when no range is given, which is reported with a hint), 'full' (everything at once, explicit opt-in). An explicit mode always wins; a line range without mode implies 'source', so a ranged call behaves exactly as before. Stale or never-indexed files are re-parsed automatically (self-healing); normally no explicit index call is needed. When the re-parse supersedes a different version, the files derived from it (include/import dependents, transitively) are invalidated in the same step and reported as dependents_invalidated. To read exactly one symbol's body, use symbol_source instead of a range. Only declared arguments are accepted.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "file_path": {"type": "string", "description": "Path to the file (absolute, or relative to repo root)"},
                    "repo_id": {"type": "string", "description": "Repository ID (optional; resolved from path, workspace roots, or cwd when omitted)"},
                    "path": {"type": "string", "description": "Repository root used to resolve the target repository when repo_id is omitted."},
                    "mode": {"type": "string", "enum": ["outline", "metadata", "signature", "summary", "source", "full"], "description": "Retrieval level. Default 'outline' (no file text). A line range without mode implies 'source'. 'full' opts back into metadata+symbols+summary+content in one call."},
                    "start_line": {"type": "integer", "description": "First line to return (1-based, optional; implies mode 'source' when mode is omitted)"},
                    "end_line": {"type": "integer", "description": "Last line to return (1-based inclusive, optional; implies mode 'source' when mode is omitted)"},
                    "limit": {"type": "integer", "description": "Max symbols/summaries listed per array (default 50)"},
                    "offset": {"type": "integer", "description": "Result offset for paginating the symbol inventory"}
                },
                "required": ["file_path"]
            }
        },
        {
            "name": "symbol_source",
            "description": "Read the source of EXACTLY ONE symbol: its body (mode 'source', default) or only its identity and signature (mode 'metadata'), selected by the stable composite identity file_path + qualified_name + symbol_type (MCP-04). symbol is the qualified name from the index (C++/CUDA 'ns::Class::method', Python 'Class.method'), or the bare name when it is unambiguous; symbol_type narrows an otherwise ambiguous match. An ambiguous query (overload, same name in two scopes) is refused with candidates listed, never resolved by guessing. The body is verified by hash, never by timestamp: the file's stored content hash must match the bytes on disk, and body_hash / body_hash_verified say whether the returned region still matches what the index derived (a body_hash of a pre-SUM-01 row is measured but reported body_hash_verified:false). Staleness is explicit and never an empty result: stale_file_index (re-index the file), symbol_not_indexed (pick a symbol from available_symbols), file_not_indexed (re-index), ambiguous_symbol (pick a candidate). Per-file tool: it self-heals a stale file (propagating to dependents, DEP-03, reported as dependents_invalidated) and needs no repository coverage certification. Only declared arguments are accepted.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "repo_id": {"type": "string", "description": "Repository ID"},
                    "file_path": {"type": "string", "description": "Path to the file (absolute, or relative to repo root)"},
                    "path": {"type": "string", "description": "Repository root used to resolve the target repository when repo_id is omitted."},
                    "symbol": {"type": "string", "description": "Qualified name (preferred) or bare name when unambiguous"},
                    "symbol_type": {"type": "string", "enum": ["class", "function", "async_function", "namespace", "enum", "struct", "union", "typedef", "using", "variable", "decorator", "kernel", "device_function", "host_function"], "description": "Filter candidates by parser symbol type (disambiguates overloads/same-name matches)."},
                    "mode": {"type": "string", "enum": ["source", "metadata"], "description": "'source' (default) returns the symbol's body; 'metadata' returns only identity, signature and line range."}
                },
                "required": ["repo_id", "file_path", "symbol"]
            }
        },
        {
            "name": "dependency_graph",
            "description": "Dependency analysis from the persisted graph. File queries traverse include/import edges: direction=out returns what the file depends on; direction=in returns files that depend on it; both returns both. depth=1 is direct; depth>1 traverses transitively in both directions with a safety cap, reported if reached. With symbol, queries direct call-graph callers/callees using PAR-02/PAR-03 resolution tiers (exact call-site, qualified identity, bare exact, declaration resolution, declared base, tail, substring). Returns callers/callees formatted with 'via <receiver/base>', overall resolution state, match_mode tier, candidate identities when ambiguous, unresolved limitation counts, and structured edges[] when include_edges=true. Type resolution is C/C++/CUDA only; Python and regex languages report spelling. Overload by argument type, templates, function pointers and indirect calls are not resolved (see limitation). depth>1 is not applied on symbol queries and the response says so. Provide file_path or symbol (symbol queries require repo_id). Only declared arguments are accepted.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "file_path": {"type": "string", "description": "Path to the file"},
                    "symbol": {"type": "string", "description": "Symbol name (file_path optional when given)"},
                    "repo_id": {"type": "string", "description": "Repository ID (required for symbol queries)"},
                    "path": {"type": "string", "description": "Repository root used to resolve the target repository when repo_id is omitted."},
                    "direction": {"type": "string", "enum": ["in", "out", "both"], "description": "out=dependencies of the target; in=dependents of the target; both=both directions."},
                    "depth": {"type": "integer", "description": "Traversal depth (1=direct, >1=transitive)"},
                    "include_edges": {"type": "boolean", "description": "When true, includes structured edges[] with resolution state, line and call details"},
                    "limit": {"type": "integer", "description": "Max edges per array (default 100)"},
                    "offset": {"type": "integer", "description": "Result offset for pagination"}
                }
            }
        },
        {
            "name": "summary",
            "description": "Read or write the semantic summary of a FILE or of a repository, and report honestly whether that summary is CURRENT. File level: the summary is stored against the file's content_hash and served only while the indexed hash AND the bytes on disk still match it; any re-index invalidates it automatically, including for files that include or import the changed file. Repository level (omit file_path): the summary is stored against the repository KNOWLEDGE REVISION — a hash of every live file record's content_hash — and served only while that revision is unchanged; repo_id is never the version, so a repository summary cannot stay readable after the files, symbols or dependencies it described changed. A superseded claim is reported as summary_status=stale_repository_knowledge with stored_content_hash vs knowledge_revision, never served as text. Reads annotate index_coverage: a matching revision proves the summary matches the INDEX, and index_coverage says whether that revision still matches the repository ON DISK (reading a repository summary never triggers a scan). summary_status values: ok, no_summary, stale_file_content, stale_repository_knowledge, summary_invalidated, no_indexed_records, file_not_indexed, storage_failure, read_failed — a blocked read is always distinguishable from 'nothing stored'. model_version/prompt_version are provenance, recorded on writes and returned on reads; verification_state says whether anything verified the text. Re-writing a summary for the same version replaces it in place. Omit file_path for the repository level. For per-function knowledge — the granularity that lets you answer a question about one symbol without reading its body — use the symbol_summary tool instead; the file summary is the aggregate level.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "file_path": {"type": "string", "description": "File path (optional for repo summary)"},
                    "repo_id": {"type": "string", "description": "Repository ID"},
                    "path": {"type": "string", "description": "Repository root used to resolve the target repository when repo_id is omitted."},
                    "write": {"type": "string", "description": "Summary text to store (attaches to the file's content hash, or to the repository knowledge revision when file_path is omitted)"},
                    "model_version": {"type": "string", "description": "Provenance: model that produced the text (recorded, and returned on reads)"},
                    "prompt_version": {"type": "string", "description": "Provenance: prompt/format version used (recorded, and returned on reads)"}
                },
                "required": ["repo_id"]
            }
        },
        {
            "name": "symbol_summary",
            "description": "Read, write, or list SEMANTIC SUMMARIES PER SYMBOL (function/method/class), the SUM-01 granularity: answer a question about one symbol without reading its body. A symbol summary is stored against the hash of that symbol's own region taken from the indexed snapshot, so it stays valid across a re-index of unchanged content and across an edit confined to another symbol, and becomes stale exactly when that symbol's bytes change (a stored file summary or a summary of a different symbol is never a substitute). Write: {file_path, symbol, write}. symbol is the qualified name from the index (C++/CUDA 'ns::Class::method', Python 'Class.method') or the bare name when unambiguous; if several symbols match (overload, same name in two scopes) the call fails with the candidates listed instead of picking one. Read: {file_path, symbol}. List: {file_path} (no symbol) returns every symbol of the file with 'valid' / 'stale' / 'none', so you can pick a cached symbol instead of reading the file. Omitting file_path lists all indexed symbols with summaries across the repository. Any re-indexing invalidates them automatically, including for dependents that include or import a changed file. Staleness is reported explicitly (status), never as an empty result indistinguishable from 'nothing stored'.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "repo_id": {"type": "string", "description": "Repository ID"},
                    "file_path": {"type": "string", "description": "File path (required for write; omit to read/list across the repository)"},
                    "path": {"type": "string", "description": "Repository root used to resolve the target repository when repo_id is omitted."},
                    "symbol": {"type": "string", "description": "Qualified name (preferred) or bare name; required with write"},
                    "symbol_type": {"type": "string", "enum": ["class", "function", "async_function", "namespace", "enum", "struct", "union", "typedef", "using", "variable", "decorator", "kernel", "device_function", "host_function"], "description": "Filter candidates by parser symbol type (disambiguates overloads/same-name matches)."},
                    "write": {"type": "string", "description": "Summary text for this symbol (associates with the live body hash)"},
                    "model_version": {"type": "string", "description": "Provenance: model that produced the text"},
                    "prompt_version": {"type": "string", "description": "Provenance: prompt/format version used"},
                    "limit": {"type": "integer", "description": "Max results per array (default 50)"},
                    "offset": {"type": "integer", "description": "Result offset for pagination"}
                },
                "required": ["repo_id"]
            }
        },
        {
            "name": "index",
            "description": "Index a repository or a single file (incremental, hash-driven: unchanged files are skipped). Re-indexing a changed file also invalidates its transitive include/import dependents from either mode. Usually NOT required: the server self-heals (auto-indexes small repos on first query, re-parses stale files inline). Use to force/warm an index, to (re)index a repository above the auto-index size gate, or after bulk changes.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "repo_id": {"type": "string", "description": "Repository ID"},
                    "path": {"type": "string", "description": "Repository root to register/index (when repo_id unknown)"},
                    "file_path": {"type": "string", "description": "Specific file to index (optional)"}
                }
            }
        },
        {
            "name": "file_tree",
            "description": "Directory structure as a nested tree (skips .git, build, node_modules, __pycache__). Omit path to use the resolved repository root (resolved from path, workspace roots, or cwd).",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "path": {"type": "string", "description": "Directory path (optional when repo_id resolves a repository)"},
                    "repo_id": {"type": "string", "description": "Repository ID"},
                    "max_depth": {"type": "integer", "description": "Maximum recursion depth (default 4)"}
                }
            }
        },
        {
            "name": "edit",
            "description": "Safe line-oriented editing: replaces exactly the requested line range, preserves everything else, then re-indexes the file and invalidates caches (summaries, dependencies, transitive include/import dependents) in one step. Every other re-indexing path propagates the same way, so a file changed outside this tool still invalidates its dependents when it is next re-indexed. Prefer this tool over raw file writes so the index stays consistent immediately.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "file_path": {"type": "string", "description": "Path to the file"},
                    "repo_id": {"type": "string", "description": "Repository ID (optional; resolved from path, workspace roots, or cwd when omitted)"},
                    "path": {"type": "string", "description": "Repository root used to resolve the target repository when repo_id is omitted."},
                    "start_line": {"type": "integer", "description": "First line to replace (1-based)"},
                    "end_line": {"type": "integer", "description": "Last line to replace (1-based inclusive)"},
                    "new_content": {"type": "string", "description": "Replacement content"}
                },
                "required": ["file_path", "start_line", "end_line", "new_content"]
            }
        },
        {
            "name": "execute",
            "description": "Execute a build/test/verification command in the repository root (boundary enforced). NOT a sandbox: the command runs with the privileges of the process hosting AI-Tools, with no filesystem or network isolation. What is enforced: a wall-clock timeout (an expired command is SIGKILLed with its whole process group), resource limits (RLIMIT_NOFILE always; memory/CPU/file-size opt-in via the environment), and a byte cap on stdout/stderr with the full sizes reported. The result classifies how the run ended: termination 'exited' (exit_code present only then), 'signaled' (signal + signal_name), 'timed_out', or 'spawn_failed' (errno) — a nonzero exit is the command's result, never a tool error. Limits come from AI_TOOLS_EXECUTE_* environment variables, not from arguments, so a client cannot weaken them (timeout_ms may only lower the configured bound, or extend it up to 600s). Set AI_TOOLS_ALLOW_EXECUTE=0 to disable this tool entirely.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "command": {"type": "string", "description": "Shell command to execute"},
                    "repo_id": {"type": "string", "description": "Repository ID (command runs in its root)"},
                    "path": {"type": "string", "description": "Repository root used to resolve the target repository when repo_id is omitted."},
                    "timeout_ms": {"type": "integer", "description": "Optional wall-clock bound in ms (100..600000). Can only lower the configured bound; extend up to 600000."}
                },
                "required": ["command", "repo_id"]
            }
        },
        {
            "name": "code_analysis",
            "description": "Analyze a file. analysis_type=stats returns line/comment counts; analysis_type=symbols returns counts by indexed symbol type; omit it for both. Symbol counts use the live indexed record for this repository. A stale or never-indexed file is re-parsed first; invalidated dependents are reported. Only declared arguments are accepted.",
            "inputSchema": {
                "type": "object",
                "properties": {
                    "file_path": {"type": "string", "description": "File path"},
                    "repo_id": {"type": "string", "description": "Repository ID"},
                    "path": {"type": "string", "description": "Repository root used to resolve the target repository when repo_id is omitted."},
                    "analysis_type": {"type": "string", "enum": ["stats", "symbols"], "description": "Which analysis to run: 'stats' = line/comment counts only, 'symbols' = per-type symbol counts only. Omit for both."}
                },
                "required": ["file_path"]
            }
        }
    ])json");
    return schemas;
}

} // namespace

const json* find_tool_schema(const std::string& tool_name) {
    for (const auto& tool : tool_schemas())
        if (tool.value("name", "") == tool_name) return &tool;
    return nullptr;
}

std::string list_tools() {
    return tool_schemas().dump();
}

std::string call_tool(const std::string& tool_name, const json& arguments) {
    PERF_SCOPE("tools.call_tool." + tool_name);
    PERF_COUNTER("tools.call_tool.total");

    if (!find_tool_schema(tool_name)) return tool_error("Unknown tool: " + tool_name);

    // MCP-01: validate BEFORE resolving the repository. resolve_repo() itself
    // reads arguments["repo_id"] unguarded, so a malformed repo_id would raise
    // and surface as a transport-level -32600 at the JSON-RPC layer — an opaque
    // error an agent cannot act on. A rejected argument is a tool error that
    // names it and lists what the tool accepts.
    //
    // Declared optional arguments sent as explicit null mean "not provided"; they
    // are dropped here once, so no handler has to test for null (several read
    // optionals as contains(key) ? get<T>(), which would throw).
    std::optional<json> normalized = drop_null_optionals(tool_name, arguments);
    const json& effective = normalized ? *normalized : arguments;

    {
        std::string problem = validate_arguments(tool_name, effective);
        if (!problem.empty()) return tool_error(problem);
    }

    // Per-repository store: resolved from repo_id or a path argument. The
    // resolved store is the cached connection (repository::cached_repo_store),
    // so no per-call sqlite3_open + PRAGMA bootstrap happens here anymore.
    knowledge_store::KnowledgeStore fallback_store;
    knowledge_store::KnowledgeStore* resolved_store = nullptr;
    std::string repo_id = resolve_repo(effective, resolved_store);
    knowledge_store::KnowledgeStore& store = resolved_store ? *resolved_store : fallback_store;

    repository::RepoInfo repo;
    if (!repo_id.empty()) {
        repo = repository::lookup_repository(repo_id);
    }

    ToolContext ctx{store, repo_id, repo, effective};

    if (tool_name == "repository_search") return handle_repository_search(ctx);
    if (tool_name == "symbol_search") return handle_symbol_search(ctx);
    if (tool_name == "file_content") return handle_file_content(ctx);
    if (tool_name == "symbol_source") return handle_symbol_source(ctx);
    if (tool_name == "dependency_graph") return handle_dependency_graph(ctx);
    if (tool_name == "file_tree") return handle_file_tree(ctx);
    if (tool_name == "code_analysis") return handle_code_analysis(ctx);
    if (tool_name == "summary") return handle_summary(ctx);
    if (tool_name == "symbol_summary") return handle_symbol_summary(ctx);
    if (tool_name == "index") return handle_index(ctx);
    if (tool_name == "edit") return handle_edit(ctx);
    if (tool_name == "execute") return handle_execute(ctx);

    return tool_error("Unknown tool: " + tool_name);
}

}
