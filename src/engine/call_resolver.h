#pragma once

#include "knowledge_store.h"

#include <string>
#include <vector>

namespace call_resolver {

// PAR-03: how strongly one persisted call edge resolved against the live symbol
// inventory at QUERY time. The index stores syntactic facts only (spelling,
// receiver, arity); the meaning is assigned here, from the same read path every
// other consumer uses, so a deleted or re-indexed file can never anchor a
// resolution. An edge's state is always its strongest provable answer; nothing
// here claims more than the recorded facts support (PAR-02/PAR-03 discipline).
enum class ResolutionState {
    // The callee identity was found as a live declaration: through the
    // receiver's declared type, an implicit `this`, or the enclosing scope of a
    // free call. "declared" = the answer is a symbol the index knows exists.
    resolved_declared,
    // Several same-name candidates narrowed to one by written arity vs declared
    // arity. Weaker than declared: default arguments or a variadic signature
    // can make the narrowing wrong (stated through omitted_candidate_count and
    // a hint, never hidden).
    narrowed_arity,
    // The receiver's declared type has no such member; a DECLARED base class of
    // it does, found by a bounded walk over recorded base_types. Tagged with
    // the base actually used ("via Base").
    resolved_base_declared,
    // The receiver name was initialized through `new T` at its declaration:
    // T is what the name holds (weaker than a declared type spelling).
    resolved_via_declaration_initializer,
    // The edge names a callee spelling and nothing resolved it to an identity.
    // This is an honest "we know who was called by text only" state.
    spelling,
    // Resolution produced more than one candidate identity; the result carries
    // candidates[] instead of picking (ambiguity policy: never guess).
    ambiguous_candidates,
    // The edge could not resolve and says WHY (reason code below): auto/decltype
    // deduction, template arguments, an indirect receiver, a function pointer, a
    // legacy row predating the fact columns.
    unresolved,
    // A call edge persisted before the PAR-02/PAR-03 columns existed: the edge
    // exists, its facts do not. Distinct from `unresolved`, which means "facts
    // exist and they do not resolve" — a legacy row never had facts to fail on.
    legacy_unknown,
};

// Why an edge stayed unresolved. Every code names one documented gap; the
// envelope reports them as aggregate counts, so a caller sees WHICH limitation
// answered their query (docs/05-tools.md vocabulary).
enum class UnresolvedReason {
    none,
    auto_deduction,     // receiver declared `auto`/decltype: deduction is not performed
    template_arguments, // callee spelled with <...>: template resolution is out of scope
    indirect_receiver,  // receiver_kind "expression" (computed value)
    function_pointer,   // name declared with a pointer-to-function type locally
    legacy_call_site,   // edge predates the call-site fact columns
    parse_error_guarded, // a live include/import edge chains to a file whose index failed to parse
};

// How a query matched the call graph. Individually labelled tiers replace the
// old single `= ? OR LIKE ?` predicate (PAR-03): every answer names its own
// strength, and a weaker tier is reached only when the stronger one found
// nothing — an exact answer is never widened (the rule symbol_edges already followed).
enum class Tier {
    exact_call_site_spelling, // query spelled like a recorded call site ("objectA.execute")
    qualified_identity,       // query is a live symbol's qualified_name; answered by identity
    bare_exact,               // query equals the stored bare target/source name
    declaration_resolved,     // receiver-type / this / scope resolution produced the identity
    base_declared,            // bounded declared-base walk produced it ("via Base")
    by_tail,                  // qualified query retried on its last segment (documented fallback)
    substring,                // last resort only; always labelled + hinted, never silent
};

// One resolved call edge. `state` is the ladder's verdict for this edge;
// `candidates` holds full identities (file_path + qualified_name + symbol_type)
// when the honest answer is "several", else empty.
struct CallEdge {
    std::string caller;               // source_symbol as stored (qualified spelling)
    std::string caller_file;          // source_path
    std::string callee_display;       // how the edge names its callee: recorded call-site
                                      // spelling when present, bare target otherwise
    std::string receiver;             // recorded receiver text ("" = none/unknown)
    std::string receiver_kind;        // "named" | "this" | "expression" | "" (NULL)
    std::string call_kind;            // "direct" | "method" | "" (NULL)
    int call_line = -1;               // -1 = legacy row without the column
    int arg_count = -1;               // -1 = not recorded / variadic
    std::string target_qualified_symbol; // recorded call-site spelling of the callee ("" = NULL)
    ResolutionState state = ResolutionState::legacy_unknown;
    UnresolvedReason reason = UnresolvedReason::none;
    std::vector<std::string> candidates; // full identities when ambiguous (capped, see truncated)
    bool candidates_truncated = false;   // the candidate cap was hit on this edge
    int omitted_candidate_count = 0;     // narrowed_arity: how many candidates the arity
                                         // filter removed (the weakness is stated, not hidden)
    std::string via;                     // "this" | "<receiver>" | "via <base>" — how the
                                         // resolution reached the identity ("" when not resolved)
    std::string resolved_qualified_name; // the identity the resolver picked ("" unless resolved_*)
};

// One candidate symbol: a full identity (MCP-04 shape: file_path +
// qualified_name + symbol_type — only useful when it can be targeted exactly by
// symbol_summary/symbol_source) plus the resolution facts one lookup needs.
struct Candidate {
    int64_t file_id = 0;
    std::string file_path;
    std::string qualified_name;
    std::string name;
    std::string symbol_type;
    std::string scope;
    int start_line = 0;
    int end_line = 0;
    std::string declared_type; // recorded type text ("" = none/NULL)
    std::string base_types;    // '|' joined declared bases ("" = none/NULL)
    std::string language;      // the owning file's recorded language
    int arity = -1;            // -1 = not recorded
};

struct Options {
    bool outbound = false; // true: edges leaving the query (callees); false: entering (callers)
    int limit = 0;         // 0 = default cap on returned edges
};

// The answer to one call-graph query: every matching edge with its labelled
// state, the candidate set when any edge is ambiguous, and the tier that
// produced the answer. `query_tier` applies to the whole result (the ladder
// short-circuits at the first tier with hits), exactly like symbol search names
// one tier per query.
struct CallGraphResult {
    std::vector<CallEdge> edges;
    std::vector<Candidate> candidates; // union over ambiguous edges, deduplicated
    bool ambiguous = false;            // any edge ended ambiguous_candidates
    bool truncated = false;            // edge cap reached
    bool candidate_cap_hit = false;    // the candidate union exceeded its cap (kMaxCandidates)
    int unresolved_count = 0;          // edges in unresolved / legacy_unknown
    Tier query_tier = Tier::substring;
    std::string failure;               // non-empty when a read failed (DB-01): the result
                                       // must not be presented as a complete answer
};

// Resolve one call-graph query against the LIVE index (files.is_deleted = 0),
// per repository. This is the only public entry: candidate lookup, scope-window
// tests, arity narrowing, bounded base walks and tier selection are internal to
// this module so every consumer (dependency_graph, symbol_search callers, the
// MCP envelope) reads through one deep interface instead of re-deriving the
// ladder from SQL.
CallGraphResult query_call_graph(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                                 const std::string& query, const Options& options);

// Tier / state names as they appear in a tool envelope (shared vocabulary with
// symbol_match_tier_name: an approximate match is always named as one).
const char* tier_name(Tier tier);
const char* resolution_state_name(ResolutionState state);
const char* unresolved_reason_name(UnresolvedReason reason);

} // namespace call_resolver
