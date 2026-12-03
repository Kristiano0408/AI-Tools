#pragma once

#include "call_resolver.h"
#include "knowledge_store.h"
#include <unordered_dense.h>
#include <string>
#include <vector>

namespace dependency_graph {

// Get dependencies for a file
std::vector<std::string> get_dependencies(knowledge_store::KnowledgeStore& store, const std::string& repo_id, const std::string& file_path);

// Get dependents (files that depend on this file)
std::vector<std::string> get_dependents(knowledge_store::KnowledgeStore& store, const std::string& repo_id, const std::string& file_path);

// A transitive traversal result: the reached paths in BFS order, plus whether
// the safety cap ended the walk early. `truncated` is what lets a tool report a
// partial answer as partial instead of passing it on as the complete set.
struct Traversed {
    std::vector<std::string> paths;
    bool truncated = false;
};

// Get all dependencies (transitive)
Traversed get_all_dependencies(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                               const std::string& file_path);

// Get all dependents (transitive, reverse include/import edges). MCP-01/02: the
// tool documents depth>1 transitivity in both directions, and answering
// 'what breaks if I change this file' needs exactly this direction.
Traversed get_all_dependents(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                             const std::string& file_path);

// Symbol-level: what the symbol calls (callees). Thin formatting wrapper over
// call_resolver::query_call_graph (PAR-03): the display shape is unchanged,
// the tier ladder and resolution states live in the resolver.
std::vector<std::string> get_callees(knowledge_store::KnowledgeStore& store, const std::string& repo_id, const std::string& symbol_name);

// Symbol-level: what calls the symbol (callers). Same wrapper, inbound direction.
std::vector<std::string> get_callers(knowledge_store::KnowledgeStore& store, const std::string& repo_id, const std::string& symbol_name);

// The structured call-graph answer (PAR-03): edges with their labelled
// resolution state, candidate identities when the honest answer is "several",
// and the tier that produced the result. This is what the MCP envelope and
// symbol_search's caller annotations read; get_callers/get_callees above are
// the string-shaped convenience for callers that only want the display.
call_resolver::CallGraphResult get_call_graph(knowledge_store::KnowledgeStore& store, const std::string& repo_id,
                                              const std::string& symbol_name, bool outbound,
                                              const call_resolver::Options& options = {});

// Build adjacency list
ankerl::unordered_dense::map<std::string, std::vector<std::string>> build_adjacency_list(knowledge_store::KnowledgeStore& store, const std::string& repo_id);

}
