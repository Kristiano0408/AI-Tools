#pragma once

#include <string>
#include <cstdint>

namespace knowledge_store {
class KnowledgeStore;
}

namespace repository {

struct RepoInfo {
    std::string repo_id;    // stable identity: hash of canonical root path
    std::string root_path;  // canonical absolute path
    std::string name;
    std::string db_path;    // per-repository knowledge database
    std::string created_at;
    std::string updated_at;
};

// Root of the on-disk data area (databases). Override with the
// AI_TOOLS_DATA_DIR environment variable; defaults to $HOME/.ai-tools.
// Kept separate from the executable so installs can relocate the binary.
std::string data_dir();

// Global registry database (repo_id -> root_path)
std::string registry_db_path();

// Stable identity for a repository root (hash of canonical absolute path)
std::string repo_identity(const std::string& root_path);

// Location of the per-repository knowledge database
std::string get_db_path(const std::string& root_path);

// Get or create repository identity; registers it in the global registry and
// ensures the per-repository knowledge database exists.
RepoInfo get_or_create_repository(const std::string& root_path);

// Look up a repository by identity via the global registry.
// Returns RepoInfo with an empty repo_id when unknown.
RepoInfo lookup_repository(const std::string& repo_id);

// Open the per-repository knowledge store for the given root (creating it).
bool open_repo_store(const std::string& root_path, knowledge_store::KnowledgeStore& store);

// Validate that a repository identity is registered
bool repository_exists(const std::string& repo_id);

// ---- connection reuse (perf) ----
//
// Every tool call used to open registry.db and the per-repository knowledge
// database from scratch: two sqlite3_open calls, WAL/busy_timeout/foreign_keys
// PRAGMAs and a schema bootstrap, per call. The cache below keeps the opened
// connections alive for the process lifetime, so resolve_repo() and the
// cross-repository search branches hand back an already-open store.
//
// The cache is keyed on the CURRENT data directory: data_dir() reads
// AI_TOOLS_DATA_DIR, which tests re-point per scenario, so a data-directory
// change invalidates the cache automatically instead of answering from the
// previous directory's connections.
//
// The cached store may be used by SEVERAL callers at once: the MCP server
// dispatches tool calls on worker threads (see server.cpp), and two calls on
// the same repository share the cached connection. KnowledgeStore serializes
// every statement on its own mutex (see knowledge_store.h), so the
// connection is safe; SQLite's thread-safety mode is not load-bearing here.

// The registry connection, opened once on first use per data directory.
knowledge_store::KnowledgeStore& registry_store();

// The cached per-repository connection for this root, opened on first use.
// Returns nullptr when the database cannot be opened.
knowledge_store::KnowledgeStore* cached_repo_store(const std::string& root_path);

// The cached per-repository connection for a registered repository id, opened
// on first use. Returns nullptr when the id is unknown or the database could
// not be opened.
knowledge_store::KnowledgeStore* cached_repo_store_by_id(const std::string& repo_id);

}
