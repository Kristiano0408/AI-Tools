#include "indexer.h"
#include "cache_manager.h"
#include "parser.h"
#include "content_hasher.h"
#include "knowledge_store.h"
#include "../utils/file_utils.h"
#include "../utils/path_utils.h"
#include "../utils/perf_metrics.h"
#include "../utils/worker_pool.h"
#include <iostream>
#include <cstdlib>
#include <filesystem>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <deque>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace indexer {

namespace {

// Directories that never belong in an index. Applied while walking so large
// generated trees are not traversed any further than the iterator itself.
bool in_skipped_directory(const std::string& path) {
    return path.find("/build/") != std::string::npos ||
           path.find("/.git/") != std::string::npos ||
           path.find("/node_modules/") != std::string::npos ||
           path.find("/third_party/") != std::string::npos ||
           // Python environment directories: a venv's site-packages can hold
           // thousands of .py files that no parser owns as project knowledge,
           // and walking + canonicalising them dominated every coverage gate
           // on large repos (measured: 4172 venv .py vs 274 project .py).
           path.find("/.venv/") != std::string::npos ||
           path.find("/venv/") != std::string::npos ||
           path.find("/.tox/") != std::string::npos;
}

// PAR-01: the answer comes from the parser's extension -> language table, not
// from a list kept here. A separate list in this file is what made the regex
// fallback unreachable in the ordinary flow: the walk excluded an extension the
// parser was perfectly able to handle, so its file never reached parse_file.
// Delegating means the walk, the coverage count and the language gate below
// cannot ever disagree about which files the index owns.
bool indexable_extension(const std::string& path) {
    return parser::get_language_from_extension(path_utils::get_extension(path)) != "unknown";
}

// ---------------------------------------------------------------------------
// FS-01 baseline instrumentation for the walk (measure only).
//
// scan_indexable_files() filters a directory entry AFTER the iterator has
// reached it, so its cost is spread across three questions we currently cannot
// answer from the outside:
//   1. how many entries the iterator actually yields (the walk reaches
//      everything, including trees its own filter will discard),
//   2. how much of that is directory entries (each one is descended into),
//   3. which filter rejects what: not a regular file, an excluded directory,
//      an extension no parser owns.
// Without these numbers, "the walk is too slow" is a guess: pruning a tree
// could save nothing if the time is in the canonicalisation of the kept files,
// and it could save everything if the time is in .git/ or build-*.
//
// The tally is compiled into no-ops unless AI_TOOLS_DEBUG is on: release
// builds run the identical statements as before, with an empty struct and
// macro-expanded-to-nothing increments. Nothing here changes which files the
// scan returns, nor in which order.
// ---------------------------------------------------------------------------
#ifdef AI_TOOLS_DEBUG

struct WalkTally {
    uint64_t entries_yielded = 0;
    uint64_t directory_entries = 0;   // every directory yields a recursive descent
    uint64_t not_regular = 0;         // symlinks, fifos, sockets, ...
    uint64_t excluded_dir = 0;        // regular files under /build/, /.git/, ...
    uint64_t no_owner_extension = 0;  // regular files no parser claims
    uint64_t kept = 0;                // what the scan hands back

    ~WalkTally() {
        PERF_VALUE("indexer.walk.entries_yielded", entries_yielded);
        PERF_VALUE("indexer.walk.directory_entries", directory_entries);
        PERF_VALUE("indexer.walk.rejected_not_regular", not_regular);
        PERF_VALUE("indexer.walk.rejected_excluded_dir", excluded_dir);
        PERF_VALUE("indexer.walk.rejected_no_owner_extension", no_owner_extension);
        PERF_VALUE("indexer.walk.kept", kept);
    }
};

#define WALK_TALLY(tally, field) (++(tally).field)

#else // AI_TOOLS_DEBUG

// In a release build the tally has no fields and the macro has no work: both
// stay defined so the walk reads identically in every build. The macro keeps
// its argument (discarded with (void)) so an unused tally never becomes a
// -Wunused-variable warning, and the walk body stays byte-for-byte the same
// shape as the instrumented build.
struct WalkTally {};

#define WALK_TALLY(tally, field) ((void)(tally), (void)"#field")

#endif

std::string canonical_path(const std::string& path) {
    std::error_code ec;
    std::filesystem::path abs = std::filesystem::weakly_canonical(path, ec);
    if (ec) return path;
    return abs.string();
}

// Live (not tombstoned) records tracked for this repository: canonical path
// -> explicitly marked stale.
//
// The stored spelling is kept as the key: file_id, summaries and dependency
// edges all reference it, so updates must target the exact row. Canonical
// spellings are exposed separately for matching against a filesystem walk.
void tracked_files(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                   std::unordered_map<std::string, bool>& out) {
    out.clear();
    for (const auto& row : store.query(
             "SELECT path, stale FROM files WHERE repo_id = ? AND is_deleted = 0", repo_id)) {
        if (!row.empty()) out[row[0]] = (row.size() >= 2 && row[1] == "1");
    }
}

// Canonical form of every tracked path, used to compare the database against a
// filesystem walk (which always yields canonicalized absolute paths).
std::unordered_set<std::string> tracked_canonical_paths(
        const std::unordered_map<std::string, bool>& tracked) {
    std::unordered_set<std::string> out;
    out.reserve(tracked.size());
    for (const auto& [path, is_stale] : tracked) out.insert(canonical_path(path));
    return out;
}

int tracked_count(knowledge_store::KnowledgeStore& store, const std::string& repo_id) {
    auto rows = store.query(
        "SELECT COUNT(*) FROM files WHERE repo_id = ? AND is_deleted = 0", repo_id);
    if (rows.empty() || rows[0].empty()) return 0;
    try { return std::stoi(rows[0][0]); } catch (...) { return 0; }
}

// Reconciled records kept for audit/debug: the files an earlier scan indexed
// and a later scan found gone from disk (IDX-02 tombstone count).
int tombstone_count(knowledge_store::KnowledgeStore& store, const std::string& repo_id) {
    auto rows = store.query(
        "SELECT COUNT(*) FROM files WHERE repo_id = ? AND is_deleted = 1", repo_id);
    if (rows.empty()) {
        // DB-01: a failed read is not 'no tombstones'. The audit count is a
        // diagnostic (it feeds coverage_json). If it could not be read, say so:
        // an empty count from a store read that failed would present an
        // unknown as a measured zero.
        if (store.last_query_failed()) {
            std::cerr << "ai-tools: cannot count tombstoned records (" << repo_id
                      << "): " << store.get_error() << "\n";
        }
        return 0;
    }
    if (rows[0].empty()) return 0;
    try { return std::stoi(rows[0][0]); } catch (...) { return 0; }
}

// File records that the index still tracks although they no longer exist on
// disk (IDX-01/IDX-02 reconciliation): only meaningful when the walk of the
// repository succeeded and was not truncated by a limit.
std::vector<std::string> disappeared_files(knowledge_store::KnowledgeStore& store,
                                           const std::string& repo_id,
                                           const std::vector<std::string>& files_on_disk) {
    std::unordered_set<std::string> present(files_on_disk.begin(), files_on_disk.end());
    std::unordered_map<std::string, bool> tracked;
    tracked_files(store, repo_id, tracked);

    // Tracked rows are keyed by their stored spelling; the walk yields
    // canonical paths. Compare canonical forms but tombstone using the exact
    // stored value, which is what every derived row references.
    std::vector<std::string> gone;
    for (const auto& [path, stale] : tracked) {
        if (present.find(canonical_path(path)) == present.end()) gone.push_back(path);
    }
    std::sort(gone.begin(), gone.end());
    return gone;
}

// SQLite's datetime('now') renders as "YYYY-MM-DD HH:MM:SS" (UTC). The format
// is fixed-width, so comparing those strings lexicographically compares them
// chronologically: no calendar library is needed.
//
// Declared above the parallel pipeline because the worker task stamps the
// verification instant with it (IDX-04).
std::string to_db_time(std::time_t t) {
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[32];
    if (strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm) == 0) return "";
    return buf;
}

// ---------------------------------------------------------------------------
// Parallel chunk pipeline (perf refactor).
//
// index_repository() used to visit every file serially: one indexed SELECT
// per file (needs_indexing), one implicit-transaction UPDATE for the files
// the lookup proved fresh, and one BEGIN/COMMIT per re-indexed file. The
// CPU-bound half — open+read, SHA-256, tree-sitter parse — ran on a single
// core while the other cores idled.
//
// The pipeline splits that loop into three stages per chunk of files:
//
//   1. PREFETCH (main thread): ONE indexed SELECT for the whole chunk
//      replaces the per-file needs_indexing lookups.
//   2. WORK (worker pool, per task index): read the file once, hash it,
//      compare against the prefetched hash, and parse when it changed.
//      Workers never touch SQLite. Each task writes ONLY its own result
//      slot, so no lock is needed.
//   3. WRITE (main thread): unchanged files get their IDX-04 stamp with the
//      instant the worker measured; changed files go through index_snapshot
//      exactly as before, one committed transaction per file.
//
// The write stage stays serial and per-file, so every existing contract is
// preserved by construction: DEP-01 (collect dependents before deleting),
// DEP-03 (propagation inside the snapshot transaction), IDX-03 (one buffer
// hashed and parsed), IDX-04 (the stamp is the instant of THIS verification,
// taken by the worker that read the bytes — not the batch's end time).
// ---------------------------------------------------------------------------

// What the parallel stage decided for one file, written by exactly one task.
struct ChunkFileResult {
    enum class Verdict {
        unchanged,   // hash matches the stored record: stamp only
        changed,     // needs re-indexing; content holds the snapshot
        unreadable,  // read failed between the walk and this read
        skipped      // no parser owns this extension (never reaches the pool)
    };
    Verdict verdict = Verdict::skipped;
    std::string content;      // the snapshot read (moved out when indexed)
    std::string disk_hash;    // hash of that snapshot
    std::string verify_stamp; // IDX-04: the instant the bytes were verified
    parser::FileMetadata metadata; // parsed from the same snapshot on the worker
};

// What the prefetch stage read from the database for one path.
struct StoredRecord {
    bool found = false;
    bool tombstoned = false;
    bool marked_stale = false;
    std::string content_hash;
};

// One indexed SELECT for a whole chunk: the per-file needs_indexing lookup,
// hoisted out of the loop. Paths absent from the result are new files.
bool prefetch_chunk_records(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                            const std::vector<std::string>& paths,
                            std::unordered_map<std::string, StoredRecord>& out) {
    out.clear();
    if (paths.empty()) return true;
    // Chunk-sized IN list: prepared-statement caching makes the parameter
    // count the only cost, and the chunk bound keeps it well under any limit.
    std::string sql = "SELECT path, content_hash, stale, is_deleted FROM files "
                      "WHERE repo_id = ? AND path IN (";
    for (size_t i = 0; i < paths.size(); ++i) sql += (i ? ",?" : "?");
    sql += ")";

    std::vector<std::string> params;
    params.reserve(paths.size() + 1);
    params.push_back(repo_id);
    for (const auto& path : paths) params.push_back(path);

    auto rows = store.query(sql, params);
    if (store.last_query_failed()) return false;
    for (const auto& row : rows) {
        if (row.size() < 4) continue;
        StoredRecord record;
        record.found = true;
        record.content_hash = row[1];
        record.marked_stale = row[2] == "1";
        record.tombstoned = row[3] == "1";
        out.emplace(row[0], record);
    }
    return true;
}

// The context one worker run receives. Declared at namespace scope because
// the task contract is a plain function pointer (worker_pool.h): no capture,
// no std::function, just this struct plus the task index.
struct ChunkWorkCtx {
    const std::vector<std::string>* paths;
    const std::unordered_map<std::string, StoredRecord>* records;
    ChunkFileResult* results;
};

// The worker task: read/hash/parse for one file, with no SQLite access.
// Writes results[index] only; the bytes, hash, and metadata all describe the
// same snapshot (IDX-03).
void chunk_work_task(void* ctx, int index) {
    ChunkWorkCtx& work = *static_cast<ChunkWorkCtx*>(ctx);
    const std::string& path = (*work.paths)[index];
    ChunkFileResult& result = work.results[index];

    const auto it = work.records->find(path);
    const bool has_record = it != work.records->end();
    const bool superseded = !has_record || it->second.tombstoned || it->second.marked_stale;

    std::string content;
    if (!parser::detail::read_file_content(path, content)) {
        result.verdict = ChunkFileResult::Verdict::unreadable;
        return;
    }

    result.disk_hash = content_hasher::compute_string_hash(content);

    // IDX-03 retry shape, preserved from the serial loop: when the bytes read
    // here hash differently from the record the comparison used, the file
    // moved under the scan — read once more so the snapshot indexed below is
    // internally consistent (hash and parse see the same bytes).
    if (has_record && !superseded && !it->second.content_hash.empty() &&
        result.disk_hash != it->second.content_hash) {
        PERF_COUNTER("indexer.index_repository.snapshot_retry");
        if (parser::detail::read_file_content(path, content)) {
            result.disk_hash = content_hasher::compute_string_hash(content);
        }
    }

    if (has_record && !superseded && result.disk_hash == it->second.content_hash) {
        // Unchanged: the instant below is the verification instant the serial
        // loop's std::time(nullptr) at stamp time provided — taken here, when
        // the bytes were actually read, so a file edited mid-chunk is never
        // certified as verified content it no longer holds.
        result.verify_stamp = to_db_time(std::time(nullptr));
        result.verdict = ChunkFileResult::Verdict::unchanged;
        return;
    }

    // Changed (or new or resurrected): parse before handing off to the serial
    // writer. The thread-local parser cache keeps one TSParser per worker.
    const std::string extension = path_utils::get_extension(path);
    const std::string language = parser::get_language_from_extension(extension);
    result.metadata = parser::parse_file(path, language, content);
    result.content = std::move(content);
    result.verdict = ChunkFileResult::Verdict::changed;
}

// Files still on disk that included one of the deleted files. Their record is
// marked stale, while the edges still exist to find them (IDX-02): without
// this, the tombstone swallows the only trace of who depended on the deleted
// file, and those dependents would keep symbols and call-graph edges derived
// from content that no longer exists. Runs inside the caller's transaction, so
// a failing UPDATE poisons the whole reconciliation batch (DB-01); the count is
// provisional because a poisoned scope never commits, so nothing is applied.
constexpr size_t kReconciliationBatchSize = 400;

std::string reconciliation_placeholders(size_t count) {
    std::string placeholders;
    for (size_t i = 0; i < count; ++i) placeholders += i == 0 ? "?" : ",?";
    return placeholders;
}

std::vector<std::string> reconciliation_params(const std::string& repo_id,
                                               const std::vector<std::string>& paths,
                                               size_t begin, size_t end) {
    std::vector<std::string> params;
    params.reserve(1 + end - begin);
    params.push_back(repo_id);
    params.insert(params.end(), paths.begin() + static_cast<long>(begin),
                  paths.begin() + static_cast<long>(end));
    return params;
}

int mark_dependents_of_deleted(knowledge_store::KnowledgeStore& store,
                               knowledge_store::KnowledgeStore::Transaction& tx,
                               const std::string& repo_id,
                               const std::vector<std::string>& gone) {
    std::unordered_set<std::string> marked;
    for (size_t base = 0; base < gone.size(); base += kReconciliationBatchSize) {
        const size_t end = std::min(gone.size(), base + kReconciliationBatchSize);
        const auto params = reconciliation_params(repo_id, gone, base, end);
        const std::string sql =
            "SELECT DISTINCT source_path, target_path FROM dependencies WHERE repo_id = ? "
            "AND target_path IN (" + reconciliation_placeholders(end - base) + ") AND dep_type != 'call'";
        auto dependents = store.query(sql, params);
        if (dependents.empty() && store.last_query_failed()) {
            // An empty result is ambiguous: nobody depended on the file, or the
            // read failed. For reconciliation the two are not interchangeable —
            // tombstoning the file while its dependents went unread would leave
            // them holding knowledge derived from content that no longer exists
            // with no trace left to find them (the edges are deleted below).
            // Signal the failure; the caller cancels the whole batch.
            return -1;
        }
        for (const auto& dep : dependents) {
            if (dep.size() < 2 || dep[0] == dep[1]) continue;
            marked.insert(dep[0]);
        }
    }

    const std::vector<std::string> dependent_paths(marked.begin(), marked.end());
    for (size_t base = 0; base < dependent_paths.size(); base += kReconciliationBatchSize) {
        const size_t end = std::min(dependent_paths.size(), base + kReconciliationBatchSize);
        const auto params = reconciliation_params(repo_id, dependent_paths, base, end);
        tx.exec("UPDATE files SET stale = 1 WHERE repo_id = ? AND path IN (" +
                    reconciliation_placeholders(end - base) + ")",
                params);
    }

    const int marked_count = static_cast<int>(marked.size());
    PERF_VALUE("indexer.mark_dependents_of_deleted.stale", marked_count);
    return marked_count;
}

// Outcome of the deleted-file reconciliation step.
struct ReconcileOutcome {
    bool ok = false;      // the whole batch committed
    int dependents_marked = 0; // live files invalidated by a deleted include/import
    int tombstoned = 0;   // records reconciled as deleted
    std::string error;    // failure cause, when ok == false
};

// Tombstone the tracked files that no longer exist and drop the knowledge
// derived from them (symbols, summaries, dependency edges), limited to this
// repository (IDX-02) — together with the stale-marking of the live files that
// included them.
//
// One verified RAII transaction for the whole step (DB-01): the dependent
// marking must happen while the edges exist, and the tombstone writes are what
// removes those edges, so the two halves are one unit. Previously the marking
// was a per-row autocommit batch and only the tombstone half was transacted:
// a failure left some dependents marked stale and others untouched, or some
// files tombstoned while others still claimed live knowledge. Now either the
// reconciliation happened completely or not at all; on failure nothing is
// reconciled, the records stay tracked, and the scan reports the cause instead
// of certifying coverage (repo_coverage then reports stale coverage rather than
// a false 'full' claim).
ReconcileOutcome reconcile_deleted_files(knowledge_store::KnowledgeStore& store,
                                         const std::string& repo_id,
                                         const std::vector<std::string>& gone) {
    ReconcileOutcome out;
    if (gone.empty()) {
        out.ok = true;
        return out;
    }

    knowledge_store::KnowledgeStore::Transaction tx(store, "reconcile_deleted_files");
    if (tx.begin_failed()) {
        out.error = tx.error();
        return out;
    }

    // Dependents first, while the edges recorded by the previous scan are
    // still there to identify them: without this step the tombstone would
    // swallow the only trace of who depended on a deleted file.
    out.dependents_marked = mark_dependents_of_deleted(store, tx, repo_id, gone);
    if (out.dependents_marked < 0 || tx.poisoned()) {
        // Either a write failed (poisoned) or a dependent set could not be
        // read: in both cases the batch cannot be trusted, so it is cancelled
        // — no tombstone, no stale marks, no dropped edges.
        out.error = tx.poisoned() ? tx.error() : store.get_error();
        if (out.error.empty()) out.error = "deleted-file dependent lookup failed";
        tx.rollback();
        return out;
    }

    for (size_t base = 0; base < gone.size(); base += kReconciliationBatchSize) {
        const size_t end = std::min(gone.size(), base + kReconciliationBatchSize);
        const auto params = reconciliation_params(repo_id, gone, base, end);
        const std::string filter = reconciliation_placeholders(end - base);
        tx.exec(
            "UPDATE files SET is_deleted = 1, stale = 0, last_indexed_at = datetime('now') "
            "WHERE repo_id = ? AND path IN (" + filter + ")",
            params);
        tx.exec(
            "DELETE FROM symbols WHERE file_id IN "
            "(SELECT file_id FROM files WHERE repo_id = ? AND path IN (" + filter + "))",
            params);
        tx.exec(
            "UPDATE summaries SET is_valid = 0, invalidated_at = datetime('now') "
            "WHERE file_id IN (SELECT file_id FROM files WHERE repo_id = ? AND path IN (" + filter + "))",
            params);
        // SUM-01: the file's per-symbol summaries are derived knowledge too —
        // a tombstoned file must not leave readable summaries of symbols that
        // no longer exist.
        tx.exec(
            "UPDATE symbol_summaries SET is_valid = 0, invalidated_at = datetime('now') "
            "WHERE file_id IN (SELECT file_id FROM files WHERE repo_id = ? AND path IN (" + filter + "))",
            params);
        std::vector<std::string> dependency_params = params;
        dependency_params.insert(dependency_params.end(), gone.begin() + static_cast<long>(base),
                                 gone.begin() + static_cast<long>(end));
        tx.exec(
            "DELETE FROM dependencies WHERE repo_id = ? AND (source_path IN (" + filter + ") "
            "OR target_path IN (" + filter + "))",
            dependency_params);
    }

    if (!tx.commit()) {
        out.error = tx.error();
        std::cerr << "ai-tools: deleted-file reconciliation rolled back (" << repo_id
                  << "): " << out.error << "\n";
        return out;
    }

    out.ok = true;
    out.tombstoned = static_cast<int>(gone.size());
    PERF_VALUE("indexer.reconcile_deleted_files.tombstoned", out.tombstoned);
    return out;
}

// The coverage snapshot recorded by the last completed full scan.
struct StateSnapshot {
    bool has_row = false;
    std::string status;
    bool has_snapshot = false;      // a full scan certified a file count
    int covered = 0;                // full_index_covered
    std::string coverage_computed_at;
    std::string last_full_index_at;
    std::string last_error;
};

StateSnapshot read_state(knowledge_store::KnowledgeStore& store, const std::string& repo_id) {
    StateSnapshot st;
    auto rows = store.query(
        "SELECT status, files_indexed, files_total, full_index_covered, coverage_computed_at, "
        "last_full_index_at, last_error "
        "FROM indexing_state WHERE repo_id = ?",
        repo_id);
    if (rows.empty() || rows[0].size() < 7) return st;

    st.has_row = true;
    st.status = rows[0][0];
    st.has_snapshot = !rows[0][3].empty();
    if (st.has_snapshot) {
        try {
            size_t consumed = 0;
            int n = std::stoi(rows[0][3], &consumed);
            if (consumed == rows[0][3].size()) st.covered = n;
        } catch (...) {
            st.has_snapshot = false;
        }
    }
    st.coverage_computed_at = rows[0][4];
    st.last_full_index_at = rows[0][5];
    st.last_error = rows[0][6];
    return st;
}

// Translate a filesystem clock time point into an absolute wall-clock time.
std::time_t wall_time(const std::filesystem::file_time_type& ft) {
    using file_clock = std::filesystem::file_time_type::clock;
    auto offset = std::chrono::duration_cast<std::chrono::system_clock::duration>(
        ft.time_since_epoch() - file_clock::now().time_since_epoch() +
        std::chrono::system_clock::now().time_since_epoch());
    return std::chrono::system_clock::to_time_t(std::chrono::system_clock::time_point(offset));
}

// True when two spellings of the same file are interchangeable for coverage
// bookkeeping. The walk produces canonicalized paths while records written by
// older code paths may keep the spelling the caller supplied, so equality has
// to accept the canonical form of either side.
//
// An unresolved spelling is reported as unknown (false): the caller treats
// that as not matching, which is the conservative direction for coverage.
bool same_file_spelling(const std::string& a, const std::string& b) {
    if (a == b) return true;
    std::error_code ec;
    std::filesystem::path ca = std::filesystem::weakly_canonical(a, ec);
    if (!ec && ca.string() == b) return true;
    ec.clear();
    std::filesystem::path cb = std::filesystem::weakly_canonical(b, ec);
    if (!ec && cb.string() == a) return true;
    return (!ec && ca == cb);
}

// Records whose derived knowledge no longer provably matches the bytes on
// disk (IDX-04). The question this answers is 'does the knowledge we stored
// still describe the current content?', not 'was the file written after the
// last scan?' — the second is a question an incremental scan, which skips
// unchanged files on purpose, can never answer.
//
// Two-step verdict, cheap path first:
//   1. mtime <= content_verified_at -> fresh without touching the content.
//      content_verified_at is the instant a scan last proved that
//      hash(disk bytes) == content_hash, so a file quieter than that moment
//      is provably the content the index derived its knowledge from. This is
//      the normal case right after a scan and costs zero reads.
//   2. Otherwise the timestamp alone proves nothing: a file can be newer than
//      its last verification without its content having changed (a touched
//      file, a re-download, a checkout rewriting identical bytes). Compare the
//      hash on disk with the stored content_hash. Equal -> the derived
//      knowledge still matches, not a touched record. Divergent -> genuinely
//      touched, and its path is reported to the caller. A verification older
//      than the disk copy can never certify freshness, which is why this step
//      always re-reads instead of trusting a stale stamp.
//
// Cost guard (FS-01 tension): hashing every suspect record turns a coverage
// check into a repository-wide re-hash, so at most kHashVerifyLimit suspects
// are hashed and suspects beyond the budget stay counted as touched. The
// genuinely divergent ones are cheap to spot — needs_indexing() re-reads them
// on the very next scan.
//
// SQLite's datetime resolution is one second, so a modification in the same
// second as its verification counts as fresh.
//
// A record whose copy cannot be stat'ed or read is reported as touched, not
// skipped: "we cannot confirm this is still the indexed content" must never
// be read as "it is".
constexpr int kTouchedSampleLimit = 20; // touched paths reported back as a diagnostic hint
constexpr int kHashVerifyLimit = 2000;  // max content re-reads per coverage check

int touched_records(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                    const std::vector<std::string>& files_on_disk,
                    std::vector<std::string>& touched_paths) {
    PERF_SCOPE("indexer.touched_records");
    int touched = 0;
    int hashed = 0;

    // Resolve each disk spelling once, then reuse it for every record, so a
    // large repository costs one stat per file instead of one per pair.
    std::unordered_map<std::string, std::pair<std::time_t, bool>> resolved;
    resolved.reserve(files_on_disk.size());
    auto disk_time = [&](const std::string& path) -> std::pair<std::time_t, bool> {
        auto it = resolved.find(path);
        if (it != resolved.end()) return it->second;
        std::error_code ec;
        std::time_t t = wall_time(std::filesystem::last_write_time(path, ec));
        auto result = std::make_pair(ec ? 0 : t, static_cast<bool>(ec));
        resolved.emplace(path, result);
        return result;
    };

    auto note_touched = [&](const std::string& path) {
        touched++;
        if (static_cast<int>(touched_paths.size()) < kTouchedSampleLimit) touched_paths.push_back(path);
    };

    for (const auto& row : store.query(
             "SELECT path, content_hash, content_verified_at FROM files "
             "WHERE repo_id = ? AND is_deleted = 0 AND stale = 0",
             repo_id)) {
        if (row.empty()) continue;

        // Same file, either spelling (exact first, then canonical fallback).
        std::string disk_path;
        for (const std::string& candidate : files_on_disk) {
            if (same_file_spelling(candidate, row[0])) { disk_path = candidate; break; }
        }
        if (disk_path.empty()) { note_touched(row[0]); continue; }

        auto [mtime, failed] = disk_time(disk_path);
        if (failed) { note_touched(row[0]); continue; } // unreadable: not provably fresh

        const std::string stored_hash = row.size() > 1 ? row[1] : "";
        const std::string verified_at = row.size() > 2 ? row[2] : "";

        // (1) Fresh per verification: the disk copy is quieter than the moment
        // its content was last proven to match. An empty stamp (a row never
        // stamped) proves nothing and falls through to the content check.
        if (!verified_at.empty() && !stored_hash.empty() && to_db_time(mtime) <= verified_at) {
            continue;
        }

        // (2) Fresh per content: hash(disk bytes) == stored content_hash.
        if (!stored_hash.empty() && hashed < kHashVerifyLimit) {
            hashed++;
            std::string current = content_hasher::compute_file_hash(disk_path);
            if (!current.empty() && current == stored_hash) continue;
        }

        note_touched(row[0]);
    }
    PERF_VALUE("indexer.touched_records.hashed", hashed);
    PERF_VALUE("indexer.touched_records.touched", touched);
    return touched;
}

// DEP-03: how many propagation rounds one full scan may run to settle the
// dependents its own re-indexing invalidated. Include chains are normally
// shallow; the bound only exists so a pathological or cyclic graph cannot
// make a single scan spin. When it is reached the scan leaves the remaining
// records stale instead of certifying a coverage it did not settle.
constexpr int kMaxStabilizationPasses = 4;

// Live record spelling for a path the reverse graph reported, when that
// dependent still needs re-parsing: the record must exist, be live, be
// explicitly marked stale, and still be on disk. Returns "" when there is
// nothing to do — a fresh record already matches, a tombstone has no
// knowledge to refresh, and a file that vanished is reconciliation's job
// (IDX-02), not the stabilization pass's.
std::string stale_dependent_to_refresh(knowledge_store::KnowledgeStore& store,
                                       const std::string& repo_id, const std::string& path) {
    auto rows = store.query("SELECT stale, is_deleted FROM files WHERE repo_id = ? AND path = ?",
                            repo_id, path);
    if (rows.empty() || rows[0].empty()) return "";
    if (rows[0].size() > 1 && rows[0][1] == "1") return "";
    if (rows[0][0] != "1") return "";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return "";
    return path;
}

} // namespace

std::string coverage_name(IndexCoverage coverage) {
    switch (coverage) {
        case IndexCoverage::not_indexed: return "not_indexed";
        case IndexCoverage::partial: return "index_partial";
        case IndexCoverage::full_stale: return "index_stale";
        case IndexCoverage::full_fresh: return "index_full";
    }
    return "not_indexed";
}

// SUM-02: the version a repository-level summary is anchored to.
//
// SHA-256 over a canonical serialization of the live file records: a version
// tag, the repo_id, the record count, then one line per record as
// "<path byte length> <path> <content_hash>". The length prefix makes the
// encoding injective (a path containing spaces or newlines cannot be confused
// with the record layout), and ordering by path makes it independent of
// insertion order, so the same knowledge always hashes to the same value.
//
// What is deliberately left out, and why (see the header comment): the `stale`
// flag (invalidation state, not knowledge — it flips mid-scan), symbols and
// their body_hash, and dependency edges (all derivable from content hashes, so
// including them would make the revision move on parser changes rather than on
// repository changes). Tombstoned records are excluded the same way coverage
// excludes them: a deleted file is a change in what the repository contains.
std::string repo_knowledge_revision(knowledge_store::KnowledgeStore& store,
                                    const std::string& repo_id, bool& query_failed) {
    PERF_SCOPE("indexer.repo_knowledge_revision");
    query_failed = false;

    auto rows = store.query(
        "SELECT path, content_hash FROM files WHERE repo_id = ? AND is_deleted = 0 "
        "ORDER BY path, content_hash",
        repo_id);
    if (rows.empty() && store.last_query_failed()) {
        // A failed read is not "the repository has no records": the caller must
        // not certify a claim against a revision it never measured.
        query_failed = true;
        return "";
    }
    if (rows.empty()) {
        // No live records: no knowledge version exists. Hashing an empty
        // serialization would mint a value that looks like a version; "" is the
        // honest answer, and callers (summary_store) refuse to anchor claims to
        // nothing (kNoRecords).
        return "";
    }

    std::string material = "ai-tools:repo-knowledge-revision:v1\n";
    material += std::to_string(repo_id.size());
    material += ' ';
    material += repo_id;
    material += '\n';
    material += std::to_string(rows.size());
    material += '\n';
    for (const auto& row : rows) {
        if (row.size() < 2) {
            // A record whose path or hash could not be read: the revision would
            // silently omit a live file, which is the wrong direction for a
            // validity claim. Fail closed.
            query_failed = true;
            return "";
        }
        material += std::to_string(row[0].size());
        material += ' ';
        material += row[0];
        material += ' ';
        material += row[1];
        material += '\n';
    }

    std::string revision = content_hasher::compute_string_hash(material);
    if (revision.empty()) {
        query_failed = true; // hashing failed: nothing may be certified
        return "";
    }
    PERF_VALUE("indexer.repo_knowledge_revision.records", static_cast<int>(rows.size()));
    return revision;
}

RepoScan scan_indexable_files(const std::string& root_path, int limit) {
    PERF_SCOPE("indexer.scan_indexable_files");
    RepoScan scan;
    std::filesystem::path root(root_path);
    std::error_code ec;
    std::filesystem::recursive_directory_iterator it(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    if (ec) return scan; // ok = false: the repository could not be walked

    WalkTally tally;
    for (const auto& entry : it) {
        WALK_TALLY(tally, entries_yielded);
        if (entry.is_directory()) {
            // A directory entry is what makes the iterator descend: the number
            // of them is the number of subtrees walked, whether or not anything
            // inside is indexable. Directories are counted apart from the other
            // non-regular entries so "rejected_not_regular" stays meaning
            // symlinks, fifos, sockets and other things a walk must not follow.
            WALK_TALLY(tally, directory_entries);
            continue;
        }
        if (!entry.is_regular_file()) {
            WALK_TALLY(tally, not_regular);
            continue;
        }
        std::string path = entry.path().string();
        if (in_skipped_directory(path)) {
            WALK_TALLY(tally, excluded_dir);
            continue;
        }
        if (!indexable_extension(path)) {
            WALK_TALLY(tally, no_owner_extension);
            continue;
        }
        WALK_TALLY(tally, kept);
        scan.files.push_back(canonical_path(path));
        if (limit > 0 && static_cast<int>(scan.files.size()) > limit) {
            scan.over_limit = true;
            break;
        }
    }
    scan.ok = true;
    PERF_VALUE("indexer.scan_indexable_files.found", static_cast<int>(scan.files.size()));
    return scan;
}

// Honest measurement of what the persisted index really covers. Indexed rows
// in the database are never taken as proof of completeness: an index produced
// by on-demand single-file indexing is reported as partial, and a 'full' claim
// is trusted only while the tracked records still match the snapshot a
// completed scan certified and nothing is marked stale (IDX-01).
Coverage repo_coverage(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                       int verify_limit) {
    PERF_SCOPE("indexer.repo_coverage");
    Coverage cov;
    StateSnapshot st = read_state(store, repo_id);

    // Live (not tombstoned) records for this repository: stored spelling ->
    // explicitly marked stale. The stored spelling is the key because file_id,
    // summaries and dependency edges all reference it, so updates must target
    // the exact row; canonical spellings are derived separately when comparing
    // against a filesystem walk.
    std::unordered_map<std::string, bool> tracked;
    tracked_files(store, repo_id, tracked);
    cov.files_indexed = static_cast<int>(tracked.size());
    for (const auto& [path, is_stale] : tracked) {
        if (is_stale) cov.stale_records++;
    }
    cov.full_index_covered = st.has_snapshot ? st.covered : -1;
    cov.tombstoned_records = tombstone_count(store, repo_id);
    cov.last_error = st.last_error;
    cov.last_full_index_at = st.last_full_index_at;

    const bool claims_full = st.has_snapshot && st.status == "full";

    // Optional on-disk cross-check, measured once. The files the index already
    // tracks count against verify_limit, so the walk inspects at most
    // verify_limit files beyond what is already known: a huge repository can
    // never turn a cheap status question into an unbounded scan. A negative
    // verify_limit means "no cap at all".
    //
    // The walk is skipped only when the caller asked for no cross-check and
    // the stored claim already looks self-consistent.
    bool walked = false;
    std::vector<std::string> files_on_disk;
    if (verify_limit != 0 || !claims_full || cov.stale_records > 0 ||
        cov.files_indexed != st.covered) {
        auto rows = store.query("SELECT root_path FROM repositories WHERE repo_id = ?", repo_id);
        if (rows.empty()) {
            cov.walk_failed = true; // the repository root is not resolvable
        } else {
            int walk_limit = (verify_limit < 0) ? -1
                                                : verify_limit + static_cast<int>(tracked.size());
            RepoScan disk = scan_indexable_files(rows[0][0], walk_limit);
            cov.walk_failed = !disk.ok;
            cov.walk_truncated = disk.over_limit;
            if (disk.ok) {
                walked = true;
                files_on_disk = std::move(disk.files);
                cov.files_total = static_cast<int>(files_on_disk.size());
            }
        }
    }

    // No completed full scan ever certified this index: whatever is in the
    // database came from on-demand single-file indexing (or from a scan that
    // did not complete). That is a partial index whatever the stored status
    // text says, and the presence of rows must not be read as completeness.
    if (!claims_full) {
        cov.coverage = (cov.files_indexed > 0 || st.has_row || !st.last_error.empty())
                           ? IndexCoverage::partial
                           : IndexCoverage::not_indexed;
        if (cov.files_total == 0) cov.files_total = cov.files_indexed;
        return cov;
    }

    // status == "full" with a coverage snapshot: the claim is re-validated
    // before anyone is allowed to read the index as complete.
    cov.coverage_certified_at = st.coverage_computed_at;
    auto stale_claim = [&]() {
        cov.coverage = IndexCoverage::full_stale;
        if (cov.files_total == 0) cov.files_total = cov.files_indexed;
    };

    // When a cross-check was requested, its result is the ground truth for
    // "how many indexable files does this repository have". A claim that lost
    // tracked records or has any stale record cannot be complete regardless of
    // what the walk found.
    if (walked && cov.files_indexed != st.covered) {
        cov.files_total = std::max(cov.files_total, static_cast<int>(tracked.size()));
    }

    if (cov.walk_failed || cov.stale_records > 0 || cov.files_indexed != st.covered) {
        stale_claim();
        return cov;
    }

    if (!walked) {
        // No cross-check requested: report the coverage exactly as the last
        // completed scan certified it, valid as of that scan. A caller that
        // intends to answer a repository-wide search asks for a walk (nonzero
        // verify_limit) so changes made outside the server cannot go unseen.
        cov.coverage = IndexCoverage::full_fresh;
        cov.files_total = st.covered;
        return cov;
    }

    // Covered only if the walk completed without being truncated and its file
    // set is the very set the index tracks. Counting alone is not enough: with
    // a truncated walk (or an unreadable subtree) the disk set is a subset of
    // both the repository and the index, so containment has to be explicit.
    std::unordered_set<std::string> tracked_paths = tracked_canonical_paths(tracked);
    if (cov.walk_truncated || files_on_disk.size() != tracked_paths.size()) {
        stale_claim();
        return cov;
    }
    for (const std::string& path : files_on_disk) {
        if (tracked_paths.find(path) == tracked_paths.end()) {
            stale_claim();
            return cov;
        }
    }

    // Every tracked record's copy on disk must be provably the content the
    // index derived its knowledge from (IDX-04): a file edited outside the
    // server after its last verification is genuinely touched; a file touched
    // without changing its content is not. The second case used to count as
    // stale forever, disabling repo-level queries on a healthy index.
    std::vector<std::string> touched_paths;
    int touched = touched_records(store, repo_id, files_on_disk, touched_paths);
    cov.touched_records = touched;
    cov.touched_sample = std::move(touched_paths);
    if (touched > 0) {
        stale_claim();
        return cov;
    }

    cov.coverage = IndexCoverage::full_fresh;
    return cov;
}

bool needs_indexing(knowledge_store::KnowledgeStore& store, const std::string& file_path, const std::string& repo_id) {
    return needs_indexing(store, file_path, repo_id, nullptr);
}

// ---------------------------------------------------------------------------
// FS-01 baseline: needs_indexing()'s two halves, measured apart.
//
// The check costs two very different things for one file: a single indexed
// SELECT, then a full read plus SHA-256 of the bytes on disk. One aggregate
// probe ("indexer.needs_indexing") cannot say which of them dominates a scan,
// and the two have completely different fixes (row caching vs. a stat/mtime
// fast path). So the body is split into:
//
//   lookup_file_record()  the SELECT and the cheap structural answers
//   hash_and_compare()    the read + SHA-256, timed on its own
//
// needs_indexing() stays a wrapper over the same two steps in the same order
// with the same conditions: same public signature, same returns, same
// PERF_COUNTER names as before. The only thing added is the split, so the
// numbers below can finally attribute the time.
// ---------------------------------------------------------------------------

namespace {

// What the SELECT half alone answered. No file I/O happens above it.
struct RecordLookup {
    bool found = false;      // a row exists for this repo+path
    bool tombstoned = false; // the file left once and came back (IDX-02)
    bool marked_stale = false;
    std::string stored_hash; // the hash the index currently claims for it
};

// Split half 1: the one indexed lookup and the flags that can answer "needs
// re-indexing" without touching the file.
RecordLookup lookup_file_record(knowledge_store::KnowledgeStore& store,
                                const std::string& file_path, const std::string& repo_id) {
    PERF_SCOPE("indexer.needs_indexing.lookup");
    RecordLookup lookup;
    auto rows = store.query(
        "SELECT content_hash, stale, is_deleted FROM files WHERE repo_id = ? AND path = ?",
        repo_id, file_path);

    if (rows.empty()) return lookup; // not indexed yet: needs re-indexing

    lookup.found = true;
    if (rows[0].size() >= 3 && rows[0][2] == "1") lookup.tombstoned = true;
    if (rows[0].size() >= 2 && rows[0][1] == "1") lookup.marked_stale = true;
    if (!rows[0].empty()) lookup.stored_hash = rows[0][0];
    return lookup;
}

// Split half 2: read the file and hash it, timed on its own. Returns the hash
// of what it just read ("" when unreadable) and whether it disagrees with
// `stored_hash`.
bool hash_and_compare(const std::string& file_path, const std::string& stored_hash,
                      std::string* out_hash) {
    PERF_SCOPE("indexer.needs_indexing.hash");
    // Hashing is the expensive half for a fresh file: it reads every byte and
    // runs SHA-256. content_hasher counts the bytes, this probe counts the time.
    std::string current_hash = content_hasher::compute_file_hash(file_path);
    if (out_hash) *out_hash = current_hash;
    return current_hash != stored_hash;
}

} // namespace

bool needs_indexing(knowledge_store::KnowledgeStore& store, const std::string& file_path,
                    const std::string& repo_id, std::string* out_hash) {
    PERF_SCOPE("indexer.needs_indexing");
    const RecordLookup lookup = lookup_file_record(store, file_path, repo_id);

    if (!lookup.found) {
        PERF_COUNTER("indexer.needs_indexing.not_indexed");
        return true; // Not indexed yet
    }

    // A tombstoned record (IDX-02) is not live knowledge: the file is back on
    // disk, so it must be re-indexed, which resurrects the record.
    if (lookup.tombstoned) {
        PERF_COUNTER("indexer.needs_indexing.was_tombstoned");
        return true;
    }

    // Explicitly marked stale (e.g. transitive header invalidation)
    if (lookup.marked_stale) {
        PERF_COUNTER("indexer.needs_indexing.marked_stale");
        return true;
    }

    // Compare hash. The hash read here is handed back through out_hash so a
    // scan loop that has to re-index can reuse it: without this, a changed
    // file gets read once for the comparison and again inside index_file
    // (IDX-03's double-read shape reappearing at loop level).
    const bool changed = hash_and_compare(file_path, lookup.stored_hash, out_hash);
    PERF_COUNTER(changed ? "indexer.needs_indexing.hash_changed"
                         : "indexer.needs_indexing.hash_unchanged");
    return changed;
}

static UpdateReport index_snapshot_impl(knowledge_store::KnowledgeStore& store,
                                        const std::string& file_path,
                                        const std::string& repo_id,
                                        const std::string& content,
                                        const std::string* prepared_hash,
                                        parser::FileMetadata* prepared_metadata,
                                        bool force_propagate) {
    PERF_SCOPE("indexer.index_snapshot");
    // Single source of truth for one file's derived knowledge (IDX-03): the
    // caller hands over the exact bytes to be hashed, and every artifact
    // written below — content_hash, symbols (content_hash_at_index),
    // dependencies, size_bytes, line_count, is_binary — is derived from that
    // one buffer. The file is never reopened here, so no concurrent edit can
    // make the stored hash describe a different version than the stored
    // symbols. Centralizing the write here is also the single update entry
    // point DEP-03 asks for.
    //
    // Because this is the only place that knows a stored version is being
    // replaced, it is also the only place that invalidates what the replaced
    // version produced: the propagation lives here, so no handler has to
    // remember a separate invalidation call and no path (edit, single-file
    // index, self-heal on read, full scan) can skip it.
    UpdateReport report;

    // Language gate before touching the content: a file no parser owns is
    // skipped without parsing or writing anything (PAR-01). The gate is on
    // 'unknown', not on 'no tree-sitter grammar': a declared fallback language
    // (parser::regex_source_extensions) passes here and is parsed by the regex
    // path — which is the whole point. Previously this gate, together with the
    // walk's own extension list, skipped exactly the files the fallback could
    // handle, making the fallback unreachable from this flow.
    std::string ext = path_utils::get_extension(file_path);
    std::string language = parser::get_language_from_extension(ext);

    if (language == "unknown") {
        PERF_COUNTER("indexer.index_snapshot.skipped_unknown");
        report.skipped_language = true;
        return report; // No parser owns this file type
    }

    // Hash the snapshot (identical to hashing the file: same byte sequence).
    std::string file_hash = prepared_hash ? *prepared_hash
                                          : content_hasher::compute_string_hash(content);
    report.content_hash = file_hash;

    // Supersession gate: the stored knowledge is replaced only when a live
    // record holds a different hash, or when the record was tombstoned (the
    // file came back after a scan reconciled it as deleted) and its knowledge
    // is therefore already gone. A brand-new file supersedes nothing, and an
    // identical snapshot supersedes nothing: re-verifying unchanged bytes must
    // not discard the dependents' still-valid knowledge nor cost a graph
    // traversal on every read-triggered self-heal.
    auto stored = repo_id.empty()
        ? store.query("SELECT content_hash, is_deleted FROM files WHERE path = ?", file_path)
        : store.query("SELECT content_hash, is_deleted FROM files WHERE repo_id = ? AND path = ?", repo_id, file_path);
    bool had_record = !stored.empty() && !stored[0].empty();
    bool superseded = had_record &&
                      (stored[0][0] != file_hash || (stored[0].size() > 1 && stored[0][1] == "1"));
    report.changed = superseded;

    // DEP-01 ordering: collect the transitive dependents BEFORE any write,
    // while the edges that identify them are still in the database. Read-only
    // traversal shared with cache_manager::invalidate, so both entry points
    // agree on who depends on whom.
    const bool propagate = superseded || force_propagate;
    if (propagate) {
        report.dependents = cache_manager::collect_dependents(store, file_path, repo_id, report.truncated);
        report.propagated = !report.dependents.empty();
    } else {
        PERF_COUNTER("indexer.index_snapshot.propagation_skipped_unchanged");
    }

    // Parse the same snapshot.
    parser::FileMetadata metadata = prepared_metadata
                                        ? std::move(*prepared_metadata)
                                        : parser::parse_file(file_path, language, content);

    PERF_VALUE("indexer.index_snapshot.symbols", metadata.symbols.size());
    PERF_VALUE("indexer.index_snapshot.dependencies", metadata.dependencies.size());
    PERF_VALUE("indexer.index_snapshot.symbol_deps", metadata.symbol_deps.size());

    // Size describes the hashed snapshot, not a stat taken at another moment:
    // a separate filesystem::file_size() could report a size different from the
    // content the hash and the symbols were produced from.
    long long file_size = static_cast<long long>(metadata.size_bytes);

    // One verification instant (IDX-04): the same wall-clock second stamps
    // both last_indexed_at ('when the derived knowledge was written') and
    // content_verified_at ('when we proved the bytes on disk match
    // content_hash'). Because they share one snapshot instant, a coverage
    // revalidation immediately after this write can certify freshness without
    // re-reading the file.
    std::string now_stamp = to_db_time(std::time(nullptr));

    // Group all writes for this file into one verified RAII transaction
    // (DB-01): the dependents' invalidation and this file's fresh knowledge
    // commit together, so a failure can never leave a dependent stale while
    // this file still claims the superseded content (or the reverse). Every
    // write goes through tx.exec(): the first failing statement poisons the
    // scope and commit() refuses. Previously ~10 writes here were unchecked,
    // so a mid-batch failure (a symbols INSERT, a dependency edge, the state
    // row) was still COMMITTED, and 'indexing succeeded' could describe an
    // index where the file record was updated but its knowledge was missing.
    knowledge_store::KnowledgeStore::Transaction tx(store, "index_snapshot");
    if (tx.begin_failed()) {
        report.error = tx.error();
        return report;
    }

    // DEP-03: drop the dependents' derived knowledge first, inside this
    // transaction. Their own edges stay (only their symbols/summaries go and
    // the record is marked stale), so the reverse graph is still intact for
    // the next traversal and for the scan that will re-parse them. A failing
    // reap poisons the scope, so the fresh snapshot below can never commit on
    // top of a half-applied invalidation.
    for (const auto& dependent : report.dependents) {
        cache_manager::reap_dependent(tx, repo_id, dependent);
    }
    if (tx.poisoned()) {
        report.error = tx.error();
        std::cerr << "ai-tools: file update cancelled (" << file_path
                  << "): " << report.error << "\n";
        // Nothing was written: the dependents were not invalidated either, so
        // the report must not claim they were.
        report.dependents.clear();
        report.propagated = false;
        return report;
    }
    if (!report.dependents.empty()) {
        PERF_VALUE("indexer.index_snapshot.propagated_dependents", report.dependents.size());
        if (report.truncated) {
            PERF_COUNTER("indexer.index_snapshot.dependents_truncated");
        }
    }

    // Update the file record in place so file_id stays stable across
    // re-indexes. INSERT OR REPLACE would delete and recreate the row,
    // changing file_id and orphaning summaries (and any other artifact)
    // attached to the previous id.
    // Clearing is_deleted resurrects a record that a previous full scan
    // tombstoned because the file had disappeared (IDX-02): an indexed,
    // live file must never keep counting as a tombstone.
    tx.exec(
        "UPDATE files SET content_hash = ?, language = ?, file_type = ?, size_bytes = ?, "
        "line_count = ?, last_indexed_at = ?, content_verified_at = ?, is_binary = ?, stale = 0, is_deleted = 0 "
        "WHERE repo_id = ? AND path = ?",
        file_hash, language, metadata.file_type, file_size, metadata.line_count,
        now_stamp, now_stamp,
        metadata.is_binary ? 1 : 0, repo_id, file_path
    );
    tx.exec(
        "INSERT INTO files (repo_id, path, content_hash, language, file_type, size_bytes, line_count, last_indexed_at, content_verified_at, is_binary) "
        "SELECT ?, ?, ?, ?, ?, ?, ?, ?, ?, ? "
        "WHERE (SELECT changes()) = 0",
        repo_id, file_path, file_hash, language, metadata.file_type, file_size, metadata.line_count,
        now_stamp, now_stamp, metadata.is_binary ? 1 : 0
    );

    // Resolve the file_id for this file
    auto file_rows = store.query(
        "SELECT file_id FROM files WHERE repo_id = ? AND path = ?",
        repo_id, file_path
    );
    if (file_rows.empty() || file_rows[0].empty()) {
        // The row was UPDATEd/INSERTed inside this very transaction, so an
        // empty lookup means the read failed or the write did not land. Either
        // way the symbols and summaries keyed by file_id would be skipped while
        // the file record claims success — the exact half-state DB-01 exists to
        // prevent. Cancel the scope instead of continuing.
        report.error = store.get_error();
        if (report.error.empty()) report.error = "file record not found after write";
        std::cerr << "ai-tools: file update cancelled (" << file_path
                  << "): " << report.error << "\n";
        report.dependents.clear();
        report.propagated = false;
        return report; // the destructor rolls the transaction back
    }
    std::string file_id = file_rows[0][0];

    // Hash-driven revalidation: if the file content matches the hash a
    // previously invalidated summary was stored against (e.g. an edit was
    // reverted), the summary becomes valid again.
    tx.exec(
        "UPDATE summaries SET is_valid = 1, invalidated_at = NULL "
        "WHERE file_id = ? AND content_hash = ? AND is_valid = 0",
        file_id, file_hash
    );

    // SUM-01 supersession half: when this snapshot replaces a different
    // version, every per-symbol summary this file carries is invalidated up
    // front, in this same transaction, and the body-hash match below
    // revalidates the ones the change did not actually touch — a change
    // confined to one function must not silently discard the summaries of its
    // untouched neighbours, which is the granularity SUM-01 exists to provide.
    // An unchanged snapshot invalidates nothing of its own (DEP-03
    // idempotency: re-verifying identical bytes must not throw away knowledge
    // that still matches); summaries the reaps of OTHER files marked invalid
    // are handled by the revival below, the same way the file-level revival
    // above revives a file summary a cache invalidation had marked stale.
    if (propagate) {
        tx.exec(
            "UPDATE symbol_summaries SET is_valid = 0, invalidated_at = datetime('now') "
            "WHERE file_id = ? AND is_valid = 1",
            file_id);
        PERF_COUNTER("indexer.index_snapshot.symbol_summaries_invalidated");
    }

    // Replace symbols for this file.
    //
    // SUM-01 identity columns: qualified_name is scope + separator + name —
    // with the separator the language's parser itself uses for nested scopes
    // ('::' C++/CUDA, '.' Python), so symbols in one language always spell
    // their identity the same way — and body_hash is the SHA-256 of the
    // symbol's own line range taken from `content`, THE SAME buffer the
    // file_hash above was computed from (IDX-03: one snapshot, every derived
    // artifact). A symbol summary is then valid exactly while its stored
    // body_hash equals the body_hash of a live row derived from the bytes on
    // disk.
    //
    // PAR-03 adds four syntactic fact columns to the SAME inventory (one
    // symbols table, one read path for every consumer — search, summaries,
    // outline, the resolver): declared_type / base_types / aliases_to / arity,
    // written only where the parser actually recorded the fact; NULL means
    // 'not recorded', never 'empty'. The symbol_type vocabulary stays what the
    // published enum declares: a declaration row (local/parameter/field/global)
    // is symbol_type 'variable' with its kind + scope + declared type inside
    // this row, and typedef/using rows already carry their parser type.
    //
    // The identity/hash of each symbol is computed once and kept here, because
    // the write below and the revival below must agree on the exact same value
    // for a given symbol — a second computation from a differently sliced
    // buffer is the kind of drift IDX-03 exists to exclude.
    struct SymbolKey {
        std::string qualified_name;
        std::string body_hash;
    };
    const char* scope_separator = (language == "python") ? "." : "::";
    auto symbol_key_of = [&](const std::string& scope, const std::string& name,
                             int start_line, int end_line) -> SymbolKey {
        SymbolKey key;
        key.qualified_name =
            scope.empty() ? name : scope + scope_separator + name;
        key.body_hash = content_hasher::compute_string_hash(
            file_utils::slice_lines(content, start_line, end_line));
        return key;
    };
    std::vector<SymbolKey> symbol_keys;
    symbol_keys.reserve(metadata.symbols.size());
    for (const auto& sym : metadata.symbols) {
        symbol_keys.push_back(
            symbol_key_of(sym.scope, sym.name, sym.start_line, sym.end_line));
    }

    // PAR-03: the parsed declarations join the same inventory. A declaration is
    // deduplicated against a symbol row already naming the same identity (a
    // function definition, or the variable symbol emit_declaration already
    // writes), so one name never becomes two rows; what the extra rows carry is
    // the declared type and the scope+line window, which is exactly what
    // call_resolver needs to turn a receiver NAME into a TYPE.
    struct DeclarationRow {
        parser::DeclarationInfo decl;
        SymbolKey key;
    };
    std::vector<DeclarationRow> declaration_rows;
    declaration_rows.reserve(metadata.declarations.size());
    {
        ankerl::unordered_dense::set<std::string> seen_identities;
        for (const auto& sym : metadata.symbols) {
            seen_identities.insert(scope_separator + sym.scope + "\x1f" + sym.name +
                                   "\x1f" + std::to_string(sym.start_line));
        }
        for (const auto& decl : metadata.declarations) {
            if (decl.kind == "alias") continue; // typedef/using rows already exist as symbols
            std::string identity = scope_separator + decl.scope + "\x1f" + decl.name +
                                   "\x1f" + std::to_string(decl.start_line);
            if (!seen_identities.insert(identity).second) continue;
            declaration_rows.push_back({decl, symbol_key_of(decl.scope, decl.name,
                                                            decl.start_line, decl.end_line)});
        }
    }
    PERF_VALUE("indexer.index_snapshot.declarations", metadata.declarations.size());
    PERF_VALUE("indexer.index_snapshot.declaration_rows", declaration_rows.size());

    // One write shape for every inventory row: the fact columns are written as
    // NULL when the parser did not record them (the resolver reads NULL as
    // 'unknown', never as a value).
    // A fact the parser did not record is written as SQL NULL (an absent
    // optional slot), never as an empty string or a placeholder: 'unknown' and
    // 'recorded empty' must stay two different facts for the resolver.
    auto nullable = [](const std::string& value) -> std::optional<std::string> {
        if (value.empty()) return std::nullopt;
        return value;
    };
    auto insert_symbol_row = [&](const std::string& name, const std::string& symbol_type,
                                 const std::string& signature, int start_line, int end_line,
                                 const std::string& scope, bool is_declaration,
                                 bool is_definition, bool is_exported,
                                 const SymbolKey& key, const std::string& declared_type,
                                 const std::string& base_types, const std::string& aliases_to,
                                 int arity) {
        tx.exec(
            "INSERT INTO symbols (file_id, name, symbol_type, signature, start_line, end_line, scope, is_declaration, is_definition, is_exported, content_hash_at_index, qualified_name, body_hash, declared_type, base_types, aliases_to, arity) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
            file_id, name, symbol_type, signature,
            start_line, end_line, scope,
            is_declaration ? 1 : 0,
            is_definition ? 1 : 0,
            is_exported ? 1 : 0,
            file_hash,
            key.qualified_name,
            key.body_hash,
            nullable(declared_type),
            nullable(base_types),
            nullable(aliases_to),
            arity
        );
    };

    tx.exec("DELETE FROM symbols WHERE file_id = ?", file_id);
    for (size_t i = 0; i < metadata.symbols.size(); ++i) {
        const auto& sym = metadata.symbols[i];
        std::string base_types;
        for (size_t b = 0; b < sym.base_types.size(); ++b) {
            if (b) base_types += "|";
            base_types += sym.base_types[b];
        }
        insert_symbol_row(sym.name, sym.symbol_type, sym.signature,
                          sym.start_line, sym.end_line, sym.scope,
                          sym.is_declaration, sym.is_definition, sym.is_exported,
                          symbol_keys[i], /*declared_type=*/std::string(), base_types,
                          /*aliases_to=*/std::string(),
                          // -1 = the parser did not record an arity for this row
                          // (NULL in the column); >= 0 is a declared count.
                          sym.arity);
    }

    // typedef/using symbol rows carry the recorded alias text (never followed —
    // documented PAR-03 gap), and their declared type is the alias itself.
    {
        ankerl::unordered_dense::map<std::string, std::string> alias_text;
        for (const auto& decl : metadata.declarations) {
            if (decl.kind != "alias") continue;
            alias_text[decl.scope + "\x1f" + decl.name] = decl.alias_to;
        }
        if (!alias_text.empty()) {
            for (size_t i = 0; i < metadata.symbols.size(); ++i) {
                const auto& sym = metadata.symbols[i];
                if (sym.symbol_type != "typedef" && sym.symbol_type != "using") continue;
                auto it = alias_text.find(sym.scope + "\x1f" + sym.name);
                if (it == alias_text.end()) continue;
                tx.exec(
                    "UPDATE symbols SET aliases_to = ?, declared_type = ? WHERE file_id = ? AND symbol_id = "
                    "(SELECT symbol_id FROM symbols WHERE file_id = ? AND qualified_name = ? AND symbol_type = ? LIMIT 1)",
                    it->second, it->second, file_id, file_id,
                    symbol_keys[i].qualified_name, sym.symbol_type);
            }
        }
    }

    for (const auto& row : declaration_rows) {
        const auto& decl = row.decl;
        insert_symbol_row(decl.name, "variable", decl.declared_type.empty() ? decl.name : decl.declared_type,
                          decl.start_line, decl.end_line, decl.scope,
                          /*is_declaration=*/true, /*is_definition=*/false, /*is_exported=*/false,
                          row.key, decl.declared_type, /*base_types=*/std::string(),
                          /*aliases_to=*/std::string(), /*arity=*/-9);
    }

    // SUM-01 revival: revalidate one stored summary per parsed symbol whose
    // identity AND body are byte-identical to what the stored summary was
    // written against. Runs after the insert above so the match can name the
    // fresh rows, and unconditionally, mirroring the file-level hash-driven
    // revalidation above. This is what gives the per-symbol shape of the same
    // guarantees: a reverted edit restores the summaries of the snapshots it
    // replaced; an edit confined to another function keeps (or restores) the
    // summaries of the symbols it did not change; a re-index that only cleared
    // a stale flag restores summaries a cache invalidation had marked stale
    // while the symbols they describe are still byte-identical. A symbol whose
    // body really changed matches nothing and stays invalid.
    for (size_t i = 0; i < metadata.symbols.size(); ++i) {
        const auto& sym = metadata.symbols[i];
        tx.exec(
            "UPDATE symbol_summaries SET is_valid = 1, invalidated_at = NULL "
            "WHERE file_id = ? AND symbol_key = ? AND symbol_type = ? AND body_hash = ? "
            "AND is_valid = 0",
            file_id, symbol_keys[i].qualified_name, sym.symbol_type,
            symbol_keys[i].body_hash);
    }

    // Replace dependency edges for this file
    tx.exec("DELETE FROM dependencies WHERE repo_id = ? AND source_path = ?", repo_id, file_path);
    for (const auto& dep : metadata.dependencies) {
        // Try to resolve the dependency to a real repository file so that
        // reverse lookups and transitive invalidation work.
        std::string resolved = dep;
        bool drop_edge = false;
        if (language == "python") {
            // Python's parser emits module names (for example "utils"), not
            // filesystem paths. Resolve repository-local modules before
            // persisting the edge; otherwise invalidation cannot follow an
            // import back to the file that changed. External modules remain
            // as unresolved names, as before.
            auto roots = store.query("SELECT root_path FROM repositories WHERE repo_id = ?", repo_id);
            if (!roots.empty() && !roots[0].empty()) {
                std::string module_path = dep;
                std::replace(module_path.begin(), module_path.end(), '.', '/');
                std::filesystem::path root(roots[0][0]);
                std::filesystem::path module_file = root / (module_path + ".py");
                std::filesystem::path package_file = root / module_path / "__init__.py";
                std::error_code ec;
                if (std::filesystem::is_regular_file(module_file, ec)) {
                    resolved = std::filesystem::weakly_canonical(module_file, ec).string();
                } else {
                    ec.clear();
                    if (std::filesystem::is_regular_file(package_file, ec)) {
                        resolved = std::filesystem::weakly_canonical(package_file, ec).string();
                    }
                }
            }
        }
        if (dep.find('/') != std::string::npos || dep.find('.') != std::string::npos) {
            std::error_code ec;
            std::filesystem::path candidate;
            if (dep.rfind("./", 0) == 0 || dep.rfind("../", 0) == 0) {
                candidate = std::filesystem::path(file_path).parent_path() / dep;
            } else {
                candidate = std::filesystem::path(dep);
                if (!std::filesystem::exists(candidate, ec)) {
                    candidate = std::filesystem::path(file_path).parent_path() / dep;
                }
            }
            std::filesystem::path abs = std::filesystem::weakly_canonical(candidate, ec);
            if (!ec && std::filesystem::exists(abs, ec) && std::filesystem::is_regular_file(abs, ec)) {
                resolved = abs.string();
            } else if (!ec) {
                // The include names a file the index already reconciled as
                // deleted (a tombstone, IDX-02). Storing an edge to that path
                // would resurrect a dead path as live graph knowledge for later
                // queries, so the edge is dropped instead: the dependent was
                // marked stale and re-parsed, and its records stop referencing
                // the file that is gone.
                auto dead = store.query(
                    "SELECT 1 FROM files WHERE repo_id = ? AND path = ? AND is_deleted = 1 LIMIT 1",
                    repo_id, abs.string());
                if (dead.empty()) {
                    dead = store.query(
                        "SELECT 1 FROM files WHERE repo_id = ? AND path = ? AND is_deleted = 1 LIMIT 1",
                        repo_id, candidate.string());
                }
                if (!dead.empty()) {
                    drop_edge = true;
                    PERF_COUNTER("indexer.index_snapshot.dropped_edge_to_tombstoned_file");
                }
            }
        }
        if (drop_edge) continue;
        // PAR-01: a file whose language is the declared regex fallback names
        // what it depends on with an import-style verb (its patterns match
        // import/require//use/from), never the C-family 'include'.
        const bool import_style = (language == "python" || language == "regex");
        tx.exec(
            "INSERT INTO dependencies (repo_id, source_path, target_path, dep_type, dep_direction) VALUES (?, ?, ?, ?, ?)",
            repo_id, file_path, resolved, import_style ? "import" : "include", "out"
        );
    }

    // Replace symbol-level dependency edges (call graph) for this file
    tx.exec("DELETE FROM dependencies WHERE repo_id = ? AND source_path = ? AND dep_type = 'call'", repo_id, file_path);
    int edges_with_arity = 0;
    for (const auto& sd : metadata.symbol_deps) {
        // PAR-02: the bare tail (target_symbol) stays the matching identity;
        // the call-site spelling and receiver ride alongside so a query can
        // tell 'objectA.execute' from 'objectB.execute'. PAR-03 adds line,
        // arity and receiver_kind. Syntax only — no type or overload
        // resolution is claimed (or possible) here: call_resolver turns these
        // facts into labelled states at query time, and an edge whose facts
        // are missing (regex fallback, legacy parser) stays spelling-only.
        if (sd.arg_count >= 0) ++edges_with_arity;
        tx.exec(
            "INSERT INTO dependencies (repo_id, source_path, target_path, source_symbol, target_symbol, dep_type, dep_direction, "
            "target_qualified_symbol, receiver_symbol, call_kind, call_line, arg_count, receiver_kind) "
            "VALUES (?, ?, ?, ?, ?, 'call', 'out', ?, ?, ?, ?, ?, ?)",
            repo_id, file_path, file_path, sd.caller, sd.callee,
            sd.callee_qualified, nullable(sd.receiver), nullable(sd.call_kind),
            sd.line,
            // NULL for an unrecorded arity (fallback/legacy); 0 is a real fact:
            // f() really has zero written arguments.
            sd.arg_count < 0 ? std::optional<std::string>()
                             : std::make_optional(std::to_string(sd.arg_count)),
            nullable(sd.receiver_kind)
        );
    }
    PERF_VALUE("indexer.index_snapshot.call_edges_with_arity", edges_with_arity);

    // Update indexing state. Indexing one file is a PARTIAL operation: it
    // must not present the repository as fully indexed (IDX-01). The status
    // stays 'partial' until a completed index_repository() scan records a
    // coverage snapshot (full_index_covered); once such a snapshot exists the
    // scan status is preserved and only the tracked-record count is refreshed.
    //
    // FS-01 (measured): files_indexed used to be recomputed here with
    //   (SELECT COUNT(*) FROM files WHERE repo_id = ? AND is_deleted = 0)
    // TWICE per indexed file — once seeding the VALUES, once in the
    // ON CONFLICT branch. That count scans the whole repository's table, so a
    // full re-index re-scanned it once per file: O(N^2). Measured on the
    // 5k-file fixture it was 6700ms of 8352ms total SQL time (80%), and the
    // cold scan's cost per file roughly DOUBLED every time the fixture
    // doubled (478us/file at 1k, 730 at 2k, 1250 at 4k).
    //
    // The per-file COUNT is simply dropped. No incremental counter replaces
    // it, deliberately:
    //
    //   - Nothing consumes a per-file count. repo_coverage() derives
    //     files_indexed from its own tracked_files() set (cov.files_indexed =
    //     tracked.size()) and validates the scan's snapshot from
    //     full_index_covered, which only a completed full scan writes. The
    //     'file_coverage' resource and the index_status action read that
    //     snapshot, not this column.
    //   - Every cheap alternative needs the same fact 'did this write create
    //     or resurrect a live row', and the cheap ways to get it are not
    //     sound here. files.is_deleted cannot answer it: the write above has
    //     already cleared is_deleted. sqlite's changes() is connection-global
    //     rather than per-statement, and dozens of symbols/dependencies writes
    //     sit between those statements and this point, so reading it here would
    //     classify some other write. A +1/-1 running counter would drift
    //     silently across fault-injected rollbacks and partial failures.
    //
    // So this write keeps the part that is a per-file fact (when did we last
    // touch this repository, and is it still only partially indexed) and
    // leaves files_indexed to the scans that actually count. Inserting no
    // value means a fresh row starts at the column DEFAULT 0 and an existing
    // row keeps its last scanned value until the next snapshot.
    tx.exec(
        "INSERT INTO indexing_state (repo_id, last_incremental_at, status) "
        "VALUES (?, datetime('now'), 'partial') "
        "ON CONFLICT(repo_id) DO UPDATE SET "
        "last_incremental_at = datetime('now'), "
        "status = CASE WHEN indexing_state.full_index_covered IS NULL THEN 'partial' ELSE indexing_state.status END",
        repo_id
    );

    // commit() refuses when any exec() above failed, which is the guarantee
    // DB-01 is about: a failed symbols INSERT used to be followed by a COMMIT
    // anyway. On a refused commit nothing was applied (the scope is cancelled),
    // so the report must not claim the dependents were invalidated either.
    if (!tx.commit()) {
        report.error = tx.error();
        std::cerr << "ai-tools: file update rolled back (" << file_path
                  << "): " << report.error << "\n";
        report.dependents.clear();
        report.propagated = false;
        return report;
    }

    report.indexed = true;
    return report;
}

UpdateReport index_snapshot(knowledge_store::KnowledgeStore& store, const std::string& file_path,
                            const std::string& repo_id, const std::string& content,
                            bool force_propagate) {
    return index_snapshot_impl(store, file_path, repo_id, content, nullptr, nullptr,
                               force_propagate);
}

UpdateReport index_file(knowledge_store::KnowledgeStore& store, const std::string& file_path, const std::string& repo_id) {
    PERF_SCOPE("indexer.index_file");
    // Read-once wrapper over index_snapshot: the file is opened a single time
    // and the buffer read here is the one hashed and parsed (IDX-03). The
    // extension gate is applied before reading so files the index cannot
    // handle are never read from disk.
    //
    // index_snapshot owns the propagation, so this entry point is safe for a
    // file with dependents: whoever detects the change (single-file index
    // tool, self-heal on a query, a summary write) gets the same invalidation
    // the edit tool has always had (DEP-03).
    std::string ext = path_utils::get_extension(file_path);
    std::string language = parser::get_language_from_extension(ext);

    if (language == "unknown") {
        PERF_COUNTER("indexer.index_file.skipped_unknown");
        UpdateReport report;
        report.skipped_language = true;
        return report; // Skip unknown file types
    }

    std::string content;
    if (!parser::detail::read_file_content(file_path, content)) {
        PERF_COUNTER("indexer.index_file.unreadable");
        UpdateReport report;
        report.unreadable = true;
        return report; // Unreadable file
    }

    return index_snapshot(store, file_path, repo_id, content);
}

bool has_dependents(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                    const std::string& file_path) {
    // Diagnostic only: it answers whether re-indexing only file_path would
    // leave somebody's cached knowledge stale, without writing anything. It
    // delegates to the same traversal index_snapshot() invalidates with, so
    // the question and the propagation can never disagree (the previous copy
    // of this BFS in index_file's neighbourhood was a second implementation
    // of the same walk).
    bool truncated = false;
    return !cache_manager::collect_dependents(store, file_path, repo_id, truncated).empty();
}

std::vector<std::string> index_dependent_chain(knowledge_store::KnowledgeStore& store,
                                                const std::string& file_path, const std::string& repo_id) {
    PERF_SCOPE("indexer.index_dependent_chain");
    // Reconcile one file AND everything derived from it, even when its content
    // hash is unchanged: a dependent can be stale while this file's bytes are
    // not (the staleness came from a deleted file, from an invalidation pass,
    // or from a previous scan), and this is the entry point used to bring the
    // chain back. index_snapshot does the whole job in one transaction: it
    // collects the transitive dependents while the edges are still in place
    // (DEP-01), drops their symbols/summaries, marks them stale, and rebuilds
    // this file's knowledge and edges from a single fresh read (IDX-03). It
    // also revives a stored summary when the exact previous snapshot
    // reappears, preserving the self-heal semantics callers relied on.
    std::string content;
    if (!parser::detail::read_file_content(file_path, content)) {
        PERF_COUNTER("indexer.index_dependent_chain.unreadable");
        return {};
    }

    auto report = index_snapshot(store, file_path, repo_id, content, /*force_propagate=*/true);
    return report.dependents;
}

FullScanResult index_repository(knowledge_store::KnowledgeStore& store, const std::string& repo_id) {
    PERF_SCOPE("indexer.index_repository");
    FullScanResult scan_result;

    auto fail = [&](const std::string& reason) {
        // An incomplete scan must never leave the index claiming full
        // coverage: record the failure and drop the coverage snapshot.
        // (DB-01) The record itself is verified: if even the failure write
        // fails, the error is surfaced, because an unrecorded failure would
        // let a later query trust a coverage snapshot this scan invalidated.
        if (store.execute(
                "INSERT INTO indexing_state (repo_id, status, last_error) VALUES (?, 'failed', ?) "
                "ON CONFLICT(repo_id) DO UPDATE SET status = 'failed', last_error = ?, "
                "full_index_covered = NULL, coverage_computed_at = NULL",
                repo_id, reason, reason) != SQLITE_OK) {
            std::cerr << "ai-tools: cannot record scan failure (" << repo_id << "): "
                      << store.get_error() << "\n";
        }
        scan_result.ok = false;
        scan_result.error = reason;
        std::cerr << "ai-tools: repository scan failed (" << repo_id << "): " << reason << "\n";
        return scan_result;
    };

    // Get repository root
    auto rows = store.query("SELECT root_path FROM repositories WHERE repo_id = ?", repo_id);
    if (rows.empty()) return fail("repository not found");

    const std::string& root_path = rows[0][0];

    // Discover every indexable file under the repository. The walk is the
    // discovery step of a full scan: unbounded, because the coverage snapshot
    // written below has to describe the whole repository.
    RepoScan disk = scan_indexable_files(root_path, -1);
    if (!disk.ok) return fail("cannot walk repository: " + root_path);

    scan_result.files_total = static_cast<int>(disk.files.size());

    // Reconciliation set (IDX-02): live records for files that no longer exist
    // on disk.
    std::vector<std::string> gone = disappeared_files(store, repo_id, disk.files);
    if (!gone.empty()) {
        // Dependent stale-marking and tombstone writes are ONE verified
        // transaction (mark_dependents first, while the edges recorded by the
        // previous scan are still there to identify them; reconcile_deleted_files
        // owns that ordering). Running reconciliation before the incremental
        // re-index below matters: a re-parsed dependent that still includes the
        // deleted path must see it as reconciled (and drop the edge), not
        // re-record it as live knowledge.
        ReconcileOutcome rec = reconcile_deleted_files(store, repo_id, gone);
        if (!rec.ok) return fail("deleted-file reconciliation failed: " + rec.error);
        scan_result.dependents_invalidated = rec.dependents_marked;
        scan_result.files_reconciled = rec.tombstoned;
    }

    // Incremental: unchanged files are never reprocessed. The dependents of the
    // deleted files just became 'changed' (they are marked stale), so they are
    // re-parsed here against the repository as it is now.
    //
    // Read budget per file (IDX-03): 0 filesystem reads for a file the DB
    // comparison proves fresh against a verification stamp we already trust,
    // exactly 1 read plus hash for a file that needs re-indexing.
    // needs_indexing hands back the hash it computed from the bytes on disk;
    // the buffer read next must hash to it, or the file moved under the scan
    // — retry the read once, bounded. Whatever buffer ends up being indexed,
    // its hash and its symbols derive from the same snapshot: the retry only
    // reduces the chance of storing a version already superseded.
    //
    // IDX-04: a skipped-as-unchanged record is not left untouched. The hash
    // comparison just proved the bytes on disk are the bytes the index
    // derived its knowledge from, so the fact has to be recorded: the record
    // is stamped with the instant of THIS verification. Without the stamp, a
    // skipped record keeps the timestamp of an older scan, and the coverage
    // revalidation right below would read 'file written after it was indexed'
    // forever — a claim no incremental scan could ever satisfy.
    //
    // The stamp is written here, at the verification moment, and never as a
    // batch at the end of the scan: an end-of-scan stamp would be later than
    // files edited in the middle of the scan and would certify those edits as
    // verified content, which is the opposite of what it must prove.
    //
    // pending_dependents collects what each re-indexed file invalidated
    // (DEP-03); refreshed makes sure the stabilization pass re-parses any
    // given record at most once.
    std::unordered_set<std::string> pending_dependents;
    std::unordered_set<std::string> refreshed;
    int per_file_lookup_calls = 0;
    int per_file_stamp_writes = 0;

    // Chunked pipeline: prefetch the chunk's records in ONE query, run the
    // read/hash/compare/parse stage on the worker pool, then write serially.
    // Chunk size bounds the prefetch parameter count and keeps the write
    // stage's transactions short; AI_TOOLS_INDEX_BATCH_FILES overrides it.
    int batch_size = 512;
    if (const char* env = std::getenv("AI_TOOLS_INDEX_BATCH_FILES")) {
        char* end = nullptr;
        const long value = std::strtol(env, &end, 10);
        if (end != env && value > 0) batch_size = static_cast<int>(std::min(value, 900L));
    }
    worker_pool::Pool pool; // AI_TOOLS_INDEX_WORKERS; 0 = inline, identical results

    std::unordered_map<std::string, StoredRecord> chunk_records;
    for (size_t base = 0; base < disk.files.size(); base += static_cast<size_t>(batch_size)) {
        const size_t end = std::min(disk.files.size(), base + static_cast<size_t>(batch_size));
        const std::vector<std::string> chunk(disk.files.begin() + static_cast<long>(base),
                                            disk.files.begin() + static_cast<long>(end));

        // Stage 1: one indexed SELECT for the whole chunk (the per-file
        // needs_indexing lookup, hoisted out of the loop).
        if (!prefetch_chunk_records(store, repo_id, chunk, chunk_records))
            return fail("index chunk record prefetch failed: " + store.get_error());
        per_file_lookup_calls += static_cast<int>(chunk.size());

        // Stage 2: the CPU-bound work, in parallel. Each task writes only its
        // own result slot, so no lock protects the vector.
        std::vector<ChunkFileResult> results(chunk.size());
        ChunkWorkCtx work{&chunk, &chunk_records, results.data()};
        pool.run(chunk_work_task, &work, static_cast<int>(chunk.size()));

        // Stage 3: serial writes inside one transaction per chunk. The
        // index_snapshot transactions become SAVEPOINTs, so each file keeps
        // its local rollback boundary while the chunk commits only once.
        knowledge_store::KnowledgeStore::Transaction chunk_tx(store, "index_chunk");
        if (chunk_tx.begin_failed()) return fail("cannot start index chunk: " + chunk_tx.error());
        for (size_t i = 0; i < chunk.size(); ++i) {
            ChunkFileResult& result = results[i];
            const std::string& path = chunk[i];

            switch (result.verdict) {
                case ChunkFileResult::Verdict::unreadable:
                    // The file disappeared or became unreadable between the
                    // walk and this read; the next full scan's reconciliation
                    // (IDX-02) handles the tombstone. Skipping keeps the index
                    // consistent rather than half-writing a file that is gone.
                    PERF_COUNTER("indexer.index_repository.unreadable");
                    continue;
                case ChunkFileResult::Verdict::unchanged:
                    PERF_COUNTER("indexer.index_repository.unchanged_skipped");
                    if (store.execute(
                            "UPDATE files SET content_verified_at = ? "
                            "WHERE repo_id = ? AND path = ? AND is_deleted = 0",
                            result.verify_stamp, repo_id, path) != SQLITE_OK) {
                        chunk_tx.rollback();
                        return fail("content verification stamping failed: " + store.get_error());
                    }
                    ++per_file_stamp_writes;
                    scan_result.files_verified++;
                    continue;
                case ChunkFileResult::Verdict::changed:
                    break; // falls through to the snapshot below
                case ChunkFileResult::Verdict::skipped:
                    continue; // no parser owns this extension (unreachable here)
            }

            auto report = index_snapshot_impl(store, path, repo_id, result.content,
                                              &result.disk_hash, &result.metadata,
                                              /*force_propagate=*/false);
            result.content.clear(); // release the snapshot buffer
            if (!report.indexed) {
                chunk_tx.rollback();
                return fail("file update failed for " + path + ": " + report.error);
            }
            scan_result.files_refreshed++;
            // DEP-03: re-indexing a changed file inside the scan propagates
            // through the same transaction the snapshot was written in, so a
            // header refreshed here never leaves its includers holding symbols
            // derived from the superseded version.
            scan_result.dependents_invalidated += static_cast<int>(report.dependents.size());
            for (const auto& dependent : report.dependents) pending_dependents.insert(dependent);
        }
        if (!chunk_tx.commit())
            return fail("index chunk commit failed: " + chunk_tx.error());
    }

    // FS-01 baseline: the per-file cost of a full scan.
    //
    // index_repository() touches every file in one loop, and each visit costs
    // at minimum one indexed SELECT (the needs_indexing lookup) plus, for the
    // files the lookup proves fresh, one UPDATE inside its own implicit
    // transaction. Those writes are exactly what a group-transaction pass
    // would batch, so they need their own number: a scope over the whole loop
    // cannot separate "the walk" from "the per-file traffic", which is the
    // difference between "prune the walk" and "batch the writes".
    //
    // Counted here, not re-emitted as probes: scan_result.files_verified and
    // files_refreshed are already reported below as PERF_VALUE totals. What is
    // new is the per-visit traffic the caller cannot see from those.
    PERF_VALUE("indexer.index_repository.loop_iterations", per_file_lookup_calls);
    PERF_VALUE("indexer.index_repository.stamp_writes", per_file_stamp_writes);

    // DEP-03 stabilization pass. The walk above visits files in directory
    // order, so a dependent can be visited BEFORE the file it includes: the
    // dependent is then refreshed from its own current bytes and only later
    // invalidated by the include that changed. index_snapshot propagates
    // correctly in both directions, but the invalidation has to be settled
    // before the scan certifies full coverage, otherwise the scan would
    // record a coverage snapshot while records it just marked stale are
    // still unrefreshed — the shape that made repo-level queries rescan
    // forever. Re-parse everything the propagation touched, following the
    // chain until nothing is left; bounded so a pathological graph cannot
    // make one scan spin.
    std::deque<std::string> queue(pending_dependents.begin(), pending_dependents.end());
    while (!queue.empty() && scan_result.stabilization_passes < kMaxStabilizationPasses) {
        std::vector<std::string> round(queue.begin(), queue.end());
        queue.clear();
        scan_result.stabilization_passes++;

        std::vector<std::string> refresh_paths;
        for (const std::string& candidate : round) {
            std::string record = stale_dependent_to_refresh(store, repo_id, candidate);
            if (!record.empty()) refresh_paths.push_back(std::move(record));
        }
        if (refresh_paths.empty()) continue;

        std::unordered_map<std::string, StoredRecord> stale_records;
        stale_records.reserve(refresh_paths.size());
        for (const auto& path : refresh_paths) {
            StoredRecord record;
            record.found = true;
            record.marked_stale = true;
            stale_records.emplace(path, std::move(record));
        }
        std::vector<ChunkFileResult> results(refresh_paths.size());
        ChunkWorkCtx work{&refresh_paths, &stale_records, results.data()};
        pool.run(chunk_work_task, &work, static_cast<int>(refresh_paths.size()));

        knowledge_store::KnowledgeStore::Transaction round_tx(store, "stabilization_round");
        if (round_tx.begin_failed())
            return fail("cannot start dependent refresh round: " + round_tx.error());
        for (size_t i = 0; i < refresh_paths.size(); ++i) {
            ChunkFileResult& result = results[i];
            const std::string& record = refresh_paths[i];
            if (result.verdict == ChunkFileResult::Verdict::unreadable) {
                PERF_COUNTER("indexer.index_repository.stabilization_unreadable");
                continue; // reconciliation (IDX-02) owns a file that vanished
            }
            auto report = index_snapshot_impl(store, record, repo_id, result.content,
                                              &result.disk_hash, &result.metadata,
                                              /*force_propagate=*/false);
            if (!report.indexed) {
                round_tx.rollback();
                return fail("dependent refresh failed for " + record + ": " + report.error);
            }
            scan_result.dependents_refreshed++;
            scan_result.dependents_invalidated += static_cast<int>(report.dependents.size());
            for (const auto& dependent : report.dependents) {
                if (refreshed.insert(dependent).second) queue.push_back(dependent);
            }
        }
        if (!round_tx.commit())
            return fail("dependent refresh round commit failed: " + round_tx.error());
    }
    if (!queue.empty()) {
        // The bound was reached with work still pending: leave the records
        // stale rather than certify a coverage the scan did not settle.
        // repo_coverage() reports full_stale and the next scan continues.
        PERF_COUNTER("indexer.index_repository.stabilization_truncated");
        std::cerr << "ai-tools: dependent stabilization stopped after "
                  << scan_result.stabilization_passes << " passes (" << queue.size()
                  << " dependents left stale, repo " << repo_id << ")\n";
    }

    PERF_VALUE("indexer.index_repository.walked", scan_result.files_total);
    PERF_VALUE("indexer.index_repository.indexed", scan_result.files_refreshed);
    PERF_VALUE("indexer.index_repository.dependents_refreshed", scan_result.dependents_refreshed);
    PERF_VALUE("indexer.index_repository.stabilization_passes", scan_result.stabilization_passes);

    // Record the coverage snapshot this scan just certified. From now on a
    // repo-level query may treat the index as complete, and only for the file
    // count measured here (repo_coverage validates it again before use).
    //
    // DB-01: this write IS the certification, so it must not be fire-and-forget.
    // If it fails, the scan did not record coverage, and reporting ok=true would
    // let the next query read results from an uncertified index. Verify it and
    // fail the scan instead: the re-indexed files stay in the database (each was
    // its own committed transaction) but no 'full' claim exists, so
    // repo_coverage() reports partial and a later scan certifies properly.
    int covered = tracked_count(store, repo_id);
    knowledge_store::KnowledgeStore::Transaction state_tx(store, "index_repository_state");
    if (state_tx.begin_failed()) {
        return fail("cannot record scan coverage: " + state_tx.error());
    }
    state_tx.exec(
        "INSERT INTO indexing_state (repo_id, last_full_index_at, status, files_indexed, files_total, "
        "full_index_covered, coverage_computed_at, last_error) "
        "VALUES (?, datetime('now'), 'full', ?, ?, ?, datetime('now'), NULL) "
        "ON CONFLICT(repo_id) DO UPDATE SET last_full_index_at = datetime('now'), status = 'full', "
        "files_indexed = ?, files_total = ?, full_index_covered = ?, coverage_computed_at = datetime('now'), "
        "last_error = NULL",
        repo_id, covered, scan_result.files_total, covered, covered, scan_result.files_total, covered);
    if (!state_tx.commit()) {
        return fail("cannot record scan coverage: " + state_tx.error());
    }

    scan_result.ok = true;
    return scan_result;
}

}
