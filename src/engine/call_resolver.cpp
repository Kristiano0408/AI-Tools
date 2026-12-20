#include "call_resolver.h"

#include "../utils/perf_metrics.h"

#include <algorithm>
#include <cctype>
#include <queue>
#include <optional>
#include <sstream>
#include <unordered_dense.h>

// PAR-03: the call resolver — the query-time half of PAR-02/PAR-03. The index
// stores syntactic facts (callee spelling, receiver text + kind, written
// argument count, declared types, declared bases); this module turns one stored
// edge into a labelled resolution state, reading ONLY live records (files joins
// with is_deleted = 0) so DEP-03/IDX-03/IDX-04 stay untouched: a tombstoned or
// re-indexed file cannot anchor a resolution, and the answer always reflects
// what the index can prove right now.
//
// Design rules this module exists to enforce:
//   * Never guess. A unique candidate resolves; several candidates report
//     candidates[] and stay ambiguous. A weaker tier runs only when the stronger
//     one found nothing (an exact answer is never widened).
//   * Type resolution is C/C++/CUDA-only, from recorded declared types — gated
//     on files.language, because a Python name or a regex approximation must
//     never reach a resolution_* state (docs-05 limitation text: those languages
//     stay spelling/candidates only).
//   * NULL means "the parser did not record it". An edge whose receiver was
//     never classified is legacy or fallback data and never resolves through a
//     type rule.

namespace call_resolver {

namespace {

// Candidate caps (plan Phase 3 §8): a candidate list is an explanation, not a
// dump. Beyond the cap the result says `truncated` instead of pretending to be
// complete.
constexpr size_t kMaxCandidates = 50;
constexpr size_t kDefaultEdgeLimit = 200;

// Bounded base walk (plan Phase 3 §4): a declared-base search that could run
// away is not a resolution mechanism. Depth and a visited-set total cap keep
// the walk proportional to what the index recorded.
constexpr int kMaxBaseDepth = 4;
constexpr size_t kMaxBaseNodes = 200;

std::string trim_copy(std::string s) {
    auto not_space = [](unsigned char c) { return !std::isspace(c); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    return s;
}

// "ui::Widget::resize" -> "resize". Namespace qualifiers only.
std::string bare_name(const std::string& qualified) {
    size_t p = qualified.rfind("::");
    return (p == std::string::npos) ? qualified : qualified.substr(p + 2);
}

// The last segment of a dotted spelling: "objectA.execute" -> "execute".
std::string tail_after_dot(const std::string& s) {
    size_t d = s.rfind('.');
    return (d == std::string::npos) ? s : s.substr(d + 1);
}

// The enclosing scope of a stored caller spelling: everything before the last
// "::". "" means file level.
std::string scope_of(const std::string& caller) {
    size_t p = caller.rfind("::");
    return (p == std::string::npos) ? std::string() : caller.substr(0, p);
}

int to_int(const std::string& s, int fallback) {
    if (s.empty()) return fallback;
    try {
        return std::stoi(s);
    } catch (...) {
        return fallback;
    }
}

int64_t to_int64(const std::string& s) {
    if (s.empty()) return 0;
    try {
        return static_cast<int64_t>(std::stoll(s));
    } catch (...) {
        return 0;
    }
}

// ---- live candidate cache ----
// One batched query per name (not per edge): every lookup below answers from
// this cache, so a call-graph query costs O(distinct names) SQL round-trips.
class CandidateCache {
public:
    CandidateCache(knowledge_store::KnowledgeStore& store, const std::string& repo_id)
        : store_(store), repo_id_(repo_id) {}

    bool failed() const { return failed_; }

    // Live symbols whose bare name equals `name`, any file of the repository.
    // The tail columns carry the resolution facts (declared_type / base_types /
    // arity): one query per name supplies every lookup below.
    const std::vector<Candidate>& by_name(const std::string& name) {
        auto it = by_name_.find(name);
        if (it != by_name_.end()) return it->second;
        auto found = store_.query(
            "SELECT s.file_id, f.path, COALESCE(NULLIF(s.qualified_name, ''), s.name), s.name, "
            "s.symbol_type, s.scope, s.start_line, s.end_line, s.declared_type, s.base_types, "
            "s.arity, f.language "
            "FROM symbols s JOIN files f ON f.file_id = s.file_id "
            "WHERE f.repo_id = ? AND f.is_deleted = 0 AND s.name = ? "
            "ORDER BY f.path, s.start_line",
            repo_id_, name);
        return finish(by_name_, name, found);
    }

    // Live symbols whose qualified_name equals `qualified` — the exact-identity
    // lookup a resolved type feeds ("shapes::Shape2D::draw").
    const std::vector<Candidate>& by_qualified(const std::string& qualified) {
        auto it = by_qualified_.find(qualified);
        if (it != by_qualified_.end()) return it->second;
        auto found = store_.query(
            "SELECT s.file_id, f.path, COALESCE(NULLIF(s.qualified_name, ''), s.name), s.name, "
            "s.symbol_type, s.scope, s.start_line, s.end_line, s.declared_type, s.base_types, "
            "s.arity, f.language "
            "FROM symbols s JOIN files f ON f.file_id = s.file_id "
            "WHERE f.repo_id = ? AND f.is_deleted = 0 AND s.qualified_name = ? "
            "ORDER BY f.path, s.start_line",
            repo_id_, qualified);
        return finish(by_qualified_, qualified, found);
    }

    // A live variable row naming `name` in file `file_path`, carrying a recorded
    // declared_type (declared type or `new T` initializer). This is the PAR-03
    // receiver-name→type read: exactly the rows the indexer wrote from
    // DeclarationInfo. Scope filtering happens at the caller (window test).
    const std::vector<Candidate>& declarations_in(const std::string& file_path, const std::string& name) {
        auto key = file_path + "\x1f" + name;
        auto it = decls_.find(key);
        if (it != decls_.end()) return it->second;
        auto found = store_.query(
            "SELECT s.file_id, f.path, COALESCE(NULLIF(s.qualified_name, ''), s.name), s.name, "
            "s.symbol_type, s.scope, s.start_line, s.end_line, s.declared_type, s.base_types, "
            "s.arity, f.language "
            "FROM symbols s JOIN files f ON f.file_id = s.file_id "
            "WHERE f.repo_id = ? AND f.is_deleted = 0 AND f.path = ? AND s.name = ? "
            "AND s.symbol_type = 'variable' AND s.declared_type IS NOT NULL "
            "ORDER BY s.start_line",
            repo_id_, file_path, name);
        return finish(decls_, key, found);
    }

    // The recorded base list of a live class/struct row named `name` ("" when
    // none recorded — the resolver never infers a hierarchy from an empty list).
    std::string base_types_of(const std::string& name) {
        auto it = bases_.find(name);
        if (it != bases_.end()) return it->second;
        std::string value;
        const auto& rows = by_name(name);
        for (const auto& c : rows) {
            if ((c.symbol_type == "class" || c.symbol_type == "struct") && !c.base_types.empty()) {
                value = c.base_types; // first live class row named `name` (ordered by path/line)
                break;
            }
        }
        return bases_.try_emplace(name, value).first->second;
    }

private:
    static Candidate to_candidate(const std::vector<std::string>& r) {
        Candidate c;
        if (r.size() < 8) return c;
        c.file_id = to_int64(r[0]);
        c.file_path = r[1];
        c.qualified_name = r[2];
        c.name = r[3];
        c.symbol_type = r[4];
        c.scope = r[5];
        c.start_line = to_int(r[6], 0);
        c.end_line = to_int(r[7], 0);
        if (r.size() > 8) c.declared_type = r[8];
        if (r.size() > 9) c.base_types = r[9];
        if (r.size() > 10) c.arity = r[10].empty() ? -1 : to_int(r[10], -1);
        if (r.size() > 11) c.language = r[11];
        return c;
    }

    const std::vector<Candidate>& finish(ankerl::unordered_dense::map<std::string, std::vector<Candidate>>& map,
                                         const std::string& key,
                                         const std::vector<std::vector<std::string>>& rows) {
        std::vector<Candidate> out;
        if (store_.last_query_failed()) {
            failed_ = true;
            return map.try_emplace(key).first->second;
        }
        out.reserve(rows.size());
        for (const auto& r : rows) out.push_back(to_candidate(r));
        return map.try_emplace(key, std::move(out)).first->second;
    }

    knowledge_store::KnowledgeStore& store_;
    const std::string& repo_id_;
    bool failed_ = false;
    ankerl::unordered_dense::map<std::string, std::vector<Candidate>> by_name_;
    ankerl::unordered_dense::map<std::string, std::vector<Candidate>> by_qualified_;
    ankerl::unordered_dense::map<std::string, std::vector<Candidate>> decls_;
    ankerl::unordered_dense::map<std::string, std::string> bases_;
};

// Full identity string for a candidate (MCP-04 shape: path + qualified name +
// type), used in CallEdge::candidates.
std::string identity_of(const Candidate& c) {
    return c.file_path + " | " + c.qualified_name + " (" + c.symbol_type + ")";
}

// ---- edge reading (SQL tier ladder) ----

struct RawEdge {
    std::string source_symbol;
    std::string source_path;
    std::string source_language;  // f.language of the source file (joined in read_edges)
    std::string target_symbol;
    std::string target_qualified; // "" when the column is NULL (legacy)
    std::string receiver;         // "" when NULL
    std::string call_kind;        // "" when NULL
    std::string receiver_kind;    // "" when NULL
    bool facts_recorded = false;  // any resolution-capable fact on this row
    int call_line = -1;
    int arg_count = -1;           // -1 when NULL or unparseable
};

// Individually labelled tier queries, short-circuited: the first non-empty tier
// answers and no weaker tier runs after it. The old `(col = ? OR col LIKE ?)`
// single predicate is gone — substring is a SEPARATE last-resort query, so an
// exact answer can never silently absorb fuzzy noise (plan Phase 4).
Tier read_edges(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                const std::string& query, bool outbound, std::vector<RawEdge>& edges) {
    // f.language rides along on the same join: the per-edge language lookup
    // that used to run once per edge (N+1) is gone — the language gate reads
    // e.source_language instead of re-querying files per row.
    const std::string columns =
        "SELECT d.source_symbol, d.source_path, f.language, d.target_symbol, "
        "d.target_qualified_symbol, d.receiver_symbol, d.call_kind, d.call_line, "
        "d.arg_count, d.receiver_kind "
        "FROM dependencies d ";
    // Live-file join (IDX-02): a tombstoned file's edges are not answerable
    // knowledge. Call edges record both endpoints in the same file (indexer.cpp),
    // so source_path is the live side for both directions.
    const std::string base_join =
        "JOIN files f ON f.repo_id = d.repo_id AND f.path = d.source_path ";

    // `bare_match` names the column matched against for bare-name lookups:
    // for callers (!outbound), match the callee (target_symbol);
    // for callees (outbound), match the caller (source_symbol).
    const std::string bare_match = outbound ? "d.source_symbol" : "d.target_symbol";
    const std::string qualified_target = "COALESCE(NULLIF(d.target_qualified_symbol, ''), d.target_symbol)";

    struct Attempt {
        Tier tier;
        std::string sql;
        knowledge_store::KnowledgeStore::ParamList params;
    };
    std::vector<Attempt> ladder;
    const bool spelled_query = query.find("::") != std::string::npos || query.find('.') != std::string::npos;

    // 1. exact call-site spelling (callers): the query equals a recorded
    //    target_qualified_symbol ("objectA.execute"). Unchanged from PAR-02.
    if (!outbound && spelled_query) {
        ladder.push_back({Tier::exact_call_site_spelling,
            columns + base_join +
                "WHERE d.repo_id = ? AND d.dep_type = 'call' AND d.target_qualified_symbol = ? "
                "ORDER BY d.source_path, d.call_line",
            {repo_id, query}});
    }

    // 2. qualified identity: only a qualified query can enter this tier. A
    //    bare query such as "execute" must reach bare_exact, even if one edge's
    //    call-site spelling happens to be that same bare text (for example an
    //    implicit-this call); otherwise that single edge would short-circuit
    //    and hide other exact same-name callers. For callees this still gives a
    //    qualified caller identity its exact outgoing edges.
    if (spelled_query) {
        const std::string match = outbound ? "d.source_symbol" : qualified_target;
        ladder.push_back({Tier::qualified_identity,
            columns + base_join +
                "WHERE d.repo_id = ? AND d.dep_type = 'call' AND " + match + " = ? " +
                "ORDER BY d.source_path, d.call_line",
            {repo_id, query}});
    }

    // 3. bare exact: the query equals the stored bare name on the match side.
    ladder.push_back({Tier::bare_exact, std::string(columns) + base_join +
        "WHERE d.repo_id = ? AND d.dep_type = 'call' AND " + bare_match + " = ? " +
        "ORDER BY d.source_path, d.call_line",
        {repo_id, query}});

    // 4. by_tail: a spelled query retried on its last segment — the documented
    //    fallback for "KnowledgeStore::query" recorded as bare "query". The
    //    ladder stops here when it hits; weaker tiers do not run.
    if (spelled_query) {
        std::string tail = tail_after_dot(bare_name(query));
        if (!tail.empty() && tail != query) {
            ladder.push_back({Tier::by_tail, std::string(columns) + base_join +
                "WHERE d.repo_id = ? AND d.dep_type = 'call' AND " + bare_match + " = ? " +
                "ORDER BY d.source_path, d.call_line",
                {repo_id, tail}});
        }
    }

    // 5. substring: last resort only, always labelled (the envelope names the
    //    tier and adds a hint — mirrors handle_symbol_search's substring hint).
    if (outbound) {
        ladder.push_back({Tier::substring, std::string(columns) + base_join +
            "WHERE d.repo_id = ? AND d.dep_type = 'call' AND d.source_symbol LIKE ? " +
            "ORDER BY d.source_path, d.call_line",
            {repo_id, "%" + query + "%"}});
    } else {
        ladder.push_back({Tier::substring, std::string(columns) + base_join +
            "WHERE d.repo_id = ? AND d.dep_type = 'call' AND (" + bare_match + " LIKE ? OR " +
            qualified_target + " LIKE ?) " + "ORDER BY d.source_path, d.call_line",
            {repo_id, "%" + query + "%", "%" + query + "%"}});
    }

    for (const auto& attempt : ladder) {
        auto rows = store.query_list(attempt.sql, attempt.params);
        if (store.last_query_failed()) return attempt.tier; // DB-01: caller reads failure via last_query_failed()
        if (rows.empty()) continue;
        for (const auto& r : rows) {
            RawEdge e;
            if (r.size() >= 10) {
                e.source_symbol = r[0];
                e.source_path = r[1];
                e.source_language = r[2];
                e.target_symbol = r[3];
                e.target_qualified = r[4];
                e.receiver = r[5];
                e.call_kind = r[6];
                e.call_line = r[7].empty() ? -1 : to_int(r[7], -1);
                e.arg_count = r[8].empty() ? -1 : to_int(r[8], -1);
                e.receiver_kind = r[9];
                // A row written before the fact columns exist has NULL for all
                // three. A grammar edge records target_qualified_symbol AND
                // classifies every receiver (cpp_parser's call_site always sets
                // receiver_kind on a method, and direct calls record "").
                // "resolution-capable" = the stored callee spelling exists: that
                // is what tiers 1–2 and the candidate ladder read, and its
                // absence marks the row legacy. (A grammar direct call writes ''
                // for receiver_kind via nullable(); target_qualified_symbol is
                // never empty on a grammar edge because call_site always spells
                // the callee.)
                e.facts_recorded = !e.target_qualified.empty();
            }
            edges.push_back(std::move(e));
        }
        return attempt.tier; // first non-empty tier answers — an exact answer is never widened
    }
    return Tier::substring; // no rows anywhere: edges are empty, the tier names nothing used
}

// ---- per-edge resolution ladder (plan Phase 3 §1–§7) ----

struct EdgeScratch {
    std::vector<Candidate> candidates;   // what ambiguity reports instead of picking
    bool narrowed_by_arity = false;      // §5 fired
    int omitted_candidate_count = 0;     // how many candidates the arity filter removed
    std::string via_base;                // set when a base walk resolved ("via Base")
};

// The language gate (plan Phase 3 §7 / docs-05): type resolution reads recorded
// declared types, which only the C++/CUDA grammar parsers produce. A Python or
// regex-language edge never resolves through a type rule — it can name
// candidates (spelling tier), and claiming more would be an invented fact.
bool type_resolution_allowed(const std::string& language) {
    return language == "cpp" || language == "c" || language == "cuda";
}

class Resolver {
public:
    explicit Resolver(CandidateCache& cache, const std::string& caller_language)
        : cache_(cache), caller_type_ok_(type_resolution_allowed(caller_language)) {}

    bool failed() const { return cache_.failed(); }

    // §2 implicit `this`: the parser recorded receiver_kind "this" (a bare
    // direct callee inside a member body). Identity = enclosing scope of the
    // caller + callee.
    bool resolve_implicit_this(const RawEdge& e, const std::string& callee, Candidate& out_identity,
                               EdgeScratch& scratch) {
        if (e.receiver_kind != "this") return false;
        const std::string scope = scope_of(e.source_symbol);
        if (scope.empty()) return false; // file-level function: nothing implicit to resolve
        return lookup_identity(scope + "::" + callee, out_identity, scratch);
    }

    // §3 named receiver → declared type → identity. The declaration must live in
    // the CALLER'S file (the only single-file fact PAR-03 persists) and be in
    // scope at the call line: same scope wins over an enclosing-class member; a
    // same-rank tie stays ambiguous (shadowing is never guessed).
    bool resolve_receiver_declared(const RawEdge& e, const std::string& callee, Candidate& out_identity,
                                   EdgeScratch& scratch, UnresolvedReason& reason) {
        if (e.receiver_kind != "named" || !caller_type_ok_) return false;
        const std::string receiver = trim_copy(e.receiver);
        if (receiver.empty() || e.call_line < 0) return false; // legacy line: no window test possible

        // A qualified receiver spelling ("ns::obj.m()"): the TYPE of a qualified
        // name is not derivable from declarations — only bare names are. Honest
        // "no" (the edge stays spelling), never a guess.
        const std::string base_receiver = bare_name(receiver);

        const std::string caller_scope = scope_of(e.source_symbol);
        struct Match {
            const Candidate* decl;
            int rank; // 0 same-scope, 1 enclosing scope (class member via qualified scope), 2 file level
        };
        std::vector<Match> matches;
        for (const auto& d : cache_.declarations_in(e.source_path, base_receiver)) {
            const bool in_scope = d.scope.empty() || d.scope == caller_scope ||
                                  caller_scope.rfind(d.scope + "::", 0) == 0;
            if (!in_scope) continue;
            if (d.start_line > e.call_line) continue; // declared after the call: not visible yet
            int rank = 2;
            if (!d.scope.empty() && d.scope == caller_scope) rank = 0;
            else if (!d.scope.empty()) rank = 1;
            matches.push_back({&d, rank});
        }
        std::sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) {
            return a.rank < b.rank;
        });
        if (matches.empty()) return false;
        if (matches.size() > 1 && matches[0].rank == matches[1].rank) {
            // Two same-rank declarations of the same name visible at the call:
            // ambiguous by construction, never picked.
            for (const auto& m : matches) push_candidate(scratch, *m.decl);
            return false;
        }

        const std::string declared = trim_copy(matches[0].decl->declared_type);
        if (declared.empty()) return false;

        // PAR-03 documented gaps, applied to the type text itself:
        if (declared == "auto" || declared.rfind("auto ", 0) == 0 ||
            declared == "const auto" || declared == "constexpr auto" ||
            declared.rfind("decltype", 0) == 0) {
            reason = UnresolvedReason::auto_deduction; // deduction is not performed
            return false;
        }
        if (declared.find('<') != std::string::npos) {
            reason = UnresolvedReason::template_arguments; // no resolution through template args
            return false;
        }
        if (declared.rfind("alias", 0) == 0) {
            // typedef/using: the alias fact is recorded and deliberately NOT
            // followed (documented gap). Honest spelling state, no reason code.
            return false;
        }
        std::string type = declared;
        while (!type.empty() && (type.back() == '*' || type.back() == '&')) type.pop_back();
        type = trim_copy(type);
        if (type.empty()) return false;
        if (type.find('(') != std::string::npos) {
            reason = UnresolvedReason::function_pointer; // "void (*fp)(int)" style declaration
            return false;
        }

        if (lookup_identity(type + "::" + callee, out_identity, scratch)) return true;
        if (!scratch.candidates.empty()) return false; // ambiguity already recorded

        // §4: no member on the declared type — bounded walk over its DECLARED
        // bases. A unique match resolves ("via Base"); several stay ambiguous.
        return resolve_base_declared(type, callee, out_identity, scratch);
    }

    // The receiver itself may BE a type spelling (static calls: "Shape2D::draw"
    // records receiver "Shape2D"). Same rules as §3 without the declaration step.
    bool resolve_receiver_as_type(const RawEdge& e, const std::string& callee, Candidate& out_identity,
                                  EdgeScratch& scratch) {
        if (e.receiver_kind != "named" || !caller_type_ok_) return false;
        const std::string receiver = trim_copy(e.receiver);
        if (receiver.empty() || receiver.find('<') != std::string::npos) return false;
        if (lookup_identity(receiver + "::" + callee, out_identity, scratch)) return true;
        if (!scratch.candidates.empty()) return false;
        return resolve_base_declared(receiver, callee, out_identity, scratch);
    }

    // §6 free call with no receiver classification: exact qualified spelling of
    // the stored target first, then candidate sets. A candidate set resolves only
    // when exactly one live symbol carries the name in the whole repository
    // (global uniqueness — two same-name candidates anywhere is ambiguity by
    // construction); otherwise §5 arity narrowing may narrow to one, and that is
    // `narrowed_arity`, weaker than declared.
    bool resolve_free_call(const RawEdge& e, const std::string& callee, Candidate& out_identity,
                           EdgeScratch& scratch) {
        if (!e.target_qualified.empty() && e.target_qualified.find("::") != std::string::npos) {
            if (lookup_identity(e.target_qualified, out_identity, scratch)) return true;
            if (!scratch.candidates.empty()) return false; // ambiguity recorded
        }

        const auto& all = cache_.by_name(callee);
        const std::string caller_scope = scope_of(e.source_symbol);
        std::vector<const Candidate*> same_file;
        std::vector<const Candidate*> same_scope;
        for (const auto& c : all) {
            if (c.file_path == e.source_path) { same_file.push_back(&c); continue; }
            if (!caller_scope.empty() && !c.scope.empty() &&
                (c.scope == caller_scope || c.scope.rfind(caller_scope + "::", 0) == 0)) {
                same_scope.push_back(&c);
            }
        }
        if (!same_file.empty()) return pick(same_file, all.size(), e, out_identity, scratch);
        if (!same_scope.empty()) return pick(same_scope, all.size(), e, out_identity, scratch);
        return false; // nothing named it: the edge keeps its spelling state
    }

private:
    bool lookup_identity(const std::string& qualified, Candidate& out_identity, EdgeScratch& scratch) {
        const auto& found = cache_.by_qualified(qualified);
        if (found.size() == 1) {
            out_identity = found[0];
            return true;
        }
        if (found.empty()) return false;
        for (const auto& c : found) push_candidate(scratch, c);
        return false; // several exact identities: ambiguity, never picked
    }

    bool resolve_base_declared(const std::string& type, const std::string& callee,
                               Candidate& out_identity, EdgeScratch& scratch) {
        ankerl::unordered_dense::set<std::string> visited;
        std::queue<std::pair<std::string, int>> queue; // <type spelling, depth>
        queue.push({type, 0});
        visited.insert(type);

        std::vector<Candidate> hits;
        size_t nodes = 0;
        bool capped = false;
        while (!queue.empty()) {
            auto [current, depth] = queue.front();
            queue.pop();
            if (++nodes > kMaxBaseNodes) { capped = true; break; }
            const std::string bases = cache_.base_types_of(current);
            if (bases.empty()) continue; // no recorded base list: nothing to walk (never inferred)
            std::istringstream parts(bases);
            std::string base;
            while (std::getline(parts, base, '|')) {
                base = trim_copy(base);
                // Template bases ("Base<T>") are not followed (documented gap).
                if (base.empty() || base.find('<') != std::string::npos) continue;
                if (!visited.insert(base).second) continue; // diamond: one visit per type
                const auto& found = cache_.by_qualified(base + "::" + callee);
                hits.insert(hits.end(), found.begin(), found.end());
                if (depth + 1 < kMaxBaseDepth) queue.push({base, depth + 1});
            }
        }

        std::vector<Candidate> unique_hits;
        for (const auto& h : hits) {
            const std::string id = identity_of(h);
            bool duplicate = false;
            for (const auto& existing : unique_hits) {
                if (identity_of(existing) == id) { duplicate = true; break; }
            }
            if (!duplicate) unique_hits.push_back(h);
        }
        if (unique_hits.empty()) return false;
        if (unique_hits.size() == 1 && !capped) {
            out_identity = unique_hits[0];
            // Name the base actually used: the segment between the receiver type
            // and the callee inside the resolved identity.
            const std::string& q = unique_hits[0].qualified_name;
            const std::string needle = "::" + callee;
            size_t at = q.rfind(needle);
            if (at != std::string::npos && at > 0) {
                size_t begin = q.rfind("::", at - 1);
                scratch.via_base = (begin == std::string::npos) ? q.substr(0, at)
                                                                : q.substr(begin + 2, at - begin - 2);
            } else {
                scratch.via_base = bare_name(q);
            }
            return true;
        }
        // Diamond or several matching bases: every hit is a candidate; picking one
        // would be a guess.
        for (const auto& h : unique_hits) push_candidate(scratch, h);
        return false;
    }

    // Candidate-set decision (§5): unique → declared. Several with a recorded
    // written arity narrowing to exactly one live candidate → narrowed_arity
    // (omitted_candidate_count + the envelope's hint state the weakness: default
    // arguments or a variadic signature can make this wrong). Otherwise ambiguity.
    bool pick(const std::vector<const Candidate*>& set, size_t repo_wide_count, const RawEdge& e,
              Candidate& out_identity, EdgeScratch& scratch) {
        if (set.empty()) return false;
        const bool globally_unique = (repo_wide_count == 1);
        if (set.size() == 1 && globally_unique) {
            out_identity = *set[0];
            return true;
        }
        if (e.arg_count >= 0) {
            std::vector<const Candidate*> fits;
            int omitted = 0;
            for (const auto* c : set) {
                if (c->arity == e.arg_count) fits.push_back(c);
                else ++omitted;
            }
            if (fits.size() == 1 && omitted > 0) {
                out_identity = *fits[0];
                scratch.narrowed_by_arity = true;
                scratch.omitted_candidate_count = omitted;
                return true;
            }
        }
        for (const auto* c : set) push_candidate(scratch, *c);
        return false; // several candidates: ambiguity, never picked
    }

    static void push_candidate(EdgeScratch& scratch, const Candidate& c) {
        const std::string id = identity_of(c);
        for (const auto& existing : scratch.candidates) {
            if (identity_of(existing) == id) return;
        }
        scratch.candidates.push_back(c);
    }

    CandidateCache& cache_;
    bool caller_type_ok_;
};

} // namespace

CallGraphResult query_call_graph(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                                 const std::string& query, const Options& options) {
    PERF_SCOPE("call_resolver.query_call_graph");
    CallGraphResult result;
    if (repo_id.empty() || query.empty()) return result;

    std::vector<RawEdge> edges;
    result.query_tier = read_edges(store, repo_id, query, options.outbound, edges);
    if (store.last_query_failed()) {
        // DB-01: a failed read is not an empty answer — the caller must not
        // present this as a complete (or even partial) resolution.
        result.failure = store.get_error();
        return result;
    }

    CandidateCache cache(store, repo_id);

    const size_t limit = options.limit > 0 ? static_cast<size_t>(options.limit) : kDefaultEdgeLimit;
    if (edges.size() > limit) {
        edges.resize(limit);
        result.truncated = true;
    }

    ankerl::unordered_dense::set<std::string> candidate_union;

    for (const auto& e : edges) {
        CallEdge out;
        out.caller = e.source_symbol;
        out.caller_file = e.source_path;
        out.callee_display = !e.target_qualified.empty() ? e.target_qualified : e.target_symbol;
        out.receiver = e.receiver;
        out.receiver_kind = e.receiver_kind;
        out.call_kind = e.call_kind;
        out.call_line = e.call_line;
        out.arg_count = e.arg_count;
        out.target_qualified_symbol = e.target_qualified;

        // The callee's matching identity (bare tail; a dotted tail splits).
        std::string callee = tail_after_dot(bare_name(e.target_symbol));

        PERF_COUNTER("call_resolver.edge");

        // The language gate is keyed on the edge's own FILE language: a Python
        // or regex-edge never resolves through a type rule even when a
        // same-named C++ symbol exists (the gate below lives inside Resolver).
        // read_edges() joins files and carries f.language on the row, so this
        // is a field read — no per-edge query.
        Resolver resolver(cache, e.source_language);

        // §1 legacy: a row without the call-site fact columns never resolves —
        // its very existence predates the facts. Distinct from `unresolved`,
        // which means "facts exist and they do not resolve".
        if (!e.facts_recorded) {
            out.state = ResolutionState::legacy_unknown;
            out.reason = UnresolvedReason::legacy_call_site;
        } else if (e.receiver_kind == "expression") {
            // Computed receiver (f().run, vec[i].m): display text only.
            out.state = ResolutionState::unresolved;
            out.reason = UnresolvedReason::indirect_receiver;
        } else if (callee.empty()) {
            out.state = ResolutionState::spelling;
        } else {
            Candidate identity;
            EdgeScratch scratch;
            UnresolvedReason reason = UnresolvedReason::none;
            bool resolved = false;

            if (e.receiver_kind == "this") {
                resolved = resolver.resolve_implicit_this(e, callee, identity, scratch);
            } else if (e.receiver_kind == "named") {
                resolved = resolver.resolve_receiver_declared(e, callee, identity, scratch, reason);
                if (!resolved && scratch.candidates.empty() && reason == UnresolvedReason::none) {
                    resolved = resolver.resolve_receiver_as_type(e, callee, identity, scratch);
                }
            } else {
                // No recorded receiver classification: the candidate ladder only.
                resolved = resolver.resolve_free_call(e, callee, identity, scratch);
            }

            if (resolved) {
                out.resolved_qualified_name = identity.qualified_name;
                out.state = scratch.narrowed_by_arity ? ResolutionState::narrowed_arity
                                                      : ResolutionState::resolved_declared;
                if (!scratch.via_base.empty()) {
                    out.state = ResolutionState::resolved_base_declared;
                    out.via = "via " + scratch.via_base;
                } else if (e.receiver_kind == "this") {
                    out.via = "this";
                } else if (!e.receiver.empty()) {
                    out.via = e.receiver;
                }
                if (scratch.narrowed_by_arity) out.omitted_candidate_count = scratch.omitted_candidate_count;
            } else if (!scratch.candidates.empty()) {
                out.state = ResolutionState::ambiguous_candidates;
                size_t take = std::min(scratch.candidates.size(), kMaxCandidates);
                for (size_t i = 0; i < take; ++i) out.candidates.push_back(identity_of(scratch.candidates[i]));
                if (scratch.candidates.size() > take) out.candidates_truncated = true;
            } else if (reason != UnresolvedReason::none) {
                out.state = ResolutionState::unresolved;
            } else {
                out.state = ResolutionState::spelling; // facts exist, no identity found
            }
            out.reason = reason;
        }

        // Query-tier promotion: an edge whose answer came from type/scope/base
        // resolution names the query stronger than the SQL tier that fetched it
        // (plan Phase 4's declaration_resolved / base_declared tiers).
        switch (out.state) {
            case ResolutionState::resolved_declared:
            case ResolutionState::narrowed_arity:
            case ResolutionState::resolved_via_declaration_initializer:
                result.query_tier = Tier::declaration_resolved;
                break;
            case ResolutionState::resolved_base_declared:
                if (result.query_tier != Tier::declaration_resolved) result.query_tier = Tier::base_declared;
                break;
            default:
                break;
        }

        if (out.state == ResolutionState::ambiguous_candidates) {
            result.ambiguous = true;
            for (const auto& c : out.candidates) candidate_union.insert(c);
        }
        if (out.state == ResolutionState::unresolved || out.state == ResolutionState::legacy_unknown) {
            ++result.unresolved_count;
        }
        if (out.candidates_truncated) result.truncated = true;
        result.edges.push_back(std::move(out));
    }

    // Candidate identities ride as full MCP-04 strings (file_path | qualified
    // name (type)) — the envelope passes them through unchanged, which is what
    // makes a candidate targetable by symbol_summary/symbol_source.
    for (const auto& identity : candidate_union) {
        if (result.candidates.size() >= kMaxCandidates) {
            result.candidate_cap_hit = true;
            break;
        }
        Candidate c;
        size_t sep = identity.find(" | ");
        c.file_path = (sep == std::string::npos) ? identity : identity.substr(0, sep);
        std::string rest = (sep == std::string::npos) ? "" : identity.substr(sep + 3);
        size_t paren = rest.rfind(" (");
        c.qualified_name = (paren == std::string::npos) ? rest : rest.substr(0, paren);
        if (paren != std::string::npos) c.symbol_type = rest.substr(paren + 2, rest.size() - paren - 3);
        result.candidates.push_back(std::move(c));
    }

    if (cache.failed()) {
        // A candidate read failed mid-resolution: the result is not complete.
        result.failure = store.get_error();
    }

    PERF_VALUE("call_resolver.edges", static_cast<int>(result.edges.size()));
    PERF_VALUE("call_resolver.ambiguous", result.ambiguous ? 1 : 0);
    return result;
}

const char* tier_name(Tier tier) {
    switch (tier) {
        case Tier::exact_call_site_spelling: return "exact_call_site_spelling";
        case Tier::qualified_identity: return "qualified_identity";
        case Tier::bare_exact: return "bare_exact";
        case Tier::declaration_resolved: return "declaration_resolved";
        case Tier::base_declared: return "base_declared";
        case Tier::by_tail: return "by_tail";
        case Tier::substring: return "substring";
    }
    return "substring";
}

const char* resolution_state_name(ResolutionState state) {
    switch (state) {
        case ResolutionState::resolved_declared: return "declared";
        case ResolutionState::narrowed_arity: return "narrowed_arity";
        case ResolutionState::resolved_base_declared: return "declared_base";
        case ResolutionState::resolved_via_declaration_initializer: return "declared_initializer";
        case ResolutionState::spelling: return "spelling";
        case ResolutionState::ambiguous_candidates: return "ambiguous";
        case ResolutionState::unresolved: return "unresolved";
        case ResolutionState::legacy_unknown: return "legacy_unknown";
    }
    return "legacy_unknown";
}

const char* unresolved_reason_name(UnresolvedReason reason) {
    switch (reason) {
        case UnresolvedReason::none: return "none";
        case UnresolvedReason::auto_deduction: return "auto_deduction";
        case UnresolvedReason::template_arguments: return "template_arguments";
        case UnresolvedReason::indirect_receiver: return "indirect_receiver";
        case UnresolvedReason::function_pointer: return "function_pointer";
        case UnresolvedReason::legacy_call_site: return "legacy_call_site";
        case UnresolvedReason::parse_error_guarded: return "parse_error_guarded";
    }
    return "none";
}

} // namespace call_resolver
