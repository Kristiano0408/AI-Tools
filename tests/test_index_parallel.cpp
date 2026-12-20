#include "engine/indexer.h"
#include "engine/knowledge_store.h"
#include "engine/repository.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

void write_file(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream file(path);
    file << content;
}

std::vector<std::vector<std::string>> normalized_rows(
    knowledge_store::KnowledgeStore& store, const std::string& sql,
    const std::string& repo_id, const std::string& root) {
    auto rows = store.query(sql, repo_id);
    for (auto& row : rows) {
        for (auto& cell : row) {
            size_t pos = 0;
            while ((pos = cell.find(root, pos)) != std::string::npos) {
                cell.replace(pos, root.size(), "ROOT");
                pos += 4;
            }
        }
    }
    return rows;
}

} // namespace

int run_index_parallel_tests() {
    int failures = 0;
    auto check = [&](bool condition, const std::string& message) {
        std::cout << (condition ? "  PASS: " : "  FAIL: ") << message << "\n";
        if (!condition) ++failures;
    };

    const fs::path temp = fs::temp_directory_path() / "ai-tools-index-parallel-tests";
    std::error_code ec;
    fs::remove_all(temp, ec);
    const fs::path data = temp / "data";
    setenv("AI_TOOLS_DATA_DIR", data.c_str(), 1);

    const fs::path serial_root = temp / "serial";
    const fs::path parallel_root = temp / "parallel";
    for (const fs::path& root : {serial_root, parallel_root}) {
        write_file(root / "leaf.h", "inline int leaf_value() { return 7; }\n");
        write_file(root / "middle.h",
                   "#include \"leaf.h\"\ninline int middle_value() { return leaf_value(); }\n");
        write_file(root / "main.cpp",
                   "#include \"middle.h\"\nint main() { return middle_value(); }\n");
        write_file(root / "notes.txt", "not indexable\n");
        write_file(root / "blob.bin", std::string("\0\1\2", 3));
    }

    repository::RepoInfo serial_repo = repository::get_or_create_repository(serial_root.string());
    repository::RepoInfo parallel_repo = repository::get_or_create_repository(parallel_root.string());
    knowledge_store::KnowledgeStore serial_store;
    knowledge_store::KnowledgeStore parallel_store;
    const bool stores_open = !serial_repo.repo_id.empty() && !parallel_repo.repo_id.empty() &&
                             serial_store.open(serial_repo.db_path) &&
                             parallel_store.open(parallel_repo.db_path);
    check(stores_open, "serial and parallel fixture stores open");

    if (stores_open) {
        setenv("AI_TOOLS_INDEX_WORKERS", "1", 1);
        const auto serial_scan = indexer::index_repository(serial_store, serial_repo.repo_id);
        setenv("AI_TOOLS_INDEX_WORKERS", "4", 1);
        const auto parallel_scan = indexer::index_repository(parallel_store, parallel_repo.repo_id);
        check(serial_scan.ok && parallel_scan.ok, "both worker configurations complete the scan");
        check(serial_scan.files_total == 3 && parallel_scan.files_total == 3,
              "unsupported and binary fixture files remain outside the index");
        check(serial_scan.dependents_invalidated == parallel_scan.dependents_invalidated,
              "dependency invalidation counts are identical");

        const auto serial_files = normalized_rows(
            serial_store,
            "SELECT path, content_hash, language, file_type, size_bytes, line_count, is_binary, is_deleted, stale "
            "FROM files WHERE repo_id = ? ORDER BY path",
            serial_repo.repo_id, serial_root.string());
        const auto parallel_files = normalized_rows(
            parallel_store,
            "SELECT path, content_hash, language, file_type, size_bytes, line_count, is_binary, is_deleted, stale "
            "FROM files WHERE repo_id = ? ORDER BY path",
            parallel_repo.repo_id, parallel_root.string());
        check(serial_files == parallel_files, "files rows match between serial and parallel scans");

        const auto serial_symbols = normalized_rows(
            serial_store,
            "SELECT f.path, s.name, s.symbol_type, s.qualified_name, s.start_line, s.end_line, s.body_hash "
            "FROM symbols s JOIN files f ON f.file_id = s.file_id WHERE f.repo_id = ? "
            "ORDER BY f.path, s.start_line, s.name",
            serial_repo.repo_id, serial_root.string());
        const auto parallel_symbols = normalized_rows(
            parallel_store,
            "SELECT f.path, s.name, s.symbol_type, s.qualified_name, s.start_line, s.end_line, s.body_hash "
            "FROM symbols s JOIN files f ON f.file_id = s.file_id WHERE f.repo_id = ? "
            "ORDER BY f.path, s.start_line, s.name",
            parallel_repo.repo_id, parallel_root.string());
        check(serial_symbols == parallel_symbols, "symbols rows match between serial and parallel scans");

        const auto serial_deps = normalized_rows(
            serial_store,
            "SELECT source_path, target_path, source_symbol, target_symbol, dep_type, dep_direction, "
            "target_qualified_symbol, receiver_symbol, call_line, arg_count, receiver_kind "
            "FROM dependencies WHERE repo_id = ? "
            "ORDER BY source_path, target_path, dep_type, source_symbol, target_symbol",
            serial_repo.repo_id, serial_root.string());
        const auto parallel_deps = normalized_rows(
            parallel_store,
            "SELECT source_path, target_path, source_symbol, target_symbol, dep_type, dep_direction, "
            "target_qualified_symbol, receiver_symbol, call_line, arg_count, receiver_kind "
            "FROM dependencies WHERE repo_id = ? "
            "ORDER BY source_path, target_path, dep_type, source_symbol, target_symbol",
            parallel_repo.repo_id, parallel_root.string());
        check(serial_deps == parallel_deps, "dependency rows match between serial and parallel scans");

        const auto serial_state = serial_store.query(
            "SELECT status, files_indexed, files_total, full_index_covered FROM indexing_state WHERE repo_id = ?",
            serial_repo.repo_id);
        const auto parallel_state = parallel_store.query(
            "SELECT status, files_indexed, files_total, full_index_covered FROM indexing_state WHERE repo_id = ?",
            parallel_repo.repo_id);
        check(serial_state == parallel_state, "coverage state matches between serial and parallel scans");

        const fs::path venv_root = parallel_root / ".venv" / "lib" / "site-packages";
        fs::create_directories(venv_root);
        const std::string dependent_path = (parallel_root / "main.cpp").string();
        knowledge_store::KnowledgeStore::Transaction seed_tx(parallel_store, "seed_excluded_files");
        bool seeded = !seed_tx.begin_failed();
        for (int i = 0; seeded && i < 401; ++i) {
            const std::string path = (venv_root / ("package_" + std::to_string(i) + ".py")).string();
            write_file(path, "def package_value(): return 1\n");
            seed_tx.exec(
                "INSERT INTO files (repo_id, path, content_hash, language, file_type) "
                "VALUES (?, ?, 'legacy-hash', 'python', 'source')",
                parallel_repo.repo_id, path);
            seed_tx.exec(
                "INSERT INTO dependencies (repo_id, source_path, target_path, dep_type, dep_direction) "
                "VALUES (?, ?, ?, 'import', 'out')",
                parallel_repo.repo_id, dependent_path, path);
        }
        if (seeded) seeded = seed_tx.commit();
        check(seeded, "legacy excluded-file records and dependent edges are seeded");

        if (seeded) {
            const auto reconciliation = indexer::index_repository(parallel_store, parallel_repo.repo_id);
            check(reconciliation.ok && reconciliation.files_reconciled == 401,
                  "excluded venv files are reconciled across multiple SQL batches");
            check(reconciliation.dependents_invalidated == 1,
                  "a dependent of multiple deleted files is invalidated once");
            const auto tombstones = parallel_store.query(
                "SELECT COUNT(*) FROM files WHERE repo_id = ? AND path LIKE ? AND is_deleted = 1",
                parallel_repo.repo_id, (venv_root / "%").string());
            check(!tombstones.empty() && tombstones[0][0] == "401",
                  "all excluded venv records become tombstones");
            const auto remaining_edges = parallel_store.query(
                "SELECT COUNT(*) FROM dependencies WHERE repo_id = ? AND target_path LIKE ?",
                parallel_repo.repo_id, (venv_root / "%").string());
            check(!remaining_edges.empty() && remaining_edges[0][0] == "0",
                  "edges to excluded venv files are removed");
        }
    }

    unsetenv("AI_TOOLS_INDEX_WORKERS");
    fs::remove_all(temp, ec);
    return failures;
}
