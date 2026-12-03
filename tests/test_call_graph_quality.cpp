#include "engine/call_resolver.h"
#include "engine/indexer.h"
#include "engine/knowledge_store.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const std::string& message) {
    if (condition) {
        std::cout << "  PASS: " << message << "\n";
    } else {
        std::cout << "  FAIL: " << message << "\n";
        ++failures;
    }
}

std::set<std::string> caller_names(const call_resolver::CallGraphResult& result) {
    std::set<std::string> callers;
    for (const auto& edge : result.edges) callers.insert(edge.caller);
    return callers;
}

struct Metrics {
    size_t true_positive = 0;
    size_t false_positive = 0;
    size_t false_negative = 0;
    double precision() const {
        const size_t total = true_positive + false_positive;
        return total == 0 ? 1.0 : static_cast<double>(true_positive) / total;
    }
    double recall() const {
        const size_t total = true_positive + false_negative;
        return total == 0 ? 1.0 : static_cast<double>(true_positive) / total;
    }
};

Metrics measure(const std::set<std::string>& actual, const std::set<std::string>& expected) {
    Metrics metrics;
    for (const auto& caller : actual) {
        if (expected.count(caller)) ++metrics.true_positive;
        else ++metrics.false_positive;
    }
    for (const auto& caller : expected)
        if (!actual.count(caller)) ++metrics.false_negative;
    return metrics;
}

} // namespace

int run_call_graph_quality_tests() {
    namespace fs = std::filesystem;
    failures = 0;
    const fs::path temp = fs::temp_directory_path() / "ai-tools-callgraph-quality";
    const fs::path fixtures = fs::path(__FILE__).parent_path() / "fixtures" / "callgraph";
    std::error_code ec;
    fs::remove_all(temp, ec);
    fs::create_directories(temp, ec);
    check(!ec, "call-graph quality temp directory created");
    if (ec) return failures;

    for (const char* name : {"calls.cpp", "calls.py"}) {
        fs::copy_file(fixtures / name, temp / name, fs::copy_options::overwrite_existing, ec);
        check(!ec, std::string("call-graph fixture copied: ") + name);
        if (ec) {
            ec.clear();
            fs::remove_all(temp, ec);
            return failures;
        }
    }

    knowledge_store::KnowledgeStore store;
    check(store.open((temp / "quality.db").string()), "call-graph quality store opens");
    if (!store.is_open()) {
        fs::remove_all(temp, ec);
        return failures;
    }
    auto cpp_index = indexer::index_file(store, (temp / "calls.cpp").string(), "callgraph-quality");
    auto py_index = indexer::index_file(store, (temp / "calls.py").string(), "callgraph-quality");
    check(cpp_index.indexed && py_index.indexed, "C++ and Python call-graph fixtures indexed");

    call_resolver::Options inbound;
    const auto exact = call_resolver::query_call_graph(store, "callgraph-quality", "objectA.execute", inbound);
    const std::set<std::string> expected_exact{"CallerA::drive_a"};
    const auto exact_names = caller_names(exact);
    check(exact_names == expected_exact && exact.edges.size() == 1,
          "exact call-site query returns only the objectA caller");
    const auto bare = call_resolver::query_call_graph(store, "callgraph-quality", "execute", inbound);
        const std::set<std::string> expected_bare{"CallerA::drive_a", "CallerB::drive_b", "Runner::invoke",
                                               "drive_expression", "drive_python"};
    const auto bare_names = caller_names(bare);
    const Metrics final_bare = measure(bare_names, expected_bare);
    check(bare_names == expected_bare, "bare exact query preserves all and only execute callers");
    const bool expression_unresolved = std::any_of(bare.edges.begin(), bare.edges.end(), [](const auto& edge) {
        return edge.caller == "drive_expression" && edge.state == call_resolver::ResolutionState::unresolved &&
               edge.reason == call_resolver::UnresolvedReason::indirect_receiver;
    });
    check(expression_unresolved, "computed receiver stays unresolved with an explicit reason");
    const bool python_spelling = std::any_of(bare.edges.begin(), bare.edges.end(), [](const auto& edge) {
        return edge.caller == "drive_python" && edge.state == call_resolver::ResolutionState::spelling;
    });
    check(python_spelling, "Python call remains spelling-only");
    const bool implicit_this_resolved = std::any_of(bare.edges.begin(), bare.edges.end(), [](const auto& edge) {
        return edge.caller == "Runner::invoke" && edge.receiver_kind == "this" &&
               edge.state == call_resolver::ResolutionState::resolved_declared &&
               edge.resolved_qualified_name == "Runner::execute";
    });
    check(implicit_this_resolved, "implicit-this call resolves to the declared method identity");

    const auto narrowed = call_resolver::query_call_graph(store, "callgraph-quality", "overloaded", inbound);
    const bool arity_narrowed = std::any_of(narrowed.edges.begin(), narrowed.edges.end(), [](const auto& edge) {
        return edge.caller == "drive_overloaded" && edge.state == call_resolver::ResolutionState::narrowed_arity &&
               edge.omitted_candidate_count == 1;
    });
    check(arity_narrowed, "written arity narrows an overload set and reports omitted candidates");
    const auto same_arity = call_resolver::query_call_graph(store, "callgraph-quality", "same_arity", inbound);
    const bool overload_ambiguous = std::any_of(same_arity.edges.begin(), same_arity.edges.end(), [](const auto& edge) {
        return edge.caller == "drive_same_arity" && edge.state == call_resolver::ResolutionState::ambiguous_candidates;
    });
    check(overload_ambiguous, "same-arity overloads remain ambiguous rather than being guessed");

    // Reconstruct the pre-PAR-03 bare predicate (= ? OR LIKE '%query%') over
    // the same fixture as a reproducible baseline, without changing production
    // code or the repository's current index.
    auto legacy_rows = store.query(
        "SELECT DISTINCT source_symbol FROM dependencies WHERE repo_id = ? AND dep_type = 'call' "
        "AND (target_symbol = ? OR target_symbol LIKE ?)",
        "callgraph-quality", "execute", "%execute%");
    std::set<std::string> legacy_names;
    for (const auto& row : legacy_rows)
        if (!row.empty()) legacy_names.insert(row[0]);
    const Metrics baseline_bare = measure(legacy_names, expected_bare);
    std::cout << "Call graph quality (fixture callers, query='execute')\n"
              << "  baseline legacy predicate: TP=" << baseline_bare.true_positive
              << " FP=" << baseline_bare.false_positive << " FN=" << baseline_bare.false_negative
              << " precision=" << baseline_bare.precision() << " recall=" << baseline_bare.recall() << "\n"
              << "  PAR-02/PAR-03 resolver:     TP=" << final_bare.true_positive
              << " FP=" << final_bare.false_positive << " FN=" << final_bare.false_negative
              << " precision=" << final_bare.precision() << " recall=" << final_bare.recall() << "\n";
    check(baseline_bare.false_positive > final_bare.false_positive,
          "labelled exact tier removes the legacy substring false positive");
    check(final_bare.precision() == 1.0 && final_bare.recall() == 1.0,
          "final fixture caller precision and recall are both 1.0");

    fs::remove_all(temp, ec);
    std::cout << (failures == 0 ? "[call-graph quality] ALL PASSED\n"
                                : "[call-graph quality] " + std::to_string(failures) + " FAILURES\n");
    return failures;
}