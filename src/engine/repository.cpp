#include "repository.h"
#include "knowledge_store.h"
#include "../utils/path_utils.h"
#include "../utils/perf_metrics.h"
#include "../engine/content_hasher.h"
#include <filesystem>
#include <iostream>
#include <sstream>
#include <iomanip>
#include <ctime>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace {

// Opened connections, cached for the process lifetime (see repository.h).
// Keyed by database path; the registry has its own single slot because it is
// always the same file.
//
// The cache is mutex-guarded because callers on different threads (the MCP
// server's request handlers) can look up the same path concurrently: without
// the lock two threads could both miss, both open, and one unique_ptr would
// leak while the map held the loser.
std::mutex& cache_mutex() {
    static std::mutex m;
    return m;
}

std::unordered_map<std::string, std::unique_ptr<knowledge_store::KnowledgeStore>>&
open_stores() {
    static std::unordered_map<std::string, std::unique_ptr<knowledge_store::KnowledgeStore>> stores;
    return stores;
}

knowledge_store::KnowledgeStore* open_cached(const std::string& db_path) {
    std::lock_guard<std::mutex> guard(cache_mutex());
    auto& stores = open_stores();
    auto it = stores.find(db_path);
    if (it != stores.end()) return it->second.get();
    auto store = std::make_unique<knowledge_store::KnowledgeStore>();
    if (!store->open(db_path)) return nullptr;
    knowledge_store::KnowledgeStore* raw = store.get();
    stores.emplace(db_path, std::move(store));
    return raw;
}

} // namespace

namespace repository {

static std::string format_timestamp(time_t t) {
    struct tm tm_buf;
    gmtime_r(&t, &tm_buf);
    std::ostringstream oss;
    oss << std::put_time(&tm_buf, "%Y-%m-%dT%H:%M:%SZ");
    return oss.str();
}

static std::string registry_path() {
    return data_dir() + "/registry.db";
}

std::string data_dir() {
    const char* override_dir = std::getenv("AI_TOOLS_DATA_DIR");
    if (override_dir && *override_dir) return std::string(override_dir);
#ifdef AI_TOOLS_DEFAULT_DATA_DIR
    // Compiled-in default chosen by the installer (CMake -DAI_TOOLS_DATA_DIR=...)
    return AI_TOOLS_DEFAULT_DATA_DIR;
#endif
    const char* home = std::getenv("HOME");
    return home ? std::string(home) + "/.ai-tools" : "/tmp/ai-tools";
}

std::string registry_db_path() {
    return data_dir() + "/registry.db";
}

std::string repo_identity(const std::string& root_path) {
    PERF_SCOPE("repository.repo_identity");
    std::string canonical = path_utils::normalize_path(std::filesystem::absolute(root_path));
    return content_hasher::compute_string_hash(canonical).substr(0, 16);
}

std::string get_db_path(const std::string& root_path) {
    return data_dir() + "/repos/" + repo_identity(root_path) + "/knowledge.db";
}

RepoInfo get_or_create_repository(const std::string& root_path) {
    PERF_SCOPE("repository.get_or_create_repository");
    RepoInfo info;
    std::string canonical = path_utils::normalize_path(std::filesystem::absolute(root_path));
    std::string identity = repo_identity(canonical);
    std::string db_path = get_db_path(canonical);

    // Ensure the per-repository database exists (opens + initializes schema)
    std::filesystem::create_directories(std::filesystem::path(db_path).parent_path());
    {
        knowledge_store::KnowledgeStore repo_store;
        if (!repo_store.open(db_path)) return info;
        // Mirror the identity into the per-repo store so engine components
        // (indexer, etc.) can resolve repo_id -> root_path locally.
        // DB-01: without this row the per-repo store cannot resolve repo_id ->
        // root_path, so every full scan against it fails later; if the write
        // failed, the repository is not usable — report that now instead of
        // registering it.
        if (repo_store.execute(
                "INSERT OR IGNORE INTO repositories (repo_id, root_path, name, created_at, updated_at) VALUES (?, ?, ?, ?, ?)",
                repo_identity(canonical), canonical, path_utils::get_basename(canonical),
                format_timestamp(time(nullptr)), format_timestamp(time(nullptr))) != SQLITE_OK) {
            std::cerr << "ai-tools: cannot initialize repository store (" << canonical
                      << "): " << repo_store.get_error() << "\n";
            return info;
        }
    }

    // Register in the global registry (cached connection: opening it per
    // call was a repeated sqlite3_open + PRAGMA bootstrap).
    knowledge_store::KnowledgeStore& registry = registry_store();
    if (!registry.is_open()) return info;

    std::string now = format_timestamp(time(nullptr));

    auto rows = registry.query(
        "SELECT repo_id, root_path, name, created_at, updated_at FROM repositories WHERE repo_id = ?", identity);
    if (!rows.empty()) {
        // A failed updated_at touch is cosmetic: the registration already
        // exists and lookup works. It is still reported (DB-01: no silent
        // write failures) without turning a working repository into an error.
        if (registry.execute("UPDATE repositories SET updated_at = ? WHERE repo_id = ?", now, identity) != SQLITE_OK) {
            std::cerr << "ai-tools: cannot refresh registry entry (" << identity
                      << "): " << registry.get_error() << "\n";
        }
        info.repo_id = rows[0][0];
        info.root_path = rows[0][1];
        info.name = rows[0][2];
        info.db_path = db_path;
        info.created_at = rows[0][3];
        info.updated_at = now;
        return info;
    }

    // DB-01: the registry row IS the repository's identity record. If the
    // insert fails, returning a populated RepoInfo would let the caller
    // (and the agent) believe the repository is registered when no lookup
    // could ever find it again. Check the write and fail honestly.
    if (registry.execute(
            "INSERT INTO repositories (repo_id, root_path, name, created_at, updated_at) VALUES (?, ?, ?, ?, ?)",
            identity, canonical, path_utils::get_basename(canonical), now, now) != SQLITE_OK) {
        std::cerr << "ai-tools: cannot register repository (" << canonical
                  << "): " << registry.get_error() << "\n";
        return info;
    }

    info.repo_id = identity;
    info.root_path = canonical;
    info.name = path_utils::get_basename(canonical);
    info.db_path = db_path;
    info.created_at = now;
    info.updated_at = now;
    return info;
}

RepoInfo lookup_repository(const std::string& repo_id) {
    PERF_SCOPE("repository.lookup_repository");
    RepoInfo info;
    knowledge_store::KnowledgeStore& registry = registry_store();
    if (!registry.is_open()) return info;

    auto rows = registry.query(
        "SELECT repo_id, root_path, name, created_at, updated_at FROM repositories WHERE repo_id = ?", repo_id);
    if (rows.empty()) return info;
    info.repo_id = rows[0][0];
    info.root_path = rows[0][1];
    info.name = rows[0][2];
    info.db_path = get_db_path(info.root_path);
    info.created_at = rows[0][3];
    info.updated_at = rows[0][4];
    return info;
}

bool open_repo_store(const std::string& root_path, knowledge_store::KnowledgeStore& store) {
    PERF_SCOPE("repository.open_repo_store");
    std::string db_path = get_db_path(root_path);
    std::filesystem::create_directories(std::filesystem::path(db_path).parent_path());
    return store.open(db_path);
}

bool repository_exists(const std::string& repo_id) {
    return !lookup_repository(repo_id).repo_id.empty();
}

// ---- connection reuse ----

// The cache is keyed on the CURRENT data directory, not a process-lifetime
// singleton: data_dir() reads AI_TOOLS_DATA_DIR, which tests re-point per
// scenario. A cache that ignored the data directory would answer lookups from
// a previous registry file (or a previous test's registry) after the
// environment moved. Keyed on the path, a data-directory change opens a fresh
// connection automatically; within one data directory it is opened once.
knowledge_store::KnowledgeStore& registry_store() {
    const std::string path = registry_path();
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    if (knowledge_store::KnowledgeStore* registry = open_cached(path)) return *registry;

    // A failed open leaves the fallback closed; callers check is_open() and
    // degrade exactly as a failed registry open used to. The fallback is
    // created under the cache mutex: parallel tool dispatch can reach this
    // path from several workers at once, and two threads racing on the
    // function-local static would each construct one (UB on the guard).
    std::lock_guard<std::mutex> guard(cache_mutex());
    static knowledge_store::KnowledgeStore unavailable_registry;
    return unavailable_registry;
}

knowledge_store::KnowledgeStore* cached_repo_store(const std::string& root_path) {
    PERF_SCOPE("repository.cached_repo_store");
    std::string db_path = get_db_path(root_path);
    std::filesystem::create_directories(std::filesystem::path(db_path).parent_path());
    return open_cached(db_path);
}

knowledge_store::KnowledgeStore* cached_repo_store_by_id(const std::string& repo_id) {
    RepoInfo info = lookup_repository(repo_id);
    if (info.repo_id.empty()) return nullptr;
    return cached_repo_store(info.root_path);
}

}
