// Aggregate test runner: runs all test suites and reports combined result.

#include <iostream>

int run_parser_tests();
int run_store_tests();
int run_tools_tests();
int run_snapshot_consistency_tests();
int run_db_transaction_tests();
int run_symbol_summary_tests();
int run_repo_summary_tests();
int run_call_graph_quality_tests();
int run_scan_bench_tests();
int run_text_search_tests();
int run_index_parallel_tests();

int main() {
    int total = 0;

    std::cout << "=== Parser tests ===\n";
    total += run_parser_tests();

    std::cout << "\n=== Store / cache / repository tests ===\n";
    total += run_store_tests();

    std::cout << "\n=== Snapshot consistency tests (IDX-03) ===\n";
    total += run_snapshot_consistency_tests();

    std::cout << "\n=== DB transaction tests (DB-01) ===\n";
    total += run_db_transaction_tests();

    std::cout << "\n=== Symbol summary tests (SUM-01) ===\n";
    total += run_symbol_summary_tests();

    std::cout << "\n=== Repository summary / knowledge revision tests (SUM-02) ===\n";
    total += run_repo_summary_tests();

    std::cout << "\n=== Call graph quality (PAR-02/PAR-03) ===\n";
    total += run_call_graph_quality_tests();
    std::cout << "=== Scan baselines (FS-01, measure only) ===\n";
    total += run_scan_bench_tests();
    std::cout << "\n=== Tools / server tests ===\n";
    total += run_tools_tests();

    std::cout << "\n=== Text search (FTS5 / LIKE fallback) ===\n";
    total += run_text_search_tests();

    std::cout << "\n=== Parallel indexing equivalence ===\n";
    total += run_index_parallel_tests();

    std::cout << "\n" << (total == 0 ? "ALL TESTS PASSED" : std::to_string(total) + " TOTAL FAILURES") << "\n";
    return total == 0 ? 0 : 1;
}
