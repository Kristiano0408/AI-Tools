#include "engine/indexer.h"
#include "engine/knowledge_store.h"
#include "engine/repository.h"
#include "engine/symbol_index.h"
#include "engine/text_search.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

int run_text_search_tests() {
    int failures = 0;
    auto check = [&](bool condition, const std::string& message) {
        std::cout << (condition ? "  PASS: " : "  FAIL: ") << message << "\n";
        if (!condition) ++failures;
    };

    const fs::path temp = fs::temp_directory_path() / "ai-tools-text-search-tests";
    std::error_code ec;
    fs::remove_all(temp, ec);
    fs::create_directories(temp);
    const fs::path data = temp / "data";
    setenv("AI_TOOLS_DATA_DIR", data.c_str(), 1);

    const fs::path root = temp / "repo";
    fs::create_directories(root);
    const fs::path source = root / "needle_source.cpp";
    {
        std::ofstream file(source);
        file << "int distinctiveNeedleFunction() { return 7; }\n";
    }

    repository::RepoInfo repo = repository::get_or_create_repository(root.string());
    knowledge_store::KnowledgeStore store;
    check(!repo.repo_id.empty() && store.open(repo.db_path), "text-search fixture store opens");
    if (!repo.repo_id.empty() && store.is_open()) {
        const auto scan = indexer::index_repository(store, repo.repo_id);
        check(scan.ok, "text-search fixture indexes");
        check(text_search::literal_trigram_query("needle") == "\"needle\"",
              "trigram query is quoted as a literal phrase");

        const auto symbols = symbol_index::query_symbol_details(
            store, repo.repo_id, "NeedleFunction");
        if (store.supports_fts_trigram()) {
            const auto raw_fts = store.query(
                "SELECT name FROM symbols_fts WHERE symbols_fts MATCH ?",
                text_search::literal_trigram_query("NeedleFunction"));
            check(!raw_fts.empty(), "symbol trigram index contains the parsed symbol");
            const auto joined_fts = store.query(
                "SELECT s.name FROM symbols_fts JOIN symbols s ON s.symbol_id = symbols_fts.rowid "
                "JOIN files f ON f.file_id = s.file_id WHERE symbols_fts MATCH ? "
                "AND f.repo_id = ? AND f.is_deleted = 0",
                text_search::literal_trigram_query("NeedleFunction"), repo.repo_id);
            check(!joined_fts.empty() && !store.last_query_failed(),
                  "FTS candidate joins to a live symbol in its repository");
        }
        check(!symbols.empty(), "substring symbol search returns indexed matches");
        const auto paths = store.supports_fts_trigram()
            ? store.query("SELECT f.path FROM files_fts JOIN files f ON f.file_id = files_fts.rowid "
                          "WHERE files_fts MATCH ? AND f.is_deleted = 0",
                          text_search::literal_trigram_query("needle"))
            : store.query("SELECT path FROM files WHERE path LIKE ? AND is_deleted = 0", "%needle%");
        check(!paths.empty(), "substring path search candidate exists");

        const auto file_id = store.query("SELECT file_id FROM files WHERE repo_id = ? AND path = ?",
                                         repo.repo_id, source.string());
        if (!file_id.empty()) {
            const int update_rc = store.execute("UPDATE files SET is_deleted = 1 WHERE file_id = ?",
                                                file_id[0][0]);
            check(knowledge_store::KnowledgeStore::statement_ok(update_rc),
                  "fixture tombstone write succeeds");
            const auto after_tombstone = symbol_index::query_symbol_details(
                store, repo.repo_id, "NeedleFunction");
            check(after_tombstone.empty(), "tombstoned files are excluded from FTS candidates");
        } else {
            check(false, "fixture file row is present");
        }
    }

    // Exercise the runtime fallback without needing a second SQLite build:
    // fault-inject only the exact tokenizer probe before opening this store.
    const fs::path fallback_root = temp / "fallback-repo";
    fs::create_directories(fallback_root);
    const fs::path fallback_source = fallback_root / "fallback.cpp";
    {
        std::ofstream file(fallback_source);
        file << "int distinctiveNeedleFunction() { return 9; }\n";
    }
    knowledge_store::KnowledgeStore fallback_store;
    fallback_store.set_sql_fault("CREATE VIRTUAL TABLE temp._ai_tools_fts_probe",
                                 SQLITE_ERROR);
    const fs::path fallback_db = data / "fallback.db";
    check(fallback_store.open(fallback_db.string()), "LIKE-fallback store opens when tokenizer probe fails");
    check(!fallback_store.supports_fts_trigram(), "failed trigram probe disables FTS for that connection");
    const std::string fallback_repo_id = "fallback-repo";
    const int repo_rc = fallback_store.execute(
        "INSERT INTO repositories (repo_id, root_path, name, created_at, updated_at) VALUES (?, ?, ?, ?, ?)",
        fallback_repo_id, fallback_root.string(), "fallback-repo", "now", "now");
    check(knowledge_store::KnowledgeStore::statement_ok(repo_rc), "fallback repository metadata is written");
    const auto fallback_scan = indexer::index_repository(fallback_store, fallback_repo_id);
    check(fallback_scan.ok, "LIKE-fallback repository indexes");
    const auto fallback_symbols = symbol_index::query_symbol_details(
        fallback_store, fallback_repo_id, "NeedleFunction");
    check(!fallback_symbols.empty(), "substring symbol search uses LIKE when FTS is unavailable");

    fs::remove_all(temp, ec);
    return failures;
}
