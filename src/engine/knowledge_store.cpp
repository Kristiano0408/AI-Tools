#include "knowledge_store.h"
#include "../utils/perf_metrics.h"
#include <atomic>
#include <iostream>
#include <sstream>
#include <iomanip>

namespace knowledge_store {

namespace {

// Translate an sqlite3 failure into a message that can never be empty: an
// empty error_ is what let a rolled-back or failed batch read as "it probably
// worked" (DB-01).
std::string failure_text(const std::string& recorded, const char* fallback) {
    return recorded.empty() ? std::string(fallback) : recorded;
}

#ifdef AI_TOOLS_DEBUG
// Compact probe key for a SQL statement: first keyword + a short prefix of the
// rest, so per-statement timings group meaningfully in the perf table.
std::string sql_probe_key(const std::string& tag, const std::string& sql) {
    std::string key = tag + " ";
    size_t i = 0;
    while (i < sql.size() && sql[i] == ' ') i++;
    size_t kw_end = i;
    while (kw_end < sql.size() && sql[kw_end] != ' ' && sql[kw_end] != '(') kw_end++;
    key.append(sql, i, kw_end - i);
    key.push_back(' ');
    size_t start = kw_end;
    while (start < sql.size() && sql[start] == ' ') start++;
    key.append(sql, start, std::min(size_t(48), sql.size() - start));
    return key;
}
#endif

} // namespace

KnowledgeStore::KnowledgeStore() : db_(nullptr) {}

KnowledgeStore::~KnowledgeStore() {
    close();
}

// Move: take the connection and the prepared-statement cache; leave the
// source closed so its destructor has nothing to finalize.
KnowledgeStore::KnowledgeStore(KnowledgeStore&& other) noexcept
    : db_(other.db_),
      error_(std::move(other.error_)),
      stmt_cache_(std::move(other.stmt_cache_)),
      tx_names_(std::move(other.tx_names_)),
      fault_substring_(std::move(other.fault_substring_)),
      fault_rc_(other.fault_rc_),
      fault_hits_(other.fault_hits_),
    last_query_failed_(other.last_query_failed_),
    supports_fts_trigram_(other.supports_fts_trigram_) {
    other.db_ = nullptr;
    other.error_.clear();
    other.fault_rc_ = SQLITE_OK;
    other.fault_hits_ = 0;
    other.last_query_failed_ = false;
    other.supports_fts_trigram_ = false;
}

KnowledgeStore& KnowledgeStore::operator=(KnowledgeStore&& other) noexcept {
    if (this != &other) {
        close(); // release whatever this store already holds
        db_ = other.db_;
        error_ = std::move(other.error_);
        stmt_cache_ = std::move(other.stmt_cache_);
        tx_names_ = std::move(other.tx_names_);
        fault_substring_ = std::move(other.fault_substring_);
        fault_rc_ = other.fault_rc_;
        fault_hits_ = other.fault_hits_;
        last_query_failed_ = other.last_query_failed_;
        supports_fts_trigram_ = other.supports_fts_trigram_;
        other.db_ = nullptr;
        other.error_.clear();
        other.fault_rc_ = SQLITE_OK;
        other.fault_hits_ = 0;
        other.last_query_failed_ = false;
        other.supports_fts_trigram_ = false;
    }
    return *this;
}

bool KnowledgeStore::open(const std::string& db_path) {
    PERF_SCOPE("knowledge_store.open");
    PERF_COUNTER("knowledge_store.open.calls");
    if (db_) return true;
    
    int rc = sqlite3_open(db_path.c_str(), &db_);
    if (rc != SQLITE_OK) {
        error_ = sqlite3_errmsg(db_);
        return false;
    }
    
    // Enable WAL mode for better concurrency.
    //
    // DB-01: these PRAGMAs ARE the consistency contract every later
    // transaction relies on (WAL, the busy timeout that lets concurrent
    // writers wait instead of failing, and the pragma that makes the schema's
    // FOREIGN KEY declarations actually enforced). Silently ignoring a failure
    // here used to let the store open claiming protections it does not have,
    // so each result is checked and a failure aborts the open.
    // statement_ok() because a PRAGMA that answers (journal_mode=WAL returns a
    // result row) succeeds with SQLITE_ROW, not SQLITE_OK.
    bool configured = statement_ok(execute("PRAGMA journal_mode=WAL;")) &&
                      statement_ok(execute("PRAGMA busy_timeout=5000;")) &&
                      statement_ok(execute("PRAGMA foreign_keys=ON;"));
    if (!configured) {
        if (error_.empty()) error_ = "database configuration failed";
        close();
        return false;
    }

    // Performance pragmas (safe to ignore on failure — they tune, not protect):
    // synchronous=NORMAL is the recommended setting under WAL (durability is
    // still guaranteed by SQLite; only a power-loss tail can be lost), and
    // temp_store=MEMORY keeps sorter/temp pages off disk during the batched
    // writes of the parallel scan. Unlike the three above, a failure here is
    // not a broken contract, so the open still succeeds and the result is
    // deliberately discarded (the statement is checked, not ignored: a failed
    // PRAGMA leaves the connection at its default, which is still correct).
    (void)execute("PRAGMA synchronous=NORMAL;");
    (void)execute("PRAGMA temp_store=MEMORY;");

    return init_schema();
}

void KnowledgeStore::close() {
    if (db_) {
        for (auto& [sql, stmt] : stmt_cache_) {
            sqlite3_finalize(stmt);
        }
        stmt_cache_.clear();
        // A never-committed transaction cannot outlive its connection, and a
        // fault must never leak from one opened database into the next.
        tx_names_.clear();
        supports_fts_trigram_ = false;
        clear_sql_fault();
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

// ---- nested transactions (BEGIN at depth 0, SAVEPOINT beyond that) ----
//
// DB-01: this is what makes composition safe. index_repository() opens one
// transaction per file re-indexing; a scan also runs a deleted-file
// reconciliation. Without a depth counter the nested shape either fails with
// 'cannot start a transaction within a transaction' — turning a valid
// operation into a scan failure — or, worse, the inner scope issues COMMIT and
// commits the OUTER scope's half-written work. A savepoint gives each scope its
// own rollback boundary inside the enclosing transaction, so a failing inner
// unit is cancelled without discarding or committing the outer one.
std::string KnowledgeStore::next_savepoint_name() {
    static std::atomic<int> counter{0};
    return "ai_tools_tx_" + std::to_string(counter.fetch_add(1, std::memory_order_relaxed) + 1);
}

int KnowledgeStore::tx_begin(const char* name) {
    if (!db_) {
        error_ = "cannot start a transaction: database is closed";
        return SQLITE_ERROR;
    }
    // The savepoint label is independent of the optional diagnostic name; the
    // caller's label only documents which unit opened the scope.
    std::string label = tx_names_.empty() ? std::string() : next_savepoint_name();
    int rc = label.empty()
                 ? execute("BEGIN;")
                 : execute("SAVEPOINT " + label + ";");
    if (rc != SQLITE_OK) {
        error_ = failure_text(error_, "cannot start transaction");
        return rc;
    }
    tx_names_.push_back(label);
    (void)name;
    return SQLITE_OK;
}

int KnowledgeStore::tx_commit() {
    if (tx_names_.empty()) {
        if (error_.empty()) error_ = "cannot commit: no transaction is open";
        return SQLITE_ERROR;
    }
    const std::string label = tx_names_.back();
    int rc = label.empty() ? execute("COMMIT;")
                           : execute("RELEASE SAVEPOINT " + label + ";");
    if (rc != SQLITE_OK) {
        error_ = failure_text(error_, label.empty() ? "commit failed"
                                                    : "savepoint release failed");
        // The scope's writes must not survive a failed commit: cancel this
        // level (or, for the BEGIN level, the whole transaction) before the
        // Transaction reports the failure.
        if (!label.empty()) {
            int undone = execute("ROLLBACK TO SAVEPOINT " + label + ";");
            if (undone != SQLITE_OK) error_ = failure_text(error_, "rollback failed");
        } else {
            int undone = execute("ROLLBACK;");
            if (undone == SQLITE_OK) tx_names_.clear();
        }
        return rc;
    }
    tx_names_.pop_back();
    return SQLITE_OK;
}

int KnowledgeStore::tx_rollback() {
    if (tx_names_.empty()) {
        if (!error_.empty()) error_ = failure_text(error_, "rollback with no transaction open");
        return SQLITE_OK; // nothing to undo: not a failure
    }
    const std::string label = tx_names_.back();
    // A savepoint rollback is scoped to its own unit: the enclosing transaction
    // (and its savepoint) stays open, so an inner write failure does not
    // destroy work the outer scope already committed-to-be.
    int rc = label.empty() ? execute("ROLLBACK;")
                           : execute("ROLLBACK TO SAVEPOINT " + label + ";");
    if (rc != SQLITE_OK) {
        error_ = failure_text(error_, "rollback failed");
        tx_names_.clear(); // the transaction is unusable: drop the whole scope record
        return rc;
    }
    tx_names_.pop_back();
    return SQLITE_OK;
}

// ---- deterministic fault injection (test hook; zero cost when unset) ----
//
// The regression test for DB-01 has to break a transaction at a chosen
// statement — for example the INSERT that writes the new symbols — and prove
// the whole batch was cancelled. Forcing that from the outside (dropping a
// table, holding an exclusive lock) either targets the wrong statement or is
// slow and flaky. This hook injects the failure at the exact statement:
// execute() reports the configured error for the targeted SQL instead of
// running it, which is what a test of the ERROR PATH needs (the write never
// happens, exactly as if SQLite had failed on it). Inert whenever unset, so
// production behaviour and cost are unchanged.
void KnowledgeStore::set_sql_fault(const std::string& sql_substring, int rc, int max_hits) {
    if (sql_substring.empty() || max_hits <= 0 || rc == SQLITE_OK) return;
    fault_substring_ = sql_substring;
    fault_rc_ = rc;
    fault_hits_ = max_hits;
}

void KnowledgeStore::clear_sql_fault() {
    fault_substring_.clear();
    fault_rc_ = SQLITE_OK;
    fault_hits_ = 0;
}

// True when this statement is the configured fault target and a hit is left.
// Consumes the hit budget so a limited fault breaks exactly one statement —
// the statement the test aims at — and the rest of the run is normal.
bool KnowledgeStore::consume_sql_fault(const std::string& sql) {
    if (fault_hits_ <= 0 || fault_substring_.empty()) return false;
    if (sql.find(fault_substring_) == std::string::npos) return false;
    fault_hits_--;
    PERF_COUNTER("knowledge_store.sql_fault.injected");
    return true;
}

// ---- Transaction (DB-01) ----

KnowledgeStore::Transaction::Transaction(KnowledgeStore& store, const char* name)
    : store_(store), lock_(store.mutex_) {
    // The scope holds the store's recursive mutex across BEGIN..COMMIT:
    // concurrent statements on the same connection (parallel tool dispatch)
    // wait instead of interleaving with this scope's writes, while this
    // thread can re-enter for statements and nested savepoint scopes.
    int rc = store_.tx_begin(name);
    if (rc == SQLITE_OK) {
        open_ = true;
        return;
    }
    begin_failed_ = true;
    error_ = store_.get_error();
    if (error_.empty()) error_ = "cannot start transaction";
    std::cerr << "ai-tools: cannot start transaction: " << error_ << "\n";
    lock_.unlock();
}

KnowledgeStore::Transaction::~Transaction() {
    // The safety net this class exists for: a scope left without commit —
    // whether by an early return, a failure path, or a plain fallthrough —
    // cancels its writes instead of leaving them open on the connection, where
    // the next unrelated write would silently join them. lock_ is released
    // automatically afterward (only if still owned, so a failed BEGIN never
    // double-unlocks).
    if (open_) rollback();
}

// PAR-03: parameter accumulation for the variadic execute()/exec() forms. An
// empty optional is kept as an absent slot (bind_params turns it into SQL
// NULL); every other argument becomes a text value, exactly like to_param did.
void KnowledgeStore::accumulate(ParamList& list, const std::string& value) {
    list.push_back(value);
}

void KnowledgeStore::accumulate(ParamList& list, const char* value) {
    list.push_back(std::string(value));
}

void KnowledgeStore::accumulate(ParamList& list, const std::optional<std::string>& value) {
    list.push_back(value);
}

// One bind loop for every write: text when the slot holds a value, SQL NULL
// when it is deliberately absent. This is the single place the NULL rule lives.
int KnowledgeStore::bind_params(sqlite3_stmt* stmt, const ParamList& params) {
    for (size_t i = 0; i < params.size(); i++) {
        int rc;
        if (params[i].has_value()) {
            rc = sqlite3_bind_text(stmt, static_cast<int>(i + 1),
                                   params[i]->c_str(), -1, SQLITE_STATIC);
        } else {
            rc = sqlite3_bind_null(stmt, static_cast<int>(i + 1));
        }
        if (rc != SQLITE_OK) {
            error_ = sqlite3_errmsg(db_);
            sqlite3_reset(stmt);
            return rc;
        }
    }
    return SQLITE_OK;
}

int KnowledgeStore::execute_list(const std::string& sql, const ParamList& params) {
    // The whole prepare/bind/step/reset cycle runs under the store's recursive
    // mutex: one connection stays safe when the server dispatches tool calls
    // in parallel, and a Transaction on the same thread may re-enter.
    std::lock_guard<std::recursive_mutex> guard(mutex_);
    if (!db_) return SQLITE_ERROR;

#ifdef AI_TOOLS_DEBUG
    PERF_SCOPE(sql_probe_key("sql.execute", sql));
    PERF_COUNTER("sql.execute.total");
#endif
    if (consume_sql_fault(sql)) {
        error_ = sqlite3_errstr(fault_rc_);
        return fault_rc_;
    }

    sqlite3_stmt* stmt = prepare_cached(sql);
    if (!stmt) return SQLITE_ERROR;

    int bind_result = bind_params(stmt, params);
    if (bind_result != SQLITE_OK) return bind_result;

    int rc = sqlite3_step(stmt);
    int result = (rc == SQLITE_ROW) ? SQLITE_ROW : SQLITE_OK;
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        error_ = sqlite3_errmsg(db_);
    }

    sqlite3_reset(stmt);
    return result;
}

int KnowledgeStore::Transaction::exec(const std::string& sql, const std::vector<std::string>& params) {
    if (!open_) return SQLITE_ERROR; // the BEGIN failed: this scope is inert
    // A poisoned scope keeps running its statements — sqlite3 does not stop a
    // transaction by itself — because only commit() is refused. Statements may
    // also legitimately fail when the transaction is already poisoned, so the
    // FIRST failure is what gets recorded as this scope's cause (the one that
    // made the batch uncommittable), not the last incidental one.
    int rc = store_.execute(sql, params);
    if (!KnowledgeStore::statement_ok(rc)) {
        poisoned_ = true;
        if (error_.empty()) {
            error_ = store_.get_error();
            if (error_.empty()) {
                std::string head = sql.substr(0, sql.find(' '));
                error_ = "statement failed: " + (head.empty() ? "sql" : head);
            }
        }
    }
    return rc;
}

int KnowledgeStore::Transaction::exec_list(const std::string& sql, const ParamList& params) {
    if (!open_) return SQLITE_ERROR; // inert scope, same rule as exec()
    int rc = store_.execute_list(sql, params);
    if (!KnowledgeStore::statement_ok(rc)) {
        poisoned_ = true;
        if (error_.empty()) {
            error_ = store_.get_error();
            if (error_.empty()) {
                std::string head = sql.substr(0, sql.find(' '));
                error_ = "statement failed: " + (head.empty() ? "sql" : head);
            }
        }
    }
    return rc;
}

bool KnowledgeStore::Transaction::commit() {
    if (!open_) return false;
    // The core guarantee of DB-01: a batch whose statements were not all
    // verified used to be committed anyway, so an 'indexed' claim could
    // describe knowledge that was never written. A poisoned scope cannot
    // commit; its writes are cancelled instead, and the caller reports the
    // cause it recorded.
    if (poisoned_) {
        rollback();
        if (error_.empty()) error_ = "transaction cancelled: a statement failed";
        return false;
    }
    int rc = store_.tx_commit();
    if (rc != SQLITE_OK) {
        error_ = failure_text(store_.get_error(), "commit failed");
        return false;
    }
    open_ = false;
    return true;
}

bool KnowledgeStore::Transaction::rollback() {
    if (!open_) return false;
    int rc = store_.tx_rollback();
    if (rc != SQLITE_OK) {
        error_ = failure_text(store_.get_error(), "rollback failed");
        std::cerr << "ai-tools: transaction rollback failed: " << error_ << "\n";
        open_ = false;
        return false;
    }
    open_ = false;
    if (poisoned_ && error_.empty()) error_ = "transaction rolled back after a failed statement";
    return true;
}

sqlite3_stmt* KnowledgeStore::prepare_cached(const std::string& sql) {
    if (!db_) return nullptr;

    auto it = stmt_cache_.find(sql);
    sqlite3_stmt* stmt = nullptr;
    if (it != stmt_cache_.end()) {
        stmt = it->second;
    } else {
        int rc = sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr);
        if (rc != SQLITE_OK) {
            error_ = sqlite3_errmsg(db_);
            return nullptr;
        }
        stmt_cache_.emplace(sql, stmt);
    }

    // Reuse: rewind the statement and drop any stale bindings
    sqlite3_reset(stmt);
    sqlite3_clear_bindings(stmt);
    return stmt;
}

int KnowledgeStore::execute(const std::string& sql, const std::vector<std::string>& params) {
    // Same rule as execute_list(): the whole prepare/bind/step/reset cycle
    // runs under the store's recursive mutex (see the class comment).
    std::lock_guard<std::recursive_mutex> guard(mutex_);
    if (!db_) return SQLITE_ERROR;

#ifdef AI_TOOLS_DEBUG
    PERF_SCOPE(sql_probe_key("sql.execute", sql));
    PERF_COUNTER("sql.execute.total");
#endif
    // Fault injection first: prepare_cached() caches statements and reuses
    // them, so a fault must not depend on prepare/step state. The statement is
    // described by the error it reports, exactly like a real failure.
    if (consume_sql_fault(sql)) {
        error_ = sqlite3_errstr(fault_rc_);
        return fault_rc_;
    }

    sqlite3_stmt* stmt = prepare_cached(sql);
    if (!stmt) return SQLITE_ERROR;

    for (size_t i = 0; i < params.size(); i++) {
        int rc = sqlite3_bind_text(stmt, static_cast<int>(i + 1), params[i].c_str(), -1, SQLITE_STATIC);
        if (rc != SQLITE_OK) {
            error_ = sqlite3_errmsg(db_);
            sqlite3_reset(stmt);
            return rc;
        }
    }

    int rc = sqlite3_step(stmt);
    int result = (rc == SQLITE_ROW) ? SQLITE_ROW : SQLITE_OK;
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        error_ = sqlite3_errmsg(db_);
    }

    sqlite3_reset(stmt);
    return result;
}

int KnowledgeStore::execute(const std::string& sql, const std::string& p1) {
    return execute(sql, std::vector<std::string>{p1});
}

int KnowledgeStore::execute(const std::string& sql, const std::string& p1, const std::string& p2) {
    return execute(sql, std::vector<std::string>{p1, p2});
}

int KnowledgeStore::execute(const std::string& sql, const std::string& p1, const std::string& p2, const std::string& p3) {
    return execute(sql, std::vector<std::string>{p1, p2, p3});
}

int KnowledgeStore::execute(const std::string& sql, const std::string& p1, const std::string& p2, const std::string& p3, const std::string& p4) {
    return execute(sql, std::vector<std::string>{p1, p2, p3, p4});
}

std::vector<std::vector<std::string>> KnowledgeStore::query(const std::string& sql) {
    return query(sql, std::vector<std::string>{});
}

std::vector<std::vector<std::string>> KnowledgeStore::query(const std::string& sql, const std::vector<std::string>& params) {
    ParamList list;
    list.reserve(params.size());
    for (const auto& p : params) accumulate(list, p);
    return query_list(sql, list);
}

std::vector<std::vector<std::string>> KnowledgeStore::query_list(const std::string& sql, const ParamList& params) {
    // Same rule as execute_list(): the whole read cycle runs under the store's
    // recursive mutex, so one connection stays safe under parallel dispatch.
    std::lock_guard<std::recursive_mutex> guard(mutex_);
    std::vector<std::vector<std::string>> results;
    last_query_failed_ = false;

    if (!db_) {
        last_query_failed_ = true;
        error_ = "query on a closed database";
        return results;
    }

#ifdef AI_TOOLS_DEBUG
    PERF_SCOPE(sql_probe_key("sql.query", sql));
    PERF_COUNTER("sql.query.total");
#endif
    // Fault injection applies to reads too: a regression test can force a read
    // to fail and verify the fail-safe direction the callers depend on (an
    // unreadable query must degrade to 'not provably fresh', never to 'data
    // is fine').
    if (consume_sql_fault(sql)) {
        error_ = sqlite3_errstr(fault_rc_);
        last_query_failed_ = true;
        return results;
    }

    sqlite3_stmt* stmt = prepare_cached(sql);
    if (!stmt) {
        last_query_failed_ = true;
        return results;
    }

    // PAR-03: the same single null-bind rule execute_list uses — an absent slot
    // is SQL NULL on reads too, so a resolver query can ask "the column has a
    // recorded value" instead of matching an empty string.
    if (bind_params(stmt, params) != SQLITE_OK) {
        error_ = sqlite3_errmsg(db_);
        last_query_failed_ = true;
        sqlite3_reset(stmt);
        return results;
    }

    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        std::vector<std::string> row;
        int ncols = sqlite3_column_count(stmt);
        for (int i = 0; i < ncols; i++) {
            if (sqlite3_column_type(stmt, i) == SQLITE_NULL) {
                row.push_back("");
            } else {
                row.push_back(reinterpret_cast<const char*>(sqlite3_column_text(stmt, i)));
            }
        }
        results.push_back(row);
    }

    if (rc != SQLITE_DONE) {
        error_ = sqlite3_errmsg(db_);
        last_query_failed_ = true;
    }

    sqlite3_reset(stmt);
    return results;
}

std::vector<std::vector<std::string>> KnowledgeStore::query(const std::string& sql, const std::string& p1) {
    return query(sql, std::vector<std::string>{p1});
}

std::vector<std::vector<std::string>> KnowledgeStore::query(const std::string& sql, const std::string& p1, const std::string& p2) {
    return query(sql, std::vector<std::string>{p1, p2});
}

std::string KnowledgeStore::get_error() const {
    std::lock_guard<std::recursive_mutex> guard(mutex_);
    return error_;
}

bool KnowledgeStore::is_open() const {
    return db_ != nullptr;
}

bool KnowledgeStore::init_schema() {
    // FTS5's trigram tokenizer is optional in system SQLite builds. Probe the
    // exact tokenizer, not only SQLITE_ENABLE_FTS5, and retain the LIKE path
    // when it is unavailable.
    supports_fts_trigram_ = statement_ok(
        execute("CREATE VIRTUAL TABLE temp._ai_tools_fts_probe USING fts5(value, tokenize='trigram');"));
    if (supports_fts_trigram_)
        (void)execute("DROP TABLE temp._ai_tools_fts_probe;");

    // DB-01: opening a store means bringing it to a known schema. A failure
    // halfway through used to be survivable: the statements were unchecked, so
    // an open() could report success on a half-migrated or half-created
    // database and every later query would fail on the missing piece. The
    // whole bootstrap now runs in one verified RAII scope: if any schema
    // statement fails, the scope is cancelled and open() returns false — the
    // calling code treats the store as unavailable instead of operating on a
    // database with a broken layout.
    Transaction schema_tx(*this, "init_schema");
    if (schema_tx.begin_failed()) return false;

    // Migrate legacy databases where repo_id was an INTEGER AUTOINCREMENT key.
    {
        auto cols = query("PRAGMA table_info(repositories)");
        bool legacy = false;
        for (const auto& c : cols) {
            // columns: cid, name, type, notnull, dflt_value, pk
            if (c.size() >= 6 && c[1] == "repo_id" && c[2] == "INTEGER") legacy = true;
        }
        if (legacy) {
            // The migration moves data, so it MUST be all-or-nothing: the old
            // BEGIN/COMMIT wrapper ignored every failure between them, and a
            // mid-way failure (e.g. the copy INSERT hitting a constraint on a
            // duplicate root_path) left repositories dropped while
            // repositories_new was still named *_new. As a SAVEPOINT scope it
            // cancels itself on any failure, and a poisoned migration cancels
            // the whole init_schema scope with it (open() fails).
            Transaction migration(*this, "migrate_legacy_repo_id");
            migration.exec("DROP TABLE IF EXISTS repositories_new");
            migration.exec("CREATE TABLE repositories_new ("
                           "repo_id TEXT PRIMARY KEY, "
                           "root_path TEXT UNIQUE NOT NULL, "
                           "name TEXT NOT NULL, "
                           "created_at TEXT NOT NULL, "
                           "updated_at TEXT NOT NULL)");
            migration.exec("INSERT OR IGNORE INTO repositories_new SELECT CAST(repo_id AS TEXT), root_path, name, created_at, updated_at FROM repositories");
            migration.exec("DROP TABLE repositories");
            migration.exec("ALTER TABLE repositories_new RENAME TO repositories");

            // indexing_state had the same INTEGER primary key in legacy schemas
            migration.exec("DROP TABLE IF EXISTS indexing_state_new");
            migration.exec("CREATE TABLE indexing_state_new ("
                           "repo_id TEXT PRIMARY KEY, "
                           "last_full_index_at TEXT, "
                           "last_incremental_at TEXT, "
                           "status TEXT DEFAULT 'idle', "
                           "files_indexed INTEGER DEFAULT 0, "
                           "files_total INTEGER DEFAULT 0, "
                           "full_index_covered INTEGER, "
                           "coverage_computed_at TEXT, "
                           "last_error TEXT)");
            migration.exec("INSERT OR IGNORE INTO indexing_state_new SELECT CAST(repo_id AS TEXT), last_full_index_at, last_incremental_at, status, files_indexed, files_total, NULL, NULL, NULL FROM indexing_state");
            migration.exec("DROP TABLE indexing_state");
            migration.exec("ALTER TABLE indexing_state_new RENAME TO indexing_state");

            if (!migration.commit()) {
                std::cerr << "ai-tools: legacy schema migration failed, store will not open: "
                          << migration.error() << "\n";
                return false; // both scopes cancel: migration's, then schema_tx's
            }
        }
    }

    // Create repositories table (repo_id is a stable identity string)
    schema_tx.exec("CREATE TABLE IF NOT EXISTS repositories ("
                   "repo_id TEXT PRIMARY KEY, "
                   "root_path TEXT UNIQUE NOT NULL, "
                   "name TEXT NOT NULL, "
                   "created_at TEXT NOT NULL, "
                   "updated_at TEXT NOT NULL)");

    // Create files table
    schema_tx.exec("CREATE TABLE IF NOT EXISTS files ("
                   "file_id INTEGER PRIMARY KEY AUTOINCREMENT, "
                   "repo_id INTEGER NOT NULL, "
                   "path TEXT NOT NULL, "
                   "content_hash TEXT NOT NULL, "
                   "language TEXT, "
                   "file_type TEXT, "
                   "size_bytes INTEGER DEFAULT 0, "
                   "line_count INTEGER DEFAULT 0, "
                   "last_indexed_at TEXT, "
                   "content_verified_at TEXT, "
                   "is_binary INTEGER DEFAULT 0, "
                   "is_deleted INTEGER DEFAULT 0, "
                   "stale INTEGER DEFAULT 0, "
                   "UNIQUE(repo_id, path))");

    // Migration: older databases may lack the stale flag or the content
    // verification stamp (IDX-04). content_verified_at is the moment the
    // index last PROVED that the bytes on disk match content_hash — written
    // even for files a scan skipped as unchanged — while last_indexed_at
    // keeps meaning "when the derived knowledge was written".
    {
        auto file_cols = query("PRAGMA table_info(files)");
        bool has_stale = false, has_verified = false;
        for (const auto& c : file_cols) {
            if (c.size() >= 2 && c[1] == "stale") has_stale = true;
            if (c.size() >= 2 && c[1] == "content_verified_at") has_verified = true;
        }
        if (!has_stale) schema_tx.exec("ALTER TABLE files ADD COLUMN stale INTEGER DEFAULT 0");
        if (!has_verified) {
            schema_tx.exec("ALTER TABLE files ADD COLUMN content_verified_at TEXT");
            // Conservative backfill for legacy rows: treat the last write of
            // the derived knowledge as its last content verification. The
            // effect is exactly today's behaviour (a file written before its
            // indexing looks fresh); the first completed scan re-stamps every
            // visited record and removes the IDX-04 false positive for good.
            // DB-01: the ADD COLUMN and its backfill commit or cancel together
            // — a table with the column and unbackfilled rows would make
            // every legacy record look unverified (permanently stale coverage).
            schema_tx.exec("UPDATE files SET content_verified_at = last_indexed_at "
                           "WHERE content_verified_at IS NULL");
        }
    }
    
    // Create symbols table
    //
    // qualified_name (SUM-01): the deterministic identity of a symbol,
    // derived at indexing time from scope + name ("cache::reset_cache",
    // "Config.init", name alone at top level). symbols.symbol_id is NOT a
    // stable identity — index_snapshot() deletes and re-inserts every symbol
    // row on each re-index — so anything that must survive a re-index
    // (symbol summaries) keys on qualified_name plus the hash of the body,
    // never on symbol_id.
    // body_hash (SUM-01): SHA-256 of the symbol's line range within the
    // snapshot that produced content_hash_at_index, making "this derived
    // knowledge still describes these bytes" decidable per symbol.
    //
    // PAR-03 (static step) adds four syntactic facts the parser records, one
    // per row type:
    //   declared_type — for a declared variable/parameter/field symbol row: the
    //                   normalized type text the declaration spells ("const Widget *").
    //                   NULL = the parser recorded no type for this row (legacy
    //                   rows, python rows, a type the parser cannot name, e.g. auto);
    //   base_types    — for a class/struct row (C++/CUDA): '|' joined base
    //                   spellings from its base_class_clause. NULL = not recorded
    //                   (C, python, a parse-error-guarded subtree) — deliberately
    //                   distinct from an empty list, so the resolver never walks a
    //                   hierarchy it cannot trust;
    //   aliases_to    — for a typedef/using row: the full recorded alias text.
    //                   Recorded, never followed (documented PAR-03 gap);
    //   arity         — for a function/method row: the number of declared
    //                   parameters. NULL = not recorded; -1 = variadic/unknown.
    //                   Arity is what allows narrowing same-name candidates;
    //                   selection by argument TYPE is out of scope by design.
    schema_tx.exec("CREATE TABLE IF NOT EXISTS symbols ("
                   "symbol_id INTEGER PRIMARY KEY AUTOINCREMENT, "
                   "file_id INTEGER NOT NULL, "
                   "name TEXT NOT NULL, "
                   "symbol_type TEXT NOT NULL, "
                   "signature TEXT, "
                   "start_line INTEGER NOT NULL, "
                   "end_line INTEGER NOT NULL, "
                   "scope TEXT, "
                   "is_declaration INTEGER DEFAULT 0, "
                   "is_definition INTEGER DEFAULT 0, "
                   "is_exported INTEGER DEFAULT 0, "
                   "content_hash_at_index TEXT, "
                   "qualified_name TEXT, "
                   "body_hash TEXT, "
                   "declared_type TEXT, "
                   "base_types TEXT, "
                   "aliases_to TEXT, "
                   "arity INTEGER)");

    // Migration: older databases lack the per-symbol identity columns
    // (SUM-01). qualified_name gets a conservative SQL backfill from the
    // stored scope/name pair (mirrors the IDX-04 content_verified_at
    // backfill shape: the ADD COLUMN and its backfill commit or cancel
    // together inside the schema transaction). body_hash is NOT backfilled:
    // recomputing a body hash needs the exact indexed snapshot bytes, and a
    // hash guessed from the current disk content could certify the wrong
    // version. A missing body_hash means "not yet verified" — the read path
    // only serves a symbol summary for such a row when the file's own
    // content hash still matches disk (then the stored line range IS the
    // indexed body), and the next re-index fills the column.
    {
        auto symbol_cols = query("PRAGMA table_info(symbols)");
        bool has_qualified = false, has_body_hash = false;
        for (const auto& c : symbol_cols) {
            if (c.size() >= 2 && c[1] == "qualified_name") has_qualified = true;
            if (c.size() >= 2 && c[1] == "body_hash") has_body_hash = true;
        }
        if (!has_qualified) {
            schema_tx.exec("ALTER TABLE symbols ADD COLUMN qualified_name TEXT");
            // The separator must match what each language parser uses to spell
            // its scopes ('::' for C++/CUDA, '.' for Python), or the backfilled
            // identity would not match the identity the next re-index writes.
            schema_tx.exec(
                "UPDATE symbols SET qualified_name = CASE "
                "WHEN scope IS NULL OR scope = '' THEN name "
                "ELSE scope || COALESCE((SELECT CASE WHEN f.language = 'python' THEN '.' ELSE '::' END "
                "FROM files f WHERE f.file_id = symbols.file_id), '::') || name END "
                "WHERE qualified_name IS NULL");
        }
        if (!has_body_hash) schema_tx.exec("ALTER TABLE symbols ADD COLUMN body_hash TEXT");
        // PAR-03: the four syntactic-fact columns. Nothing is backfilled, on
        // purpose: a legacy row genuinely does not know its declared type, its
        // bases, its alias text or its arity, and the resolver treats NULL as
        // 'unknown' (state legacy_unknown/spelling) instead of inventing a
        // value — the identical rule the PAR-02 receiver_symbol migration uses.
        bool has_declared_type = false, has_base_types = false, has_alias = false, has_arity = false;
        for (const auto& c : symbol_cols) {
            if (c.size() >= 2 && c[1] == "declared_type") has_declared_type = true;
            if (c.size() >= 2 && c[1] == "base_types") has_base_types = true;
            if (c.size() >= 2 && c[1] == "aliases_to") has_alias = true;
            if (c.size() >= 2 && c[1] == "arity") has_arity = true;
        }
        if (!has_declared_type) schema_tx.exec("ALTER TABLE symbols ADD COLUMN declared_type TEXT");
        if (!has_base_types) schema_tx.exec("ALTER TABLE symbols ADD COLUMN base_types TEXT");
        if (!has_alias) schema_tx.exec("ALTER TABLE symbols ADD COLUMN aliases_to TEXT");
        if (!has_arity) schema_tx.exec("ALTER TABLE symbols ADD COLUMN arity INTEGER");
    }

    // Create dependencies table
    //
    // PAR-02 (syntactic step): for a 'call' edge, target_symbol stays the bare
    // callee tail (the matching identity every query already relies on), and
    // three columns capture what the call SITE says without any type analysis:
    //   target_qualified_symbol — the callee spelled as written ("obj.method",
    //                             "ns::func"), so calls sharing a bare tail stay
    //                             distinguishable;
    //   receiver_symbol         — the receiver expression of a member call
    //                             ("objectA", "this", "self"); NULL for direct
    //                             calls and for every legacy edge;
    //   call_kind               — 'direct' | 'method'; NULL when unknown.
    // This records syntax, never a resolved callee type; call_resolver turns
    // these facts into labelled resolution states at QUERY time (PAR-03).
    //
    // PAR-03 (static step) adds three call-site facts, same discipline:
    //   call_line   — the line the call_expression starts on; what an
    //                 in-scope declaration window is tested against.
    //                 NULL = a legacy or fallback edge that recorded no line;
    //   arg_count   — the number of argument expressions written at the call
    //                 site; -1 = variadic/unparseable arity (never filtered on);
    //                 NULL = not recorded (legacy row, pre-PAR-02 parser);
    //   receiver_kind — 'named' | 'this' | 'expression'; NULL when unknown.
    //                 Only a 'named'/'this' receiver is ever a resolution input.
    // Nothing here is ever backfilled — a missing fact stays 'unknown', which
    // call_resolver reports as spelling/legacy_unknown, never as a guess.
    schema_tx.exec("CREATE TABLE IF NOT EXISTS dependencies ("
                   "dep_id INTEGER PRIMARY KEY AUTOINCREMENT, "
                   "repo_id INTEGER NOT NULL, "
                   "source_path TEXT NOT NULL, "
                   "target_path TEXT NOT NULL, "
                   "source_symbol TEXT, "
                   "target_symbol TEXT, "
                   "dep_type TEXT, "
                   "dep_direction TEXT, "
                   "target_qualified_symbol TEXT, "
                   "receiver_symbol TEXT, "
                   "call_kind TEXT, "
                   "call_line INTEGER, "
                   "arg_count INTEGER, "
                   "receiver_kind TEXT)");

    // Migration: older databases lack the PAR-02 call-site columns. The
    // backfill mirrors the symbols.qualified_name shape (ADD COLUMN and its
    // backfill commit or cancel together inside the schema transaction):
    // target_symbol already IS the callee text as recorded, so for legacy
    // 'call' edges qualifying it to itself is exact, not a guess.
    // receiver_symbol stays NULL — a legacy edge genuinely does not know its
    // receiver, and pretending otherwise would be the false precision PAR-02
    // warns against.
    {
        auto dep_cols = query("PRAGMA table_info(dependencies)");
        bool has_qualified = false, has_receiver = false, has_kind = false;
        bool has_call_line = false, has_arg_count = false, has_receiver_kind = false;
        for (const auto& c : dep_cols) {
            if (c.size() >= 2 && c[1] == "target_qualified_symbol") has_qualified = true;
            if (c.size() >= 2 && c[1] == "receiver_symbol") has_receiver = true;
            if (c.size() >= 2 && c[1] == "call_kind") has_kind = true;
            if (c.size() >= 2 && c[1] == "call_line") has_call_line = true;
            if (c.size() >= 2 && c[1] == "arg_count") has_arg_count = true;
            if (c.size() >= 2 && c[1] == "receiver_kind") has_receiver_kind = true;
        }
        if (!has_qualified) {
            schema_tx.exec("ALTER TABLE dependencies ADD COLUMN target_qualified_symbol TEXT");
            schema_tx.exec("UPDATE dependencies SET target_qualified_symbol = target_symbol "
                           "WHERE dep_type = 'call' AND target_symbol IS NOT NULL "
                           "AND target_qualified_symbol IS NULL");
        }
        if (!has_receiver) schema_tx.exec("ALTER TABLE dependencies ADD COLUMN receiver_symbol TEXT");
        if (!has_kind) schema_tx.exec("ALTER TABLE dependencies ADD COLUMN call_kind TEXT");
        // PAR-03 columns: ADD COLUMN only, no backfill (see the table comment).
        if (!has_call_line) schema_tx.exec("ALTER TABLE dependencies ADD COLUMN call_line INTEGER");
        if (!has_arg_count) schema_tx.exec("ALTER TABLE dependencies ADD COLUMN arg_count INTEGER");
        if (!has_receiver_kind) schema_tx.exec("ALTER TABLE dependencies ADD COLUMN receiver_kind TEXT");
    }

    // Create summaries table
    //
    // file_id = 0 is the sentinel for a repository-level summary (see
    // summary_store::store_repo_summary). `content_hash` is the version the
    // claim is anchored to: files.content_hash for a file summary, and the
    // repository knowledge revision (indexer::repo_knowledge_revision) for a
    // repository summary — never repo_id (SUM-02: repo_id never changes, so
    // anchoring to it made a repository summary valid forever).
    //
    // Provenance (SUM-04): who produced the text and whether anything
    // verified it, mirrored from symbol_summaries. verification_state never
    // holds 'stale' — staleness is expressed by is_valid plus the hash match,
    // so the two channels cannot disagree.
    schema_tx.exec("CREATE TABLE IF NOT EXISTS summaries ("
                   "summary_id INTEGER PRIMARY KEY AUTOINCREMENT, "
                   "file_id INTEGER NOT NULL, "
                   "content_hash TEXT NOT NULL, "
                   "summary_text TEXT NOT NULL, "
                   "model_version TEXT, "
                   "prompt_version TEXT, "
                   "verification_state TEXT DEFAULT 'unverified', "
                   "created_at TEXT NOT NULL, "
                   "invalidated_at TEXT, "
                   "is_valid INTEGER DEFAULT 1)");

    // Migration: older databases lack the provenance columns on the
    // file/repository summaries (SUM-04 completion) — symbol_summaries already
    // carried them since SUM-01. Nothing is backfilled and nothing is assumed:
    // a stored row with no provenance keeps no model/prompt claim (NULL), and
    // its verification_state defaults to 'unverified' exactly like a freshly
    // written one. The ADD COLUMN statements commit with the rest of the schema
    // transaction (DB-01), the same shape as the files/symbols migrations.
    {
        auto summary_cols = query("PRAGMA table_info(summaries)");
        bool has_model = false, has_prompt = false, has_verification = false;
        for (const auto& c : summary_cols) {
            if (c.size() >= 2 && c[1] == "model_version") has_model = true;
            if (c.size() >= 2 && c[1] == "prompt_version") has_prompt = true;
            if (c.size() >= 2 && c[1] == "verification_state") has_verification = true;
        }
        if (!has_model) schema_tx.exec("ALTER TABLE summaries ADD COLUMN model_version TEXT");
        if (!has_prompt) schema_tx.exec("ALTER TABLE summaries ADD COLUMN prompt_version TEXT");
        if (!has_verification) {
            schema_tx.exec("ALTER TABLE summaries ADD COLUMN verification_state TEXT DEFAULT 'unverified'");
        }
    }

    // Create symbol_summaries table (SUM-01)
    //
    // Per-symbol semantic summaries: the granularity the project exists for
    // (answer a question about one function without re-reading its file).
    // The file-level `summaries` table above stays as the aggregate level.
    //
    // Identity: (file_id, symbol_key, symbol_type) — symbol_key is the
    // symbols.qualified_name of the symbol at write time. symbol_id is
    // unusable as a key because every re-index deletes and recreates symbol
    // rows; qualified_name is recomputed identically from the same snapshot,
    // so a summary survives a re-index of unchanged content.
    // Validity: (body_hash) — SHA-256 of the symbol's line range within the
    // indexed snapshot. A summary is served only while its body_hash matches
    // a live symbol row's body_hash, exactly as a file summary is served only
    // while its content_hash matches files.content_hash.
    // Provenance (SUM-04 groundwork): who (model/prompt version) produced the
    // text and whether anything verified it. verification_state never holds
    // 'stale' — staleness is expressed by is_valid, so the two channels
    // cannot disagree.
    schema_tx.exec("CREATE TABLE IF NOT EXISTS symbol_summaries ("
                   "symbol_summary_id INTEGER PRIMARY KEY AUTOINCREMENT, "
                   "file_id INTEGER NOT NULL, "
                   "symbol_key TEXT NOT NULL, "
                   "symbol_type TEXT NOT NULL, "
                   "body_hash TEXT NOT NULL, "
                   "start_line INTEGER, "
                   "end_line INTEGER, "
                   "summary_text TEXT NOT NULL, "
                   "model_version TEXT, "
                   "prompt_version TEXT, "
                   "verification_state TEXT DEFAULT 'unverified', "
                   "created_at TEXT NOT NULL, "
                   "invalidated_at TEXT, "
                   "is_valid INTEGER DEFAULT 1, "
                   "UNIQUE(file_id, symbol_key, symbol_type, body_hash))");

    // Create indexing_state table
    //
    // status describes the *last scan kind*, never coverage:
    //   idle | incremental | partial | full | failed
    // A partial index (single files indexed on demand) must never be taken as
    // proof of a complete index, so a completed full scan records the coverage
    // snapshot it certified: full_index_covered is how many live file records
    // that scan committed to covering, coverage_computed_at when it did, and
    // last_error keeps the failure reason of a scan that did not complete.
    schema_tx.exec("CREATE TABLE IF NOT EXISTS indexing_state ("
                   "repo_id TEXT PRIMARY KEY, "
                   "last_full_index_at TEXT, "
                   "last_incremental_at TEXT, "
                   "status TEXT DEFAULT 'idle', "
                   "files_indexed INTEGER DEFAULT 0, "
                   "files_total INTEGER DEFAULT 0, "
                   "full_index_covered INTEGER, "
                   "coverage_computed_at TEXT, "
                   "last_error TEXT)");

    // Migration: older databases lack the coverage columns of the index state
    {
        auto state_cols = query("PRAGMA table_info(indexing_state)");
        bool has_covered = false, has_computed = false, has_error = false;
        for (const auto& c : state_cols) {
            if (c.size() >= 2 && c[1] == "full_index_covered") has_covered = true;
            if (c.size() >= 2 && c[1] == "coverage_computed_at") has_computed = true;
            if (c.size() >= 2 && c[1] == "last_error") has_error = true;
        }
        if (!has_covered) schema_tx.exec("ALTER TABLE indexing_state ADD COLUMN full_index_covered INTEGER");
        if (!has_computed) schema_tx.exec("ALTER TABLE indexing_state ADD COLUMN coverage_computed_at TEXT");
        if (!has_error) schema_tx.exec("ALTER TABLE indexing_state ADD COLUMN last_error TEXT");
    }

    // Create indexes
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_files_repo_path ON files(repo_id, path)");
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_files_content_hash ON files(content_hash)");
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_symbols_file ON symbols(file_id)");
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_symbols_name ON symbols(name)");
    // SUM-01: per-file symbol lookups by the stable identity (qualified name)
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_symbols_qualified ON symbols(file_id, qualified_name)");
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_deps_repo ON dependencies(repo_id)");
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_deps_source ON dependencies(source_path)");
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_deps_target ON dependencies(repo_id, target_path)");
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_deps_type ON dependencies(repo_id, dep_type)");
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_deps_source_symbol ON dependencies(repo_id, source_symbol)");
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_deps_target_symbol ON dependencies(repo_id, target_symbol)");
    // PAR-02: qualified call-site lookups ('obj.method' / 'ns::func') probe
    // the exact spelling recorded at the call site.
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_deps_target_qualified ON dependencies(repo_id, target_qualified_symbol)");
    // PAR-03: the call resolver reads call edges by the caller identity (an
    // out-direction candidate fetch keyed on (repo, dep_type, source_symbol))
    // and re-probes the recorded call-site spelling inside the 'call' subset
    // only; the query-side candidate index leads on the symbol NAME and then
    // covers the identity-keyed lookup the resolver batches per candidate name.
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_deps_call_source ON dependencies(repo_id, dep_type, source_symbol)");
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_deps_call_target_qual ON dependencies(repo_id, dep_type, target_qualified_symbol)");
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_symbols_name_qualified ON symbols(name, qualified_name)");
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_symbols_qualified_lookup ON symbols(qualified_name)");
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_summaries_file ON summaries(file_id)");
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_summaries_hash ON summaries(content_hash)");
    // SUM-01: hot lookups are 'all valid summaries of one file' (list mode)
    // and 'the summary matching this live symbol row' (single read) — both
    // lead with file_id, so the covering index mirrors that access shape.
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_symbol_summaries_file ON symbol_summaries(file_id)");
    schema_tx.exec("CREATE INDEX IF NOT EXISTS idx_symbol_summaries_lookup ON symbol_summaries(file_id, symbol_key, symbol_type, body_hash)");

    if (supports_fts_trigram_) {
        const auto files_fts_before = query(
            "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'files_fts'");
        const auto symbols_fts_before = query(
            "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'symbols_fts'");

        schema_tx.exec("CREATE VIRTUAL TABLE IF NOT EXISTS files_fts USING fts5("
                       "path, content='files', content_rowid='file_id', tokenize='trigram')");
        schema_tx.exec("CREATE VIRTUAL TABLE IF NOT EXISTS symbols_fts USING fts5("
                       "name, qualified_name, symbol_type UNINDEXED, content='symbols', "
                       "content_rowid='symbol_id', tokenize='trigram')");

        schema_tx.exec("CREATE TRIGGER IF NOT EXISTS files_fts_insert AFTER INSERT ON files BEGIN "
                       "INSERT INTO files_fts(rowid, path) VALUES (new.file_id, new.path); END");
        schema_tx.exec("CREATE TRIGGER IF NOT EXISTS files_fts_update AFTER UPDATE OF path ON files BEGIN "
                       "INSERT INTO files_fts(files_fts, rowid, path) VALUES ('delete', old.file_id, old.path); "
                       "INSERT INTO files_fts(rowid, path) VALUES (new.file_id, new.path); END");
        schema_tx.exec("CREATE TRIGGER IF NOT EXISTS files_fts_delete AFTER DELETE ON files BEGIN "
                       "INSERT INTO files_fts(files_fts, rowid, path) VALUES ('delete', old.file_id, old.path); END");

        schema_tx.exec("CREATE TRIGGER IF NOT EXISTS symbols_fts_insert AFTER INSERT ON symbols BEGIN "
                       "INSERT INTO symbols_fts(rowid, name, qualified_name, symbol_type) "
                       "VALUES (new.symbol_id, new.name, new.qualified_name, new.symbol_type); END");
        schema_tx.exec("CREATE TRIGGER IF NOT EXISTS symbols_fts_update AFTER UPDATE OF name, qualified_name ON symbols BEGIN "
                       "INSERT INTO symbols_fts(symbols_fts, rowid, name, qualified_name, symbol_type) "
                       "VALUES ('delete', old.symbol_id, old.name, old.qualified_name, old.symbol_type); "
                       "INSERT INTO symbols_fts(rowid, name, qualified_name, symbol_type) "
                       "VALUES (new.symbol_id, new.name, new.qualified_name, new.symbol_type); END");
        schema_tx.exec("CREATE TRIGGER IF NOT EXISTS symbols_fts_delete AFTER DELETE ON symbols BEGIN "
                       "INSERT INTO symbols_fts(symbols_fts, rowid, name, qualified_name, symbol_type) "
                       "VALUES ('delete', old.symbol_id, old.name, old.qualified_name, old.symbol_type); END");

        // Backfill only when each virtual table is first created. Rebuilding
        // an existing trigram index on every open would dominate startup for
        // large repositories; triggers maintain it from this point forward.
        if (files_fts_before.empty())
            schema_tx.exec("INSERT INTO files_fts(files_fts) VALUES ('rebuild')");
        if (symbols_fts_before.empty())
            schema_tx.exec("INSERT INTO symbols_fts(symbols_fts) VALUES ('rebuild')");
    }

    // Success is a COMMITTED success: an unverified 'return true' at the end of
    // a half-failed bootstrap is the exact failure mode DB-01 exists to remove.
    if (!schema_tx.commit()) {
        std::cerr << "ai-tools: schema initialization failed, store will not open: "
                  << schema_tx.error() << "\n";
        return false;
    }
    return true;
}

}
