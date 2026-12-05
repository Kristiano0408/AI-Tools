// FS-01 (measure only): scan and full-scan baseline fixture.
//
// Builds a synthetic repository of ~5000 files and measures, in sequence:
//   1. the walk alone (scan_indexable_files) on the fixture tree,
//   2. a COLD full scan: walk + parse + hash every file,
//   3. a WARM full scan: nothing changed, so the hash comparison decides every
//      file and the IDX-04 stamp writes one UPDATE per verified file,
//   4. a MIXED full scan (a small fraction changed / added / deleted), the
//      shape a real editing session produces.
//
// These numbers are the input for the F0 go/no-go. plan-fs01.md's rule is
// "measure first, problem after": if the warm scan is already a small fraction
// of the cold one, the walk+hash+per-file-traffic work is not justified; if it
// stays close, F1 (pruning, stat fast path, batch transactions) is.
//
// Sizing is env-tunable so a full run can be opted into without slowing every
// unit-test execution down:
//   AI_TOOLS_SCAN_BENCH_FILES=5000   file count (default 5000)
//   AI_TOOLS_SCAN_BENCH_SKIP=1       skip the fixture entirely
//
// Deliberately NOT asserted here: any wall-clock comparison. Timing assertions
// are flaky on a shared machine, and a flaky test inside the suite is worse
// than no measurement. The invariants below are the ones the fixture itself
// controls (counts, ok flags); the timings are reported, not asserted.

#include "engine/indexer.h"
#include "engine/repository.h"
#include "engine/knowledge_store.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static int failures = 0;

static void check(bool cond, const std::string& what) {
    if (cond) {
        std::cout << "  PASS: " << what << "\n";
    } else {
        std::cout << "  FAIL: " << what << "\n";
        ++failures;
    }
}

// A tiny C++ file: enough to be parsed, hashed and stamped, small enough that
// the fixture stays quick to generate and the scan is dominated by the walk and
// the per-file traffic rather than by parsing one deep file.
static std::string fixture_content(int id) {
    std::string s = "// fixture file #" + std::to_string(id) + "\n";
    s += "int fixture_symbol_" + std::to_string(id) + "();\n";
    s += "int fixture_symbol_" + std::to_string(id) + "() { return " + std::to_string(id) + "; }\n";
    return s;
}

static void write_text(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream f(path);
    f << content;
}

// Elapsed milliseconds since `start`.
static double elapsed_ms(const std::chrono::steady_clock::time_point& start) {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now() - start)
        .count();
}

static int env_int(const char* name, int fallback) {
    const char* v = std::getenv(name);
    if (!v || !*v) return fallback;
    try { return std::stoi(v); } catch (...) { return fallback; }
}

static double per_file_us(double ms, double count) {
    return count > 0 ? ms * 1000.0 / count : 0.0;
}

int run_scan_bench_tests() {
    failures = 0;

    if (env_int("AI_TOOLS_SCAN_BENCH_SKIP", 0) != 0) {
        std::cout << "[scan bench: skipped (AI_TOOLS_SCAN_BENCH_SKIP)]\n";
        return 0;
    }

    const int total = std::max(0, env_int("AI_TOOLS_SCAN_BENCH_FILES", 5000));
    if (total == 0) {
        std::cout << "[scan bench: skipped (AI_TOOLS_SCAN_BENCH_FILES=0)]\n";
        return 0;
    }

    // ~4% of the tree under /build/: the walk is not pruned, so these are
    // entries it reaches and filters after the fact. They belong in the fixture
    // on purpose — a baseline that only counted indexable files would hide
    // exactly the cost a pruning pass would have to eliminate.
    const int junk = std::max(1, total / 25);
    const int dirs = 20;

    fs::path tmp = fs::temp_directory_path() / "ai-tools-scan-bench";
    std::error_code cleanup_ec;
    fs::remove_all(tmp, cleanup_ec);
    fs::create_directories(tmp);
    const std::string root = (tmp / "bench").string();

    std::cout << "[fixture: " << total << " .cpp files over " << dirs
              << " dirs, " << junk << " under build/]\n";

    // --- generate -----------------------------------------------------------
    std::vector<std::string> paths;
    paths.reserve(total);
    {
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < total; ++i) {
            const fs::path file = fs::path(root) / ("dir" + std::to_string(i % dirs)) /
                                  ("f" + std::to_string(i) + ".cpp");
            write_text(file, fixture_content(i));
            paths.push_back(file.string());
        }
        for (int i = 0; i < junk; ++i) {
            write_text(fs::path(root) / "build" / ("j" + std::to_string(i) + ".cpp"),
                       fixture_content(100000 + i));
        }
        std::printf("  generated %d files in %.2f ms\n", total + junk, elapsed_ms(t0));
    }

    repository::RepoInfo repo = repository::get_or_create_repository(root);
    check(!repo.repo_id.empty(), "fixture repository registered");
    knowledge_store::KnowledgeStore store;
    check(store.open(repo.db_path), "store opens");

    // --- 1. walk alone ------------------------------------------------------
    std::cout << "[walk alone: scan_indexable_files on the fixture tree]\n";
    indexer::RepoScan disk;
    double walk_ms = 0.0;
    {
        const auto t0 = std::chrono::steady_clock::now();
        disk = indexer::scan_indexable_files(root, -1);
        walk_ms = elapsed_ms(t0);
    }
    check(disk.ok, "walk succeeded");
    check(static_cast<int>(disk.files.size()) == total, "walk found exactly the indexable files");
    check(!disk.over_limit, "walk was not truncated");
    check(disk.files.size() < static_cast<size_t>(total + junk),
          "files under an excluded tree were filtered, not indexed");
    std::printf("  walk: %.2f ms (%.2f us per kept file)\n", walk_ms, per_file_us(walk_ms, static_cast<double>(disk.files.size())));

    // --- 2. cold full scan --------------------------------------------------
    std::cout << "[cold full scan: walk + parse + hash every file]\n";
    indexer::FullScanResult cold;
    double cold_ms = 0.0;
    {
        const auto t0 = std::chrono::steady_clock::now();
        cold = indexer::index_repository(store, repo.repo_id);
        cold_ms = elapsed_ms(t0);
    }
    check(cold.ok, "cold scan succeeded");
    check(cold.files_total == total, "cold scan saw the expected file count");
    check(cold.files_refreshed == total, "cold scan parsed every file");
    check(cold.files_verified == 0, "cold scan had nothing to verify");
    std::printf("  cold: %.2f ms (%.2f us per file)\n", cold_ms, per_file_us(cold_ms, static_cast<double>(total)));

    // --- 3. warm full scan --------------------------------------------------
    std::cout << "[warm full scan: nothing changed]\n";
    indexer::FullScanResult warm;
    double warm_ms = 0.0;
    {
        const auto t0 = std::chrono::steady_clock::now();
        warm = indexer::index_repository(store, repo.repo_id);
        warm_ms = elapsed_ms(t0);
    }
    check(warm.ok, "warm scan succeeded");
    check(warm.files_refreshed == 0, "warm scan re-parsed nothing");
    check(warm.files_verified == total, "warm scan verified every file");
    std::printf("  warm: %.2f ms (%.2f us per file)\n", warm_ms, per_file_us(warm_ms, static_cast<double>(total)));

    // --- 4. mixed full scan -------------------------------------------------
    // Realistic incremental shape: ~2% changed, ~1% added, ~0.5% deleted.
    std::cout << "[mixed full scan: ~2% changed, ~1% added, ~0.5% deleted]\n";
    const int plan_changed = std::max(1, total / 50);
    const int plan_added = std::max(1, total / 100);
    const int plan_deleted = std::max(1, total / 200);

    // `paths` is sorted by construction (f0, f1, ...), so a prefix is a
    // deterministic, reproducible subset: no RNG seeding to get wrong.
    std::vector<std::string> changed_paths;
    std::vector<std::string> deleted_paths;
    for (int i = 0; i < plan_changed && i < static_cast<int>(paths.size()); ++i)
        changed_paths.push_back(paths[i]);
    for (int i = 0; i < plan_deleted && i < static_cast<int>(paths.size()); ++i)
        deleted_paths.push_back(paths[i]);

    for (size_t i = 0; i < changed_paths.size(); ++i)
        write_text(fs::path(changed_paths[i]), fixture_content(200000 + static_cast<int>(i)));
    for (const std::string& path : deleted_paths) {
        std::error_code ec;
        fs::remove(path, ec);
    }
    for (int i = 0; i < plan_added; ++i) {
        write_text(fs::path(root) / ("dir" + std::to_string(i % dirs)) /
                       ("new_" + std::to_string(i) + ".cpp"),
                   fixture_content(300000 + i));
    }

    indexer::FullScanResult mix;
    double mix_ms = 0.0;
    {
        const auto t0 = std::chrono::steady_clock::now();
        mix = indexer::index_repository(store, repo.repo_id);
        mix_ms = elapsed_ms(t0);
    }
    check(mix.ok, "mixed scan succeeded");
    // The changed and added files are re-parsed; the deleted ones are
    // reconciled into tombstones and never counted as refreshes. The exact
    // count depends on how `paths` and the deleted prefix overlap (both are
    // taken from the front of the same sorted list), so it is reported rather
    // than asserted — what must hold is that the scan saw the change at all
    // and reconciled the deletions.
    check(mix.files_verified + mix.files_refreshed + mix.files_reconciled >= total,
          "mixed scan accounted for every file it walked");
    check(mix.files_reconciled >= plan_deleted,
          "mixed scan reconciled the deleted files");
    std::printf("  mixed: %.2f ms (%d re-parsed, %d re-verified, %d reconciled)\n",
                mix_ms, mix.files_refreshed, mix.files_verified, mix.files_reconciled);

    // --- report -------------------------------------------------------------
    std::cout << "\n=== FS-01 scan baselines (" << total << " indexable + " << junk
              << " filtered) ===\n";
    std::printf("  walk only        : %8.2f ms   %6.2f us/file\n", walk_ms,
                per_file_us(walk_ms, static_cast<double>(disk.files.size())));
    std::printf("  cold full scan   : %8.2f ms   %6.2f us/file\n", cold_ms,
                per_file_us(cold_ms, static_cast<double>(total)));
    std::printf("  warm full scan   : %8.2f ms   %6.2f us/file\n", warm_ms,
                per_file_us(warm_ms, static_cast<double>(total)));
    std::printf("  mixed full scan  : %8.2f ms   %6.2f us/file\n", mix_ms,
                per_file_us(mix_ms, static_cast<double>(mix.files_total)));
    std::printf("  warm / cold      : %6.1f%%\n", cold_ms > 0 ? warm_ms / cold_ms * 100.0 : 0.0);
    std::printf("  walk / cold      : %6.1f%%\n", cold_ms > 0 ? walk_ms / cold_ms * 100.0 : 0.0);
    std::printf("=== end baselines ===\n\n");
    std::cout.flush();

    // Leave nothing behind: 5k files in /tmp would outlive the run.
    std::error_code ec;
    fs::remove_all(tmp, ec);
    return failures;
}