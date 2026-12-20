# AI-Tools — Repository Intelligence MCP Server

> **Credits & disclosure**: the architecture, design ideas, and domain vision behind
> this project are the creator's own; the implementation, however, is **primarily
> vibe-coded** (AI-assisted generation), then manually reviewed, profiled, and
> tested to meet the quality bar described below.

## Architecture Overview

AI-Tools is a production-quality Model Context Protocol (MCP) server that provides an AI coding agent with **persistent, structured knowledge** of a code repository. It exposes the MCP **`tools`, `resources`, and `prompts` interfaces**: the tools do the work, the resources let clients attach repository context (indexed files, semantic summaries, repository overviews) to the model **without spending tool calls**, and the prompts ship ready-made, grounded workflows (architecture explanation, impact analysis, symbol refactoring) the client can offer as reusable commands. It is not a collection of stateless filesystem utilities — it is an **internal repository knowledge engine** that owns, maintains, and reuses repository intelligence across tool calls and server restarts.

---

## Design Philosophy

| Principle | Implementation |
|-----------|----------------|
| **Knowledge ownership** | The MCP server owns all repository state. The AI agent never rebuilds knowledge manually. |
| **Incremental over full** | Changed files trigger targeted refreshes, never full rescans. |
| **Hash-driven validity** | Every cached artifact is tied to a file content hash. Staleness is detected automatically. |
| **Repository isolation** | Each repository has a unique identity. Knowledge from Repository A never leaks to Repository B. |
| **Graceful degradation** | A parsing failure in one file never breaks the rest of the repository. |

---

## High-Level Architecture

```
┌─────────────────────────────────────────────────────────────┐
│                    MCP Client (AI Agent)                    │
└──────────────────────┬──────────────────────────────────────┘
                        │  JSON-RPC over stdio
┌──────────────────────┴──────────────────────────────────────┐
│                   AI-Tools MCP Server                       │
│                                                             │
│  ┌──────────┐  ┌──────────┐  ┌──────────┐  ┌──────────┐  │
│  │  tree()  │  │ inspect()│  │  read()  │  │ search() │  │
│  └──────────┘  └──────────┘  └──────────┘  └──────────┘  │
│  ┌──────────┐  ┌──────────┐  ┌──────────┐  ┌──────────┐  │
│  │  deps()  │  │  edit()  │  │ execute()│  │ summary()│  │
│  └──────────┘  └──────────┘  └──────────┘  └──────────┘  │
│                                                             │
│  ┌──────────────────────────────────────────────────────┐  │
│  │              Tool Router / Validation                │  │
│  └──────────────────────────────────────────────────────┘  │
│                                                             │
│  ┌──────────────────────────────────────────────────────┐  │
│  │           Repository Knowledge Engine                │  │
│  │                                                      │  │
│  │  ┌─────────────┐  ┌──────────────┐  ┌───────────┐  │  │
│  │  │ Repository  │  │ Knowledge    │  │  Indexer  │  │  │
│  │  │ Identity    │  │ Store        │  │ (tree-    │  │  │
│  │  │ Manager     │  │ (SQLite)     │  │  sitter)  │  │  │
│  │  └─────────────┘  └──────────────┘  └───────────┘  │  │
│  │  ┌─────────────┐  ┌──────────────┐  ┌───────────┐  │  │
│  │  │ Content     │  │ Cache        │  │  Deps     │  │  │
│  │  │ Hasher      │  │ Manager      │  │  Analyzer │  │  │
│  │  └─────────────┘  └──────────────┘  └───────────┘  │  │
│  │  ┌─────────────┐  ┌──────────────┐                 │  │
│  │  │ Semantic    │  │  Command     │                 │  │
│  │  │ Summary     │  │  Executor    │                 │  │
│  │  │ Store       │  │             │                 │  │
│  │  └─────────────┘  └──────────────┘                 │  │
│  └──────────────────────────────────────────────────────┘  │
└─────────────────────────────────────────────────────────────┘
                        │
┌──────────────────────┴──────────────────────────────────────┐
│              Persistent Knowledge Store                     │
│              (SQLite — one file per repository)             │
│                                                             │
│  tables:                                                    │
│    repositories   — repo identity & metadata               │
│    files          — file metadata (path, hash, lang, etc.) │
│    symbols        — parsed symbol info                     │
│    dependencies   — dependency graph edges                 │
│    summaries      — semantic summaries with validity       │
│    indexing_state — last-indexed timestamps & status       │
└─────────────────────────────────────────────────────────────┘
```

---

## Component Details

### 1. Repository Identity Manager

**Purpose**: Distinguish repositories and associate knowledge with the correct one.

**Mechanism**:
- Each repository root is assigned a stable identity derived from its absolute path
- The `repositories` table stores: `repo_id`, `root_path`, `name`, `created_at`, `updated_at`
- Repository boundaries are enforced on every tool call — operations cannot escape the target root
- Multiple repositories can coexist without cross-contamination

### 2. Knowledge Store (SQLite)

**Purpose**: Persistent, structured storage for all repository intelligence.

**Design**:
- One SQLite database file per repository, stored in a deterministic location (`~/.ai-tools/repos/<repo_hash>/knowledge.db`)
- External to the source repository — no pollution of the working tree
- All tables use content-hash associations for validity tracking
- Indexed columns for efficient lookup (path, symbol name, dependency edges)

**Schema**:

```
repositories
  └─ repo_id (PK), root_path, name, created_at, updated_at

files
  └─ file_id (PK), repo_id (FK), path, content_hash, language,
     file_type, size_bytes, line_count, last_indexed_at,
     is_binary, is_deleted

symbols
  └─ symbol_id (PK), file_id (FK), name, symbol_type, signature,
     start_line, end_line, scope, is_declaration, is_definition,
     is_exported, content_hash_at_index, qualified_name, body_hash

dependencies
  └─ dep_id (PK), repo_id (FK), source_path, target_path,
     source_symbol, target_symbol, dep_type, dep_direction

summaries
  └─ summary_id (PK), file_id (FK), content_hash, summary_text,
     created_at, invalidated_at, is_valid

symbol_summaries
  └─ symbol_summary_id (PK), file_id (FK), symbol_key, symbol_type,
     body_hash, start_line, end_line, summary_text, model_version,
     prompt_version, verification_state, created_at, invalidated_at,
     is_valid
  UNIQUE(file_id, symbol_key, symbol_type, body_hash)

indexing_state
  └─ repo_id (PK), last_full_index_at, last_incremental_at,
     status, files_indexed, files_total
```

### 3. Content Hasher

**Purpose**: Detect file changes without comparing full contents.

**Mechanism**:
- SHA-256 hash of raw file bytes
- Every cached artifact (symbols, dependencies, summaries) stores the content hash at the time of indexing
- On `inspect()` or any read operation, the current hash is compared to the stored hash
- Mismatch → stale → invalidate and re-index
- Match → reuse cached data

### 4. Cache Manager

**Purpose**: Manage cache validity and trigger invalidation.

**Mechanism**:
- **File-level invalidation**: When a file changes, only that file's cached artifacts are invalidated
- **Transitive invalidation**: When a header file changes, all files that include it are marked stale
- **Summary invalidation**: Semantic summaries are invalidated when their source file's hash changes
- **Dependency graph invalidation**: When a file's symbols change, its dependency edges are invalidated
- **No full-repo invalidation**: A single file change never triggers a full rescan

### 5. Indexer (Tree-Sitter Based)

**Purpose**: Parse source files and extract structural information.

**Language Support** (priority order):

| Priority | Languages | Extensions | Parser |
|----------|-----------|-----------|--------|
| 1 | C, C++, CUDA | `.c` `.cpp` `.cc` `.cxx` `.c++` `.h` `.hpp` `.hxx` `.hh` `.h++` `.cu` `.cuh` | tree-sitter-c, tree-sitter-cpp, tree-sitter-cuda |
| 2 | Python | `.py` | tree-sitter-python |
| 3 | JS/TS, Java, Go, Ruby, Rust | `.js` `.jsx` `.ts` `.tsx` `.java` `.go` `.rb` `.rs` | regex fallback (declared list) |
| — | anything else | — | **not indexed** (`skipped_language`) |

Which files the index owns is decided by **one** vocabulary: `parser::get_language_from_extension()` (exposed as `tree_sitter_source_extensions()` ∪ `regex_source_extensions()` = `supported_source_extensions()`). The parser dispatch, the repository walk, the coverage counts and the indexer's language gate all ask that one table, so they cannot disagree about the same file. Priority 3 is a **declared** list, not a catch-all: a language reaches the regex fallback only by being listed there. The last row is not "a source language we do not support" but "a file this index does not own": documentation, data, binaries, or a source language absent from the declared list. A binary snapshot never produces symbols, at any priority.

**Parsing Strategy**:
- Tree-sitter AST traversal for C/C++/CUDA: extracts classes, methods, structs, namespaces, enums, macros, CUDA kernels, host/device functions
- Tree-sitter AST traversal for Python: extracts classes, functions, imports, decorators
- Regex fallback for the declared Priority-3 languages: basic structural patterns only (class/function/struct/interface/enum and function/def/func/fn declarations; import/include/require/use/from dependencies), line-level
- **Parsing failures are isolated**: A failure in one file never prevents indexing of other files
- **Partial compilation tolerance**: Static analysis works even when the repository does not compile
- **Parsing failures are isolated**: A failure in one file never prevents indexing of other files
- **Partial compilation tolerance**: Static analysis works even when the repository does not compile

**Indexed Information**:
- File-level: path, language, file type, size, line count, binary flag
- Symbol-level: name, type, signature, start/end lines, scope, declaration/definition status, export status
- Dependency-level: includes, imports, forward references

### 6. Dependency Analyzer

**Purpose**: Build and query the dependency graph.

**Mechanism**:
- **File dependencies**: `#include`, `#import`, `import`, `from ... import` statements, resolved to real repository files where possible
- **Symbol dependencies**: function/method call edges extracted from the AST (`call_expression` / `call` nodes), attributed to the enclosing function with qualified caller names (`indexer::index_file`, `Config.validate`)
- **Direction support**: `in` (what target depends on / callers), `out` (what depends on target / callees), `both`
- **Depth support**: 1 (direct) or N (transitive, file-level)
- **Graph storage**: Directed edges in the `dependencies` table (`dep_type = 'include' | 'import' | 'call'`)
- **Graph traversal**: Recursive CTE queries for transitive dependencies
- **Stored and reused**: The dependency graph is persisted and refreshed incrementally

### 7. Semantic Summary Store

**Purpose**: Store and manage human-readable semantic summaries for files.

**Mechanism**:
- Summaries are associated with the content hash of their source file
- `is_valid` flag tracks whether the summary matches the current file state
- `invalidated_at` timestamp records when a summary became stale
- `inspect()` returns cached summaries when valid
- `write_summary()` stores a new summary and marks the old one as invalidated
- Summaries include: module responsibility, architectural role, exported symbols, dependencies, callers
- **Per-symbol summaries** (`symbol_summaries`): a summary for one function/class, identified by `(file_id, qualified_name, symbol_type)` and validated against the SHA-256 of that symbol's **body** (`start_line..end_line`), not the whole file. Two functions in the same file have independent hashes: an edit confined to one never invalidates the other's summary; a reverted edit revives the summary matching the restored bytes at the next re-index

### 8. Command Executor

**Purpose**: Execute build, test, and verification commands.

**Mechanism** (`src/utils/process_runner.cpp`):
- Commands execute in the repository root directory (`chdir` in the child)
- Replaces `std::system` with `fork` + `execv("/bin/sh", {sh, -c, cmd})`, so bounds can be applied to the child before it starts
- Wall-clock timeout: an expired command is killed (`SIGKILL`) together with its whole **process group**, so nothing keeps running after the reply (also `stdin` is `/dev/null`: a command can never block the tool waiting for input)
- Resource limits via `setrlimit`: `RLIMIT_NOFILE` always applied; `RLIMIT_AS` / `RLIMIT_CPU` / `RLIMIT_FSIZE` opt-in through the environment (`RLIMIT_AS` misleads legitimate heavy builds)
- Output captured to private unlinked `mkstemp` files, clamped to a byte cap with the full sizes reported
- The wait status is classified, not guessed: `exited` (exit code only here), `signaled` (signal + name), `timed_out`, `spawn_failed` (exec errno delivered through a `CLOEXEC` handshake pipe)
- Security limits come from the `AI_TOOLS_EXECUTE_*` environment, never from tool arguments, so a client cannot weaken them; `AI_TOOLS_ALLOW_EXECUTE=0` disables the tool
- **Not a sandbox**: the command runs with the privileges of the process hosting AI-Tools — no filesystem or network isolation. Path validation and repository boundary enforcement still apply to the other tools.

### 9. Tool Router & Validation

**Purpose**: Validate tool arguments and route to the correct handler.

**Mechanism**:
- All tool inputs are validated before execution
- Path arguments are resolved relative to the repository root
- Invalid line ranges are rejected with clear error messages
- Repository boundary checks prevent access to unrelated files

---

## Tool Specifications

Implemented MCP tools (see `src/server/tools.cpp`):

### MCP Resources

The server also implements the MCP **Resources** interface (`src/server/resources.cpp`): `resources/list`, `resources/templates/list`, `resources/read`. Clients can attach repository context to any prompt **without a tool call** — resources can be referenced/attached directly (Claude Desktop, Cursor, VS Code).

URI scheme (`repo://` custom scheme; `file://` accepted only for paths inside a registered repository):

| URI | Contents |
|---|---|
| `repo://<repo_id>/file/<rel-path>` | Text content of an indexed/plain repository file (same text guard as `file_content`: binary files rejected, oversized files capped). `<rel-path>` is relative to the repository root; `file:///<abs-path>` maps to the same resource. |
| `repo://<repo_id>/file/<rel-path>#summary` | The cached **semantic summary** of that file (only while valid for the current content hash). |
| `repo://<repo_id>/summary` | The stored **repository-level semantic summary**. |
| `repo://<repo_id>/index` | Machine-readable repository overview: files, symbols, dependency counts, index status (the persisted knowledge, no tool call needed). |
| `repo://registry/index` | Registry-level index: all registered repositories (id, name, root path, db path). |

`resources/list` params: `repo_id` / `path` (omit both to list across **all** registered repositories), `cursor` (offset pagination), `limit` (page size, default 200). Results are `text/plain` and `application/json` text resources; `resources/subscribe` is not supported (returns `-32002` per spec). Standard MCP error codes: `-32602` invalid params, `-32002` resource not found, `-32603` internal error.

### MCP Prompts

The server also implements the MCP **Prompts** interface (`src/server/prompts.cpp`): `prompts/list` and `prompts/get`. Prompts are ready-made workflow templates that **ground the agent in the indexed knowledge before it acts** — instead of improvising a method for recurring tasks, the client injects a prompt whose text instructs the agent to pull facts from the index overview, dependency graph, and call graph. The `initialize` response advertises the `prompts` capability (`{"listChanged": false}`).

| Prompt | Required arguments | Optional | What it drives |
|---|---|---|---|
| `explain-architecture` | — | `repo_id` | Structured overview: purpose, module map from the indexed inventory, dependency flow, key abstractions, entry points — every claim must cite a real file. |
| `impact-analysis` | `target` (file path or symbol) | `repo_id` | Blast radius of a change: dependents via `dependency_graph` (direction=in) and call-graph callers, transitive reach, risk classification, verification plan. |
| `refactor-symbol` | `symbol` | `intent`, `repo_id` | Coherent interface change: current contract, full caller list from the index, ordered edit plan that keeps the tree buildable, consistency checks. |

`prompts/get` validates the argument contract before rendering: missing name, unknown argument, non-string value, or missing required argument → `-32602`; unknown prompt → `-32002` (error `data` carries the prompt `name`). The result is `{description, messages:[{role, content:[{type:"text", text}]}]}` — messages the client injects straight into the conversation. Repository resolution mirrors the resources layer: explicit `repo_id` → client-declared workspace roots → the single registered repository; when none resolves, the rendered prompt instructs the agent to resolve the target first instead of guessing.

> **Client note**: VS Code Copilot currently exposes MCP tools and resources but has no UI for MCP prompts (they are not shown as slash commands). The prompts still work there — ask the agent to use them (it can call `prompts/get`) — or mirror them as `.prompt.md` files in `.github/prompts/` for native slash commands. Claude Desktop and other clients that implement the prompts UI surface them automatically.

### `file_tree(path, repo_id?, max_depth?)`
Returns the directory structure as a nested JSON tree. Skips `.git`, `build`, `node_modules`, `__pycache__`. Configurable depth limit.

### `file_content(file_path, repo_id?, path?, mode?, start_line?, end_line?, limit?, offset?)`
`inspect()` + progressive reading (MCP-03 / MCP-04): `mode` defaults to `outline` (metadata, indexed symbols with their stable composite identity, line ranges, and body hashes, plus summary states, without returning file text). Other modes: `metadata` (minimal file info), `signature` (symbol identity + declared signatures), `summary` (includes file and symbol semantic summary text), `source` (file text or line range; implied when `start_line`/`end_line` are passed without mode), `full` (all information in one call). Output is capped by `AI_TOOLS_FILE_CONTENT_MAX_BYTES` (default 256 KiB) with `content_truncated`, total bytes, and resumable line hints. Symbols and summary states support pagination (`limit`/`offset`) with `<array>_total/_returned/_truncated/_next_offset`. Self-healing: stale or unindexed files are re-indexed automatically and invalidated dependents are reported (`dependents_invalidated`).

### `repository_search(query, repo_id?, scope?, file_type?, symbol_type?, limit?, offset?)`
Searches the repository index for files (path match) and symbols. Optional scope: directory subtree and file-type filter. Returns path, language, line count, symbol context.

### `symbol_search(name, repo_id?, symbol_type?, limit?, offset?)`
Searches indexed symbols across one or all registered repositories with strongest-match tiers (`exact_qualified`, `exact_name`, `substring`). The qualified name shown in results is the exact `symbol` argument for `symbol_summary` and `symbol_source`. Returns signature, file, line range, and callers.

### `dependency_graph(file_path? | symbol?, repo_id?, direction?, depth?)`
Analyzes dependencies for files or symbols. `direction`: `in` (what depends on target / callers), `out` (what target depends on / callees), `both`. `depth`: 1 = direct, >1 = transitive BFS. Include/import edges are resolved to real repository paths so reverse lookups work. With `symbol`, returns call-graph callers/callees extracted from AST call edges. `symbol_search` also reports callers. Uses the persisted dependency graph.

### `edit(file_path, repo_id?, start_line, end_line, new_content)`
Safe line-oriented editing. Replaces exactly the requested range, preserves unrelated content. After edit: writes the file, invalidates symbols/dependencies/summaries, re-indexes the file, and lazily invalidates transitive dependents for headers.

### `execute(command, repo_id, timeout_ms?)`
Executes commands in the repository root (boundary enforced). NOT a sandbox: commands run with the privileges of the process hosting AI-Tools (no filesystem or network isolation). Enforced instead: wall-clock timeout (an expired command is SIGKILLed with its process group), resource limits (`RLIMIT_NOFILE` always; memory/CPU/file-size via env), and a byte cap on stdout/stderr with `*_truncated` + `*_bytes_total`. The answer classifies how the run ended — `termination`: `exited` (with `exit_code`, only then), `signaled` (with `signal`/`signal_name`), `timed_out`, `spawn_failed` (with `errno`) — a nonzero exit is the command's result, never a tool error. Limits come from `AI_TOOLS_EXECUTE_TIMEOUT_MS`, `AI_TOOLS_EXECUTE_MAX_OUTPUT_BYTES`, `AI_TOOLS_EXECUTE_MAX_MEMORY_MB`, `AI_TOOLS_EXECUTE_MAX_CPU_SECONDS`, `AI_TOOLS_EXECUTE_MAX_FILE_MB`, `AI_TOOLS_EXECUTE_MAX_OPEN_FILES`; `timeout_ms` may only lower the configured bound or extend it up to 600000. `AI_TOOLS_ALLOW_EXECUTE=0` disables the tool.

### `index(repo_id?, path?, file_path?)`
Full or incremental indexing. `index_repository` walks the tree and **skips files whose content hash is unchanged**; `file_path` indexes a single file. Records `indexing_state` (status, files indexed/total). **Usually optional** — see Self-Healing below; use it to warm/force an index, for repos above the auto-index size gate, or after bulk changes.

### `summary(repo_id, file_path?, write?)`
Reads a valid cached summary (validated against the current content hash) or stores a new one, marking the old summary invalidated. Repository-level summaries supported.

### `symbol_summary(repo_id, file_path?, symbol?, symbol_type?, write?, model_version?, prompt_version?, limit?, offset?)`
Per-symbol semantic summaries (function/class level). Modes: `file_path + symbol + write` stores a summary for that symbol; `file_path + symbol` reads it; `file_path` alone lists the file's symbols with each symbol's summary state (`valid`/`stale`/`none`); without `file_path` lists the repository's stored symbol summaries (through the coverage gate). Symbol names are qualified with the language separator (`indexer::index_file`, `Config.save`); an ambiguous bare name returns `status:"ambiguous_symbol"` with `candidates[]` instead of guessing. A summary is served only while the stored **body hash** still matches the live symbol body: `stale_symbol_body` carries the symbol's live line range to regenerate it, `stale_file_index` says to re-index the file — a missing, stale, or ambiguous summary is never an empty answer that looks like the others.

### `symbol_source(repo_id, file_path, symbol, symbol_type?, mode?, path?)`
Reads the source of **exactly one symbol** (its implementation body with `mode: "source"`, default; or identity and signature only with `mode: "metadata"`), addressed by the stable composite identity `file_path + qualified_name + symbol_type` (MCP-04). Verified by content hash against disk (IDX-03/IDX-04), never by timestamp: reads the file once and slices lines from the verified buffer. Ambiguous bare names return `status: "ambiguous_symbol"` with `candidates[]` instead of guessing. Distinguishes `symbol_not_indexed` (with `available_symbols[]`), `file_not_indexed`, `file_unindexable`, and `file_index_stale`. Automatic per-file self-healing with dependent invalidation report (`dependents_invalidated`, DEP-03). Subject to the same `AI_TOOLS_FILE_CONTENT_MAX_BYTES` cap as `file_content`.

### `code_analysis(file_path, repo_id?)`
Line statistics (code/comment/blank) plus symbol-type counts from the index.

---

## Indexing Strategy

### Initial Indexing
Triggered on first use of a new repository or when no indexing state exists.

Repository scans process files in bounded chunks. A fixed worker pool performs
file reads, SHA-256 hashing, and parsing in parallel; SQLite remains confined to
the calling thread and commits each chunk transactionally. `AI_TOOLS_INDEX_WORKERS`
overrides the worker count (`0` forces serial execution); the default uses the
available hardware concurrency. `AI_TOOLS_INDEX_BATCH_FILES` sets the chunk size
(default `512`).

1. Walk the repository tree (respecting `.gitignore` and common exclusions)
2. Classify each file: language, file type, binary vs text — only files whose extension the index owns are walked (see Language Support above); a file no parser owns is never even read
3. Compute content hash for each file
4. Parse source files with tree-sitter, or the regex fallback for the declared Priority-3 languages
5. Extract symbols and dependency edges
6. Store all results in the knowledge store
7. Record indexing state

### Incremental Indexing
Triggered when a file changes (detected via content hash). Every re-indexing path — the `edit` tool, single-file `index`, the self-heal on `file_content`/`summary`/`code_analysis`, and the full scan — goes through the same single update entry point (`index_snapshot`), so the propagation below is not something a tool has to remember to do.

1. Detect changed file (current hash ≠ stored hash)
2. Collect the file's transitive include/import dependents **before** anything is deleted
3. Re-parse only the changed file
4. Invalidate symbols from the changed file
5. Invalidate dependency edges involving the changed file
6. Invalidate semantic summaries for the changed file
7. Mark transitive dependents as stale (drop their symbols/summaries, keep their edges) — all in the **same transaction** that writes the new snapshot
8. **Unchanged files are never reprocessed**, and an unchanged snapshot propagates nothing

### Header Dependency Propagation (C/C++)
When a header file changes — through any entry point, including a change made outside the server (an editor, `git`, another process) that is later re-indexed:
1. Find all files that include the header (stored in dependency graph), transitively, with a cycle guard and a safety cap
2. Mark those files' cached data as stale (their symbols and summaries are dropped; their edges are kept so the chain stays traversable)
3. On next access to a stale file, re-parse it; a full scan settles the whole chain before certifying coverage
4. This is lazy — not eager — to avoid unnecessary work; the invalidation itself is eager and atomic with the re-index

### Deleted File Reconciliation
Files removed from disk (by any tool: `git rm`, an editor, a shell command) are reconciled by the next full scan (`index` without `file_path`, or any repo-level query triggering a rescan):

1. Walk the tree and compare the files found against the records the index tracks
2. Mark the live dependents of a deleted file as stale **before** their edges are dropped, so they get re-parsed instead of keeping knowledge derived from the removed file
3. Tombstone the missing records (`is_deleted = 1`, kept for audit) and remove their symbols, dependency edges, and invalidate their summaries — in a single transaction scoped to that repository only (all-or-nothing, with rollback on any failure)
4. Tombstoned records stop answering any search, symbol, file or graph query; `index_coverage.tombstoned_files` exposes the audit count
5. A tombstoned file that reappears on disk is resurrected by the next index (record becomes live again, edges re-created)

Until reconciliation runs, a repository whose tracked files no longer match disk is reported as `index_stale` (never `index_full`), so repo-level queries rescan instead of answering from a stale index. Coverage freshness is content-based: full scans stamp `content_verified_at` even for unchanged files, and a newer mtime is checked against the stored content hash before the index is rejected. If a scan completes but coverage still cannot be trusted, repo-level tools return `index_status: "index_stale_after_scan"` with a diagnostic hint and touched paths instead of an empty result indistinguishable from no matches. `index_coverage` may include `touched_files`, `touched_paths`, and `coverage_certified_at`.

Repo-level query gating performs a bounded coverage walk. `AI_TOOLS_AUTO_INDEX_LIMIT`
sets the implicit-index/walk limit (default `60000`); larger repositories require
an explicit `index` call. A verified `full_fresh` gate result is reused for
`AI_TOOLS_COVERAGE_GATE_MS` milliseconds (default `10000`) and invalidated by
server-known index writes. Changes made outside the server are detected at the
next gate after that TTL. Set the TTL to `0` to disable this cache.

Substring searches use SQLite FTS5 with the trigram tokenizer when the system
SQLite provides it. Existing databases are backfilled once and maintained by
triggers. SQLite builds without FTS5/trigram keep the same `LIKE` behavior; short
queries also use `LIKE`.

---

## Parser / Indexer Strategy

### C / C++ / CUDA (Priority 1)
- **Parser**: tree-sitter with `tree-sitter-c`, `tree-sitter-cpp`, `tree-sitter-cuda` grammars
- **AST traversal**: Custom visitor that extracts:
  - Classes (with inheritance, methods, access specifiers)
  - Structs (with members)
  - Namespaces (with nesting)
  - Free functions (with signatures, overloads)
  - Enums (with values)
  - Macros (with definitions)
  - CUDA kernels (`__global__` functions)
  - Host/device functions (`__host__`, `__device__`)
  - Templates (with template parameters)
  - Include relationships (`#include`)
  - Forward declarations vs definitions
- **Failure handling**: a tree-sitter parse failure (or ABI mismatch) yields base metadata only (path, size, line count, binary flag) — no regex re-extraction and no semantic claims

### Python (Priority 2)
- **Parser**: tree-sitter-python (`tree_sitter_python` grammar)
- **Extracts**: classes, functions (incl. `async def`), imports, decorators, module-level assignments
- **No external dependency**: no Python interpreter required

### Declared Fallback Languages (Priority 3)
- **Parser**: regex fallback (declared extensions: `.js .jsx .ts .tsx .java .go .rb .rs`)
- **Extracts**: basic structural patterns (class/function/struct/interface/enum and function/def/func/fn declarations; import/include/require/use/from dependencies), line-level
- **Limitation**: no semantic understanding, but provides structural metadata; binary snapshots yield no symbols

### Not indexed
- Any other extension maps to `unknown`: `index_file()`/`index_snapshot()` skip it **before reading**, the full scan's walk never counts it, `index` reports `skipped_language`, and per-symbol tools answer `file_not_indexable`. Its text remains readable through `file_content`/resources.

---

## Cache / Invalidation Strategy

### Validity Model
Every cached artifact has an associated content hash. Validity is determined by comparing the current file hash to the hash at the time of caching.

### Invalidation Levels

| Level | Trigger | Scope |
|-------|---------|-------|
| File | Content hash change | Single file's symbols, dependencies, summary |
| Transitive | Header file change (any re-indexing path) | All files that include the header, transitively |
| Summary | Source file change | Semantic summary for that file and its dependents |
| Dependency | Symbol change | Dependency edges involving that symbol |
| Deleted file | Full-scan walk finds a tracked file missing | That file's symbols, dependency edges and summary removed; its dependents re-indexed; record kept as tombstone |

Invalidation is centralized in one update entry point (`index_snapshot`): the propagation to dependents is a property of the module, not a step each handler must call. A per-file update that invalidates dependents is reported (`dependents_invalidated` / `dependents`), and the repository coverage exposes the resulting stale records with an actionable hint (`index_coverage.hint`).

### No Full-Repo Invalidation
A single file change never triggers a full repository rescan. Only affected artifacts are invalidated and refreshed on demand.

### Stale Data Detection
Before returning cached data, the system checks:
1. Is the content hash current?
2. Is the summary invalidated?
3. Is the dependency graph stale?
If any check fails, the data is refreshed before return.

---

## File Structure

```
AI-Tools/
├── README.md                    # This file
├── CMakeLists.txt               # Build configuration
├── install.sh                   # Installer: build + install + DB init + VS Code mcp.json
├── update.sh                    # Updater: fetch latest from GitHub, rebuild, reinstall
├── src/
│   ├── main.cpp                 # Server entry point
│   ├── server/
│   │   ├── server.cpp           # JSON-RPC / MCP transport
│   │   ├── server.h
│   │   ├── tools.cpp            # Tool router: schemas + dispatch
│   │   ├── tools.h
│   │   ├── tools_internal.h     # ToolContext + shared helper contract
│   │   ├── tools_support.cpp    # Repo resolution, self-healing, pagination
│   │   ├── tools_query.cpp      # Read-only handlers (search/content/graph)
│   │   ├── tools_actions.cpp    # summary/index/edit/execute handlers
│   ├── engine/
│   │   ├── repository.cpp       # Repository identity manager + cached store registry
│   │   ├── knowledge_store.cpp  # SQLite knowledge store (prepared-statement cache, PRAGMAs, FTS5)
│   │   ├── content_hasher.cpp   # SHA-256 content hashing
│   │   ├── cache_manager.cpp    # Cache validity & invalidation
│   │   ├── indexer.cpp          # Incremental indexing driver (parallel chunk pipeline)
│   │   ├── text_search.cpp      # FTS5 trigram search helpers + LIKE fallback detection
│   │   ├── parser.cpp           # Language dispatch + basic metadata
│   │   ├── parser/
│   │   │   ├── cpp_parser.cpp   # C/C++ tree-sitter parser
│   │   │   ├── cuda_parser.cpp  # CUDA tree-sitter parser
│   │   │   ├── python_parser.cpp# Python tree-sitter parser
│   │   │   └── ts_parser_cache  # Thread-local TSParser cache (zero-overhead reuse)
│   │   ├── dependency_graph.cpp # Dependency analysis
│   │   ├── symbol_index.cpp     # Symbol queries (LIMIT push-down)
│   │   └── summary_store.cpp    # Semantic summary store
│   └── utils/
│       ├── path_utils.cpp       # Path validation & repository boundary
│       ├── file_utils.cpp       # File I/O utilities
│       ├── worker_pool.cpp      # Raw function-pointer worker pool (AI_TOOLS_INDEX_WORKERS)
│       └── process_runner.cpp   # External process execution helper
├── tests/
│   ├── test_main.cpp            # Aggregate test runner
│   ├── test_parsers.cpp         # Parser + indexer end-to-end tests
│   ├── test_store.cpp           # Store / cache / repository tests
│   ├── test_symbol_summaries.cpp # Per-symbol summary tests (SUM-01)
│   ├── test_text_search.cpp      # FTS5 trigram / LIKE fallback tests
│   ├── test_index_parallel.cpp   # Parallel vs serial indexing equivalence tests
│   └── test_tools.cpp           # Tool layer + JSON-RPC server tests
└── third_party/
    ├── tree-sitter/             # tree-sitter runtime
    └── grammars/                # Pre-generated C/C++/Python grammars
```

---

## Build & Run

### Prerequisites
- C++23 compiler (gcc 13+)
- CMake 3.16+
- SQLite3 and OpenSSL development libraries (FTS5 trigram is optional; searches fall back to `LIKE`)
- pkg-config

### Build
```bash
cmake -S . -B build
cmake --build build -j
```

Performance instrumentation (refactor baseline): build with `-DAI_TOOLS_DEBUG=ON`
to enable `PERF_*` probes (`src/utils/perf_metrics.h`). Every probe is compiled
away in a normal/Release build, so performance testing uses the default build
with zero overhead. The aggregated probe table prints to stderr at exit:
```bash
cmake -S . -B build-debug -DAI_TOOLS_DEBUG=ON && cmake --build build-debug -j
AI_TOOLS_DATA_DIR=/tmp/ai-tools-perf ./build-debug/ai-tools --register /path/to/repo
```

### Run
```bash
./build/ai-tools   # MCP server over stdio (JSON-RPC 2.0)
```

Optional: pass repository roots as arguments to register and index them at startup:
```bash
./build/ai-tools /path/to/repo
```

One-shot helpers (used by the installer, also handy manually):
```bash
./build/ai-tools --init-db              # create data dir + registry database, exit
./build/ai-tools --register /path/repo  # register+index a repo without starting the server
```

### Install (`install.sh`)
```bash
./install.sh                 # build Release, install, create databases, write VS Code config
./install.sh --prefix ~/.local --workspace /path/to/project
./install.sh --uninstall     # remove binary + data dir + VS Code entry
```
What it does:
1. Builds in a dedicated `build-release/` directory (`-DAI_TOOLS_DATA_DIR=<data-dir>` compiles the data location into the binary).
2. Installs the executable to `<prefix>/bin/ai-tools`.
3. Creates the database area in `<prefix>/share/ai-tools` — **separate from the executable** (`registry.db` + `repos/<repo_id>/knowledge.db`); overridable anytime with `AI_TOOLS_DATA_DIR`.
4. Registers (and indexes) the current directory plus any `--register PATH` repositories.
5. Merges an `ai-tools` entry into the VS Code user `mcp.json` (`~/.config/Code/User/mcp.json`), preserving existing servers; `--workspace DIR` also writes a project `.vscode/mcp.json`; `--no-vscode` skips both.

Restart VS Code (or "MCP: Restart Servers") after installing.

### Update (`update.sh`)
```bash
./update.sh                # fetch latest (newest tag, else default branch), rebuild, reinstall
./update.sh --check        # only report whether an update is available
./update.sh --list-refs    # list remote tags/branches
./update.sh --ref v1.2.0   # update to a specific tag/branch
./update.sh --fresh        # ignore the local clone, download a temporary one
```
- If the current directory is a clone of the repository, the update runs in place (`fetch` + fast-forward); otherwise the latest version is shallow-cloned from GitHub into a temporary directory (removed afterwards; `--keep` retains it).
- Reinstallation reuses `install.sh` from the fetched tree, so the layout, VS Code config, and data directory handling stay identical.
- **Databases are preserved**: the installed data dir is untouched; the new binary upgrades the schema in place. A stamp file (`<data-dir>/.update-stamp`) records the installed source revision for `--check`.

### Data directory resolution
1. `AI_TOOLS_DATA_DIR` environment variable (set by the installer in `mcp.json`)
2. the compiled-in default (`-DAI_TOOLS_DATA_DIR=...` at configure time)
3. `$HOME/.ai-tools` (fallback used by plain dev builds)

### Use from VS Code (MCP)
This workspace ships a `.vscode/mcp.json` that launches the server and registers
the current repository. Open any file with Copilot Chat and the AI-Tools tools
become available (Output → MCP → ai-tools shows the server log).

For another workspace, create `.vscode/mcp.json`:
```json
{
  "servers": {
    "ai-tools": {
      "type": "stdio",
      "command": "/absolute/path/to/ai-tools/build/ai-tools",
      "args": ["${workspaceFolder}"]
    }
  }
}
```

Tools also auto-resolve the repository from a `path` argument, the working
directory, or the single registered repository — `repo_id` is optional for
everything except `execute` (which requires it for the security boundary).

Recommended agent flow: `index` (first use) → `file_tree` / `repository_search` / `symbol_search`
→ `file_content` (mode `outline` for structure) → `symbol_summary` (read cached summary)
→ `symbol_source` (read single function/method body when needed, avoiding whole-file token consumption)
→ `summary` (write/cache semantic knowledge).

### Test
```bash
cmake --build build
cd build && ctest --output-on-failure   # or: ./run_tests
```

---

## Known Limitations

1. **CUDA kernel analysis**: CUDA kernel launch configuration (`<<<grid, block>>>`) is parsed but not fully analyzed for runtime behavior.
2. **Template instantiation**: Template argument deduction is not performed; only template declarations are indexed.
3. **Conditional compilation**: `#ifdef` / `#ifndef` blocks are parsed but not evaluated; all branches are indexed.
4. **Build-system integration**: Makefile/CMake dependency analysis is regex-based, not semantic.
5. **Large repositories**: Repositories with >50,000 files may have slower initial indexing. Incremental updates remain fast.
6. **Non-UTF8 files**: Binary detection handles most cases, but exotic encodings may fall back to regex parsing.
7. **Call graph resolution (PAR-02/PAR-03)**: Query-time resolution uses live indexed declarations for C/C++/CUDA receivers, implicit `this`, declared bases and arity narrowing. Matching tiers are labelled and short-circuit; substring is a named last resort. Ambiguity returns full candidate identities instead of guessing. Python/regex remain spelling-only. Argument-type overload selection, `auto`/typedef/template deduction, function pointers, indirect calls and dispatch beyond declared bases remain unresolved; the MCP response reports these limitations.
