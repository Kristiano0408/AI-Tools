#include "dependency_graph.h"
#include "call_resolver.h"

#include <unordered_dense.h>
#include <algorithm>
#include <queue>
#include <iostream>

namespace dependency_graph {

std::vector<std::string> get_dependencies(knowledge_store::KnowledgeStore& store, const std::string& repo_id, const std::string& file_path) {
    std::vector<std::string> deps;
    auto rows = store.query(
        "SELECT target_path FROM dependencies WHERE repo_id = ? AND source_path = ? AND dep_type != 'call'",
        repo_id, file_path
    );
    for (const auto& row : rows) {
        deps.push_back(row[0]);
    }
    return deps;
}

std::vector<std::string> get_dependents(knowledge_store::KnowledgeStore& store, const std::string& repo_id, const std::string& file_path) {
    std::vector<std::string> dependents;
    auto rows = store.query(
        "SELECT source_path FROM dependencies WHERE repo_id = ? AND target_path = ? AND dep_type != 'call'",
        repo_id, file_path
    );
    for (const auto& row : rows) {
        dependents.push_back(row[0]);
    }
    return dependents;
}

namespace {

// One BFS level result: the reached paths, and whether the safety cap stopped
// the walk before it finished (a caller must never read a capped answer as a
// complete one).
constexpr size_t kMaxTraversalNodes = 10000;

Traversed traverse(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                   const std::string& origin, bool outbound) {
    Traversed walked;
    ankerl::unordered_dense::set<std::string> visited;
    ankerl::unordered_dense::set<std::string> discovered;
    std::queue<std::string> queue;
    discovered.insert(origin);
    queue.push(origin);

    while (!queue.empty()) {
        std::string current = queue.front();
        queue.pop();

        if (visited.count(current)) continue;
        visited.insert(current);
        if (walked.paths.size() >= kMaxTraversalNodes) { walked.truncated = true; break; }

        auto next = outbound ? get_dependencies(store, repo_id, current)
                             : get_dependents(store, repo_id, current);
        for (const auto& node : next) {
            if (!discovered.insert(node).second) continue;
            if (walked.paths.size() >= kMaxTraversalNodes) {
                walked.truncated = true;
                break;
            }
            queue.push(node);
            walked.paths.push_back(node);
        }
        if (walked.truncated) break;
    }
    if (walked.truncated) {
        std::cerr << "[dependency_graph] traversal capped at " << kMaxTraversalNodes
                  << " nodes (repo " << repo_id << ", from " << origin << ")\n";
    }
    return walked;
}

} // namespace

Traversed get_all_dependencies(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                              const std::string& file_path) {
    return traverse(store, repo_id, file_path, /*outbound=*/true);
}

// MCP-01/02: the mirror traversal. `depth > 1` was documented for the tool and
// implemented only along forward include/import edges, so dependency_graph(f_path,
// direction=in, depth=N) silently returned direct dependents while claiming the
// same transitivity it described for `out`: 'what breaks if I change this file'
// is exactly the question the reverse direction answers. Specular to
// get_all_dependencies: visited set, same include/import edges (never call
// edges), same cap, with `truncated` reported instead of assumed.
Traversed get_all_dependents(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                             const std::string& file_path) {
    return traverse(store, repo_id, file_path, /*outbound=*/false);
}

ankerl::unordered_dense::map<std::string, std::vector<std::string>> build_adjacency_list(knowledge_store::KnowledgeStore& store, const std::string& repo_id) {
    ankerl::unordered_dense::map<std::string, std::vector<std::string>> adj;
    auto rows = store.query(
        "SELECT source_path, target_path FROM dependencies WHERE repo_id = ? AND dep_type != 'call'",
        repo_id
    );
    for (const auto& row : rows) {
        adj[row[0]].push_back(row[1]);
    }
    return adj;
}

// PAR-03 (Phase 4): the SQL ladder lives in call_resolver. The old
// `(col = ? OR col LIKE ?)` single predicate — one unlabelled mixture of exact
// and substring matching — is gone: read_edges() in call_resolver.cpp runs
// individually labelled tiers (exact_call_site_spelling | qualified_identity |
// bare_exact | by_tail | substring), short-circuited at the first tier with
// hits, so an exact answer can never silently absorb fuzzy noise. These two
// functions are thin formatting wrappers: the display shape ("name (path) via
// <receiver>") is exactly what PAR-02 established and what existing callers
// and tests already read, now emitted from the resolver's structured edge.
namespace {

// The "via" annotation for one resolved edge. A resolution through a declared
// base names the base ("via Base"); an implicit-this or receiver-typed call
// names what the resolution actually went through; an unresolved-but-recorded
// method call keeps its raw receiver text, exactly as PAR-02 did. A legacy or
// direct edge has none — no invented precision.
std::string via_suffix(const call_resolver::CallEdge& edge) {
    if (!edge.via.empty()) return " via " + edge.via;
    if (edge.receiver_kind == "named" && !edge.receiver.empty()) return " via " + edge.receiver;
    return "";
}

std::string format_edge(const call_resolver::CallEdge& edge, bool outbound) {
    if (outbound) {
        // Outbound display: the callee as the edge names it (recorded
        // call-site spelling when present), with the receiver annotation.
        return edge.callee_display + " (" + edge.caller_file + ")" + via_suffix(edge);
    }
    return edge.caller + " (" + edge.caller_file + ")" + via_suffix(edge);
}

std::vector<std::string> format_edges(const call_resolver::CallGraphResult& graph, bool outbound) {
    std::vector<std::string> results;
    results.reserve(graph.edges.size());
    for (const auto& edge : graph.edges) results.push_back(format_edge(edge, outbound));
    return results;
}

} // namespace

std::vector<std::string> get_callees(knowledge_store::KnowledgeStore& store, const std::string& repo_id, const std::string& symbol_name) {
    call_resolver::Options options;
    options.outbound = true;
    return format_edges(call_resolver::query_call_graph(store, repo_id, symbol_name, options), true);
}

std::vector<std::string> get_callers(knowledge_store::KnowledgeStore& store, const std::string& repo_id, const std::string& symbol_name) {
    call_resolver::Options options;
    options.outbound = false;
    return format_edges(call_resolver::query_call_graph(store, repo_id, symbol_name, options), false);
}

// Structured access to the same answer: every consumer that needs resolution
// states, candidates or tiers (the MCP envelope, symbol_search's caller
// annotations) reads through this instead of re-deriving anything from SQL.
call_resolver::CallGraphResult get_call_graph(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                                              const std::string& symbol_name, bool outbound,
                                              const call_resolver::Options& options) {
    auto query_options = options;
    query_options.outbound = outbound;
    return call_resolver::query_call_graph(store, repo_id, symbol_name, query_options);
}

}
