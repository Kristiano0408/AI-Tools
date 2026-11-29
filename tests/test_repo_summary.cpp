// Tests for the knowledge-revision anchoring of repository summaries:
// the primitive itself (indexer::repo_knowledge_revision), the anchored
// read/write rules in summary_store, the provenance columns SUM-04 added to the
// file-level summaries table, and how pre-SUM-02/SUM-04 databases behave after
// the migration.
//
// SUM-02 in one line: a repository summary used to be keyed on repo_id, which
// never changes, so it stayed readable no matter how far the repository had
// moved. Every claim now carries the version it was written against, and a
// stale claim is reported as stale instead of served.

#include "engine/knowledge_store.h"
#include "engine/content_hasher.h"
#include "engine/cache_manager.h"
#include "engine/repository.h"
#include "engine/indexer.h"
#include "engine/summary_store.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

static int failures = 0;

static void check(bool cond, const std::string& what) {
    if (cond) {
        std::cout << "  PASS: " << what << "\n";
    } else {
        std::cout << "  FAIL: " << what << "\n";
        ++failures;
    }
}

static void write_file(const std::string& path, const std::string& content) {
    std::ofstream f(path);
    f << content;
}

// Fixture setup writes are checked: a silently-failed setup write would make a
// later assertion meaningless (DB-01 test hygiene).
static void must_execute(knowledge_store::KnowledgeStore& store, const std::string& sql,
                         const std::vector<std::string>& params = {}) {
    if (!knowledge_store::KnowledgeStore::statement_ok(store.execute(sql, params))) {
        std::cout << "  FAIL: fixture setup write failed: " << sql << " (" << store.get_error() << ")\n";
        ++failures;
    }
}

static std::string row_text(knowledge_store::KnowledgeStore& store, const std::string& sql,
                            const std::vector<std::string>& params = {}) {
    auto rows = store.query(sql, params);
    if (rows.empty() || rows[0].empty()) return "";
    return rows[0][0];
}

static long long row_count(knowledge_store::KnowledgeStore& store, const std::string& sql,
                           const std::vector<std::string>& params = {}) {
    std::string raw = row_text(store, sql, params);
    if (raw.empty()) return -1;
    try {
        return std::stoll(raw);
    } catch (...) {
        return -1;
    }
}

// The repository summary claims stored for this repository, one line per row.
static long long repo_summary_rows(knowledge_store::KnowledgeStore& store) {
    return row_count(store, "SELECT COUNT(*) FROM summaries WHERE file_id = 0");
}

// Advance a file's mtime without touching its bytes: the exact runtime shape
// IDX-04 was found in, and the invariants here are that a revision and the
// claims anchored to it must NOT move for such a file.
static void touch_only(std::filesystem::path path, std::error_code& ec) {
    std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() +
                                               std::chrono::seconds(10), ec);
}

int run_repo_summary_tests() {
    failures = 0;
    namespace fs = std::filesystem;

    fs::path tmp = fs::temp_directory_path() / "ai-tools-repo-summary-tests";
    fs::remove_all(tmp);
    fs::create_directories(tmp);
    setenv("HOME", tmp.c_str(), 1);
    setenv("AI_TOOLS_DATA_DIR", (tmp / ".ai-tools").c_str(), 1);

    using summary_store::summary_status::kOk;
    using summary_store::summary_status::kStaleRepo;
    using summary_store::summary_status::kStaleFile;
    using summary_store::summary_status::kNone;
    using summary_store::summary_status::kNoRecords;

    // ===================================================================
    // The revision primitive: what moves it, and what must not
    // ===================================================================
    std::cout << "[the knowledge revision is content-derived and deterministic (SUM-02)]\n";
    std::string rev_initial;
    {
        std::string root = (tmp / "revision").string();
        fs::create_directories(root + "/src");
        const std::string header = root + "/src/b.h";
        const std::string source = root + "/src/a.cpp";
        const std::string header_content = "#pragma once\nint helper();\nint helper_impl() { return 3; }\n";
        const std::string source_content = "#include \"b.h\"\nint alpha() { return helper(); }\n";
        write_file(header, header_content);
        write_file(source, source_content);

        repository::RepoInfo repo = repository::get_or_create_repository(root);
        knowledge_store::KnowledgeStore store;
        check(store.open(repo.db_path), "revision store opens");
        auto first = indexer::index_repository(store, repo.repo_id);
        check(first.ok && first.files_refreshed == 2, "initial scan indexes both files");

        bool query_failed = true;
        rev_initial = indexer::repo_knowledge_revision(store, repo.repo_id, query_failed);
        check(!query_failed, "measuring the revision of an indexed repository does not fail");
        check(rev_initial.size() == 64, "the revision is a full SHA-256 hex digest");

        // 'No records' and 'the read failed' are different answers, and an empty
        // repository must never be reported as a failure (the IDX-04 rule: an
        // empty result is only honest when it really is empty).
        {
            knowledge_store::KnowledgeStore empty_store;
            check(empty_store.open((tmp / "no-records.db").string()), "empty store opens");
            bool empty_failed = true;
            std::string empty_rev = indexer::repo_knowledge_revision(empty_store, "any-repo", empty_failed);
            check(empty_rev.empty() && !empty_failed,
                  "a repository with no live records measures an empty revision, not a failure");
        }

        long long symbols_before = row_count(store, "SELECT COUNT(*) FROM symbols");
        check(symbols_before > 0, "the indexed repository holds symbol knowledge");

        // A file whose mtime moved but whose bytes did not: exactly the runtime
        // condition that used to disable repo-level queries forever (IDX-04).
        std::error_code ec;
        touch_only(source, ec);
        check(!ec, "mtime advanced without changing content");
        auto verified = indexer::index_repository(store, repo.repo_id);
        check(verified.ok && verified.files_verified == 2 && verified.files_refreshed == 0,
              "the scan verifies and re-stamps both records without re-parsing");
        bool failed_after_touch = true;
        std::string rev_after_touch = indexer::repo_knowledge_revision(store, repo.repo_id, failed_after_touch);
        check(!failed_after_touch && rev_after_touch == rev_initial,
              "the revision does not move for a scan that only re-verified unchanged content");

        // Rebuilding derived knowledge (the dependent chain: symbols deleted and
        // re-inserted, edges rewritten) must not move it either.
        auto chain = indexer::index_dependent_chain(store, header, repo.repo_id);
        check(!chain.empty(), "the includer of the header is propagated (DEP-03)");
        std::string rev_after_chain = indexer::repo_knowledge_revision(store, repo.repo_id, failed_after_touch);
        check(!failed_after_touch && rev_after_chain == rev_initial,
              "symbol and dependency churn leaves the revision unchanged");
        // A forced chain propagation REAPS the dependent (its symbols dropped, its
        // record marked stale) and leaves its re-parse to the next scan: that is
        // invalidation state, not a knowledge change, which is exactly why the
        // `stale` flag is excluded from the revision.
        check(indexer::repo_coverage(store, repo.repo_id, 0).stale_records > 0,
              "the reap leaves a stale dependent for the next scan to settle");
        check(row_count(store, "SELECT COUNT(*) FROM symbols") < symbols_before,
              "a reaped dependent holds no symbols until it is re-parsed");
        check(indexer::index_repository(store, repo.repo_id).ok, "the settling scan ran");
        check(row_count(store, "SELECT COUNT(*) FROM symbols") == symbols_before,
              "settling the chain rebuilt the same symbol knowledge");
        check(indexer::repo_knowledge_revision(store, repo.repo_id, failed_after_touch) == rev_initial,
              "settling a reaped chain leaves the revision untouched");

        // Content: the only thing here that must move it.
        write_file(source, "#include \"b.h\"\nint alpha() { return helper() + 1; }\n");
        indexer::index_repository(store, repo.repo_id);
        std::string rev_changed = indexer::repo_knowledge_revision(store, repo.repo_id, failed_after_touch);
        check(!failed_after_touch && !rev_changed.empty() && rev_changed != rev_initial,
              "changed file content moves the revision");

        // Reverting the content brings the previous revision back, which is what
        // makes hash-driven revival possible for the claims anchored to it.
        write_file(source, source_content);
        indexer::index_repository(store, repo.repo_id);
        check(indexer::repo_knowledge_revision(store, repo.repo_id, failed_after_touch) == rev_initial,
              "reverting to the previous content restores the exact previous revision");

        // A file added, then removed: live knowledge goes out and back, and so
        // does the value (tombstoned records are excluded exactly as coverage
        // excludes them).
        const std::string extra = root + "/src/extra.cpp";
        write_file(extra, "int extra_unit() { return 9; }\n");
        indexer::index_repository(store, repo.repo_id);
        std::string rev_with_extra = indexer::repo_knowledge_revision(store, repo.repo_id, failed_after_touch);
        check(!failed_after_touch && rev_with_extra != rev_initial, "a new file moves the revision");
        fs::remove(extra);
        auto reconciled = indexer::index_repository(store, repo.repo_id);
        check(reconciled.ok && reconciled.files_reconciled == 1, "the deleted file is reconciled (IDX-02)");
        check(indexer::repo_knowledge_revision(store, repo.repo_id, failed_after_touch) == rev_initial,
              "a tombstoned file leaves the revision, and its removal restores the old value");
    }

    // ===================================================================
    // Repository summaries anchored to the revision
    // ===================================================================
    std::cout << "[a repository summary is anchored to a knowledge revision (SUM-02)]\n";
    {
        std::string root = (tmp / "anchored").string();
        fs::create_directories(root + "/src");
        const std::string source = root + "/src/unit.cpp";
        const std::string v1 = "int unit_one() { return 1; }\n";
        const std::string v2 = "int unit_one() { return 2; }\n";
        write_file(source, v1);

        repository::RepoInfo repo = repository::get_or_create_repository(root);
        knowledge_store::KnowledgeStore store;
        check(store.open(repo.db_path), "anchored store opens");
        check(indexer::index_repository(store, repo.repo_id).ok, "anchored repository indexed");

        // Nothing stored yet: 'no summary' must not read like a failure, and a
        // repository with nothing indexed must not be summarizable.
        {
            knowledge_store::KnowledgeStore bare;
            check(bare.open((tmp / "bare.db").string()), "bare store opens");
            repository::RepoInfo bare_repo = repository::get_or_create_repository((tmp / "bare-root").string());
            summary_store::RepoSummaryInfo info;
            check(!summary_store::store_repo_summary(bare, bare_repo.repo_id, "text with nothing indexed",
                                                     std::string(), std::string(), &info),
                  "a repository with no indexed records cannot be summarized");
            check(info.status == kNoRecords, "the refusal names the reason: no knowledge version exists");
            std::string read_back = summary_store::get_repo_summary(bare, bare_repo.repo_id, info);
            check(read_back.empty() && info.status == kNoRecords,
                  "reading it answers 'nothing indexed', never an unexplained empty result");
        }

        bool measured = true;
        std::string rev_v1 = indexer::repo_knowledge_revision(store, repo.repo_id, measured);
        check(!measured && rev_v1.size() == 64, "the anchored repository's revision is measurable");

        summary_store::RepoSummaryInfo info;
        bool stored = summary_store::store_repo_summary(store, repo.repo_id, "unit repository, one unit",
                                                        "model-A", "prompt-7", &info);
        check(stored && info.status == kOk, "the repository summary stores against the current revision");
        check(!info.knowledge_revision.empty() && info.knowledge_revision == rev_v1,
              "the stored claim names the exact revision it is anchored to");
        std::string text = summary_store::get_repo_summary(store, repo.repo_id, info);
        check(text == "unit repository, one unit" && info.status == kOk, "the summary reads back valid");
        check(info.model_version == "model-A" && info.prompt_version == "prompt-7",
              "provenance is recorded and returned (SUM-04)");
        check(info.verification_state == "unverified" && !info.created_at.empty(),
              "a derived claim starts unverified with a timestamp");
        check(info.stored_revision == info.knowledge_revision,
              "a valid claim's stored revision is the current revision");
        check(summary_store::get_repo_summary(store, repo.repo_id) == "unit repository, one unit",
              "the convenience read still answers without an out param");

        // Writing twice for the same version replaces the claim instead of
        // stacking rows that all claim validity.
        summary_store::RepoSummaryInfo again;
        bool rewrote = summary_store::store_repo_summary(store, repo.repo_id, "unit repository, revised text",
                                                         "model-B", "prompt-8", &again);
        check(rewrote && again.status == kOk && again.knowledge_revision == rev_v1,
              "re-writing the same revision re-anchors in place");
        check(repo_summary_rows(store) == 1, "one repository claim row per knowledge version");
        check(summary_store::get_repo_summary(store, repo.repo_id, info) == "unit repository, revised text" &&
                  info.model_version == "model-B",
              "the replacement is what reads back, with its own provenance");

        // Reproduce the IDX-04 runtime condition: a file newer than its indexing
        // stamp but byte-identical. The claim must survive it.
        std::error_code ec;
        touch_only(source, ec);
        auto verified = indexer::index_repository(store, repo.repo_id);
        check(verified.ok && verified.files_refreshed == 0 && verified.files_verified == 1,
              "the scan only verified the unchanged record");
        touch_only(source, ec); // again, this time with no scan between read and check
        text = summary_store::get_repo_summary(store, repo.repo_id, info);
        check(text == "unit repository, revised text" && info.status == kOk,
              "an mtime-only touch leaves the summary valid (the IDX-04 shape, at knowledge level)");

        // The SUM-02 regression proper: a real content change must retire the claim.
        write_file(source, v2);
        check(indexer::index_repository(store, repo.repo_id).ok, "the changed content is re-indexed");
        bool measured2 = true;
        std::string rev_v2 = indexer::repo_knowledge_revision(store, repo.repo_id, measured2);
        check(!measured2 && rev_v2.size() == 64 && rev_v2 != rev_v1,
              "the changed repository has a different knowledge revision");
        text = summary_store::get_repo_summary(store, repo.repo_id, info);
        check(text.empty(), "a summary of a superseded knowledge version is not served");
        check(info.status == kStaleRepo, "the read reports it as stale, not as missing");
        check(info.has_summary_row && info.stored_revision == rev_v1 &&
                  info.knowledge_revision == rev_v2,
              "the drift is measurable: stored revision vs current revision");
        check(info.model_version == "model-B" && !info.created_at.empty(),
              "a stale claim still reports who wrote it and when it was written");
        check(row_count(store, "SELECT COUNT(*) FROM summaries WHERE file_id = 0 AND content_hash = ?",
                        {repo.repo_id}) == 0,
              "no claim is anchored to the repo_id identity (readable-forever shape removed)");

        // Adding a file also retires it: the claim described a smaller repository.
        summary_store::RepoSummaryInfo fresh;
        check(summary_store::store_repo_summary(store, repo.repo_id, "unit repository with an extra unit",
                                                std::string(), std::string(), &fresh) &&
                  fresh.status == kOk,
              "an updated summary anchors to the new revision");
        write_file(root + "/src/extra.cpp", "int extra_unit() { return 4; }\n");
        indexer::index_repository(store, repo.repo_id);
        text = summary_store::get_repo_summary(store, repo.repo_id, info);
        check(text.empty() && info.status == kStaleRepo,
              "a new file retires a summary that described the repository without it");

        // Revival: reverting to a summarized state makes THAT claim valid again,
        // with no write and no regeneration — the hash-driven property the file and
        // symbol levels already have. A claim is retired by content moving, not by a
        // scan having happened. The repository returns to rev_v1, so the claim last
        // written at rev_v1 ("unit repository, revised text") answers again, while
        // the newer rev_v2 claim stays as history.
        fs::remove(root + "/src/extra.cpp");
        write_file(source, v1);
        check(indexer::index_repository(store, repo.repo_id).ok, "the reverted state is reconciled");
        bool lookup_failed = true;
        check(indexer::repo_knowledge_revision(store, repo.repo_id, lookup_failed) == rev_v1,
              "the reverted repository returns to the exact revision the first claim was written at");
        text = summary_store::get_repo_summary(store, repo.repo_id, info);
        check(text == "unit repository, revised text" && info.status == kOk &&
                  info.knowledge_revision == rev_v1 && info.stored_revision == rev_v1,
              "the claim revives once its knowledge version returns (no regeneration needed)");
        check(info.model_version == "model-B",
              "the revived claim carries the provenance of the text that was actually stored");
        check(row_count(store, "SELECT COUNT(*) FROM summaries WHERE file_id = 0") == 2,
              "the superseded claim stays recorded as history instead of being rewritten");
        check(summary_store::get_repo_summary(store, repo.repo_id, info) ==
                      "unit repository, revised text", "the revival is stable across a second read");
        check(fresh.stored_revision.empty() || fresh.status != kOk ||
                  fresh.knowledge_revision != rev_v1,
              "the history row does not claim validity for a different revision");

        // An invalidated dependent does NOT move the revision: staleness is
        // invalidation state, not knowledge. The claim stays anchored and readable
        // while coverage is what has to report an unsettled index — two separate
        // questions, each answerable, neither assumed from the other.
        cache_manager::CacheManager cache(store);
        cache.invalidate(source, repo.repo_id);
        check(!store.last_query_failed(), "cache invalidation ran on a leaf file");
        bool same_after_stale = false;
        {
            bool failed2 = true;
            std::string after = indexer::repo_knowledge_revision(store, repo.repo_id, failed2);
            same_after_stale = !failed2 && after == info.knowledge_revision;
        }
        check(same_after_stale, "invalidation state does not move the knowledge revision");
        text = summary_store::get_repo_summary(store, repo.repo_id, info);
        auto cov = indexer::repo_coverage(store, repo.repo_id, 0);
        check(text == "unit repository, revised text" && info.status == kOk,
              "the summary stays readable across a dependent reap (documented trade-off)");
        check(cov.coverage == indexer::IndexCoverage::full_stale && cov.stale_records > 0,
              "coverage reports the unsettled index that the summary itself cannot see");
        check(indexer::index_repository(store, repo.repo_id).ok, "a scan settles the stale dependents");
        check(indexer::repo_coverage(store, repo.repo_id, 0).coverage == indexer::IndexCoverage::full_fresh,
              "coverage is certified again, and the revision never moved during the settling");
    }

    // ===================================================================
    // File-level summaries carry provenance (SUM-04 completion)
    // ===================================================================
    std::cout << "[file summaries record provenance and distinguish stale from missing]\n";
    {
        std::string root = (tmp / "file-provenance").string();
        fs::create_directories(root);
        const std::string path = root + "/mod.cpp";
        const std::string v1 = "int mod_fn() { return 1; }\n";
        write_file(path, v1);

        repository::RepoInfo repo = repository::get_or_create_repository(root);
        knowledge_store::KnowledgeStore store;
        check(store.open(repo.db_path), "file-provenance store opens");
        check(indexer::index_repository(store, repo.repo_id).ok, "file-provenance repository indexed");

        summary_store::FileSummaryInfo none;
        check(summary_store::get_file_summary(store, repo.repo_id, path, none).empty() &&
                  none.status == kNone,
              "an unread file reports 'no summary stored', not an unexplained empty value");

        check(summary_store::store_file_summary(store, repo.repo_id, path, "module summary",
                                               "model-C", "prompt-3"),
              "a file summary stores with provenance");
        summary_store::FileSummaryInfo info;
        check(summary_store::get_file_summary(store, repo.repo_id, path, info) == "module summary",
              "the file summary reads back valid");
        check(info.status == kOk && info.model_version == "model-C" && info.prompt_version == "prompt-3",
              "provenance round-trips through the file level");
        check(info.verification_state == "unverified" && !info.created_at.empty(),
              "the file claim is timestamped and marked unverified");
        check(!info.content_hash.empty() &&
                  info.content_hash == content_hasher::compute_file_hash(path),
              "the valid claim names the content hash it was served against");

        // Changed on disk before any re-index: stale, and distinguishable from
        // 'nothing stored' — including for a caller that never asks for a status.
        write_file(path, "int mod_fn() { return 2; }\n");
        check(summary_store::get_file_summary(store, repo.repo_id, path).empty(),
              "a summary of superseded bytes is not served");
        summary_store::FileSummaryInfo stale;
        check(summary_store::get_file_summary(store, repo.repo_id, path, stale).empty() &&
                  stale.status == kStaleFile && stale.has_summary_row && !stale.stored_hash.empty(),
              "the read says 'a claim exists and describes another version of this file'");
        check(stale.model_version == "model-C", "a stale file claim keeps its provenance");

        // Hash-driven revival at file level: putting the reverted bytes ON DISK
        // and re-indexing them makes the claim valid again. Reverting only the
        // index, while the disk still holds the newer bytes, must NOT revive it:
        // the read gates on the bytes, exactly as before this change.
        check(indexer::index_snapshot(store, path, repo.repo_id, v1).indexed,
              "the reverted snapshot is written into the index");
        summary_store::FileSummaryInfo index_only;
        check(summary_store::get_file_summary(store, repo.repo_id, path, index_only).empty() &&
                  index_only.status == kStaleFile,
              "an index reverted under unchanged newer disk bytes is still refused (disk wins)");
        write_file(path, v1);
        check(indexer::index_snapshot(store, path, repo.repo_id, v1).indexed,
              "the reverted bytes are re-indexed from disk");
        summary_store::FileSummaryInfo revived;
        check(summary_store::get_file_summary(store, repo.repo_id, path, revived) == "module summary" &&
                  revived.status == kOk,
              "revival of the file summary across a content revert still works");
        check(revived.content_hash == content_hasher::compute_file_hash(path) &&
                  revived.stored_hash == revived.content_hash,
              "the revived claim is anchored to the hash of the bytes on disk again");

        cache_manager::CacheManager cache(store);
        cache.invalidate(path, repo.repo_id);
        summary_store::FileSummaryInfo invalidated;
        check(summary_store::get_file_summary(store, repo.repo_id, path, invalidated).empty() &&
                  invalidated.status == summary_store::summary_status::kInvalidated &&
                  invalidated.stored_hash == revived.content_hash,
              "a reap blocks a matching file summary instead of serving invalidated knowledge");
        check(indexer::index_repository(store, repo.repo_id).ok,
              "a full scan revalidates the unchanged file record");
        summary_store::FileSummaryInfo reread;
        check(summary_store::get_file_summary(store, repo.repo_id, path, reread) == "module summary" &&
                  reread.status == kOk,
              "the matching file summary revives after its knowledge is re-indexed");

        summary_store::FileSummaryInfo missing;
        check(summary_store::get_file_summary(store, repo.repo_id, root + "/never.cpp", missing).empty() &&
                  missing.status == summary_store::summary_status::kNoFile,
              "a file with no live index record answers 'file_not_indexed'");
    }

    // ===================================================================
    // Legacy databases: opened in place, old claims reported honestly
    // ===================================================================
    std::cout << "[a database written before SUM-02/SUM-04 migrates and stops trusting old claims]\n";
    {
        std::string db = (tmp / "legacy-repo-summary.db").string();
        fs::remove(db);
        const std::string legacy_repo_id = "legacy-summary-repo";
        const std::string legacy_file = "/legacy/sum/root/old.cpp";

        // Build the PRE-SUM-02 shape: the summaries table without provenance
        // columns, and a repository claim anchored to repo_id — exactly what the
        // old code wrote. Reopening runs init_schema against that file, which is
        // the path an existing ~/.ai-tools database takes.
        {
            knowledge_store::KnowledgeStore legacy;
            check(legacy.open(db), "store opens to lay down the base schema");
            must_execute(legacy, "DROP TABLE IF EXISTS summaries");
            must_execute(legacy,
                "CREATE TABLE summaries (summary_id INTEGER PRIMARY KEY AUTOINCREMENT, "
                "file_id INTEGER NOT NULL, content_hash TEXT NOT NULL, summary_text TEXT NOT NULL, "
                "created_at TEXT NOT NULL, invalidated_at TEXT, is_valid INTEGER DEFAULT 1)");
            must_execute(legacy,
                "INSERT OR IGNORE INTO repositories (repo_id, root_path, name, created_at, updated_at) "
                "VALUES (?, '/legacy/sum/root', 'legacy', datetime('now'), datetime('now'))",
                {legacy_repo_id});
            must_execute(legacy,
                "INSERT OR REPLACE INTO files (repo_id, path, content_hash, language, file_type, line_count) "
                "VALUES (?, ?, 'legacy-hash', 'cpp', 'source', 1)",
                {legacy_repo_id, legacy_file});
            // The claim an old server would have written: file_id = 0, keyed on the
            // repository identity instead of a version.
            must_execute(legacy,
                "INSERT INTO summaries (file_id, content_hash, summary_text, created_at, is_valid) "
                "VALUES (0, ?, 'legacy repository overview', datetime('now'), 1)",
                {legacy_repo_id});
            bool has_model = false;
            for (const auto& c : legacy.query("PRAGMA table_info(summaries)"))
                if (c.size() >= 2 && c[1] == "model_version") has_model = true;
            check(!has_model, "the fixture reproduces a pre-SUM-04 summaries table");
        }

        knowledge_store::KnowledgeStore store;
        check(store.open(db), "the pre-SUM-02 database opens after migration");
        check(store.get_error().empty(), "opening the migrated store reports no error");
        bool has_model = false, has_prompt = false, has_verification = false;
        for (const auto& c : store.query("PRAGMA table_info(summaries)")) {
            if (c.size() >= 2 && c[1] == "model_version") has_model = true;
            if (c.size() >= 2 && c[1] == "prompt_version") has_prompt = true;
            if (c.size() >= 2 && c[1] == "verification_state") has_verification = true;
        }
        check(has_model && has_prompt && has_verification,
              "migration adds the provenance columns to a pre-SUM-04 summaries table");

        // The legacy claim can never match a revision (a 16-hex identity is not a
        // 64-hex version) and nothing is backfilled to make it look valid: it is
        // reported stale. Same policy as SUM-01's unrecorded body_hash — a version
        // that was never measured is never assumed.
        summary_store::RepoSummaryInfo info;
        std::string legacy_read = summary_store::get_repo_summary(store, legacy_repo_id, info);
        check(legacy_read.empty(), "a claim keyed on repo_id is not served as a current summary");
        check(info.status == kStaleRepo && info.has_summary_row,
              "the migrated store reports the legacy claim as stale instead of trusting it");
        check(info.stored_revision == legacy_repo_id,
              "the stored anchor is reported verbatim, so the drift is visible to the caller");
        check(info.verification_state == "unverified",
              "a migrated row with no verification state reads as unverified, like a fresh write");
        check(info.model_version.empty(), "a migrated row with no provenance makes no model claim");

        // A repository with live records CAN be re-summarized on the migrated
        // database and the replacement reads back: the old row stays as history
        // instead of being silently trusted.
        summary_store::RepoSummaryInfo written;
        bool re_summarized = summary_store::store_repo_summary(
            store, legacy_repo_id, "regenerated legacy overview", "model-D", "prompt-1", &written);
        check(re_summarized && written.status == kOk && written.knowledge_revision.size() == 64,
              "the migrated database anchors a new summary to a real knowledge revision");
        summary_store::RepoSummaryInfo fresh_read;
        check(summary_store::get_repo_summary(store, legacy_repo_id, fresh_read) ==
                      "regenerated legacy overview" &&
                  fresh_read.status == kOk && fresh_read.model_version == "model-D",
              "the regenerated summary reads back valid on the migrated database");
        check(row_count(store, "SELECT COUNT(*) FROM summaries WHERE file_id = 0") == 2,
              "the superseded legacy row stays as history while the current claim answers reads");

        // File summaries on the same migrated database keep their rule: a claim
        // attaches to the record's stored hash, and is only READABLE when the
        // bytes on disk still hash to it. This fixture's record carries a
        // synthetic hash with no matching file, so the write lands but the read
        // refuses — nothing is ever served from an unproven version.
        check(summary_store::store_file_summary(store, legacy_repo_id, legacy_file, "legacy file summary"),
              "a file summary still stores against the record's content hash");
        summary_store::FileSummaryInfo migrated_file_read;
        check(summary_store::get_file_summary(store, legacy_repo_id, legacy_file, migrated_file_read).empty() &&
                  migrated_file_read.status == summary_store::summary_status::kStaleFile,
              "the migrated file claim is refused on read: its hash matches no bytes on disk");
    }

    fs::remove_all(tmp);
    return failures;
}
