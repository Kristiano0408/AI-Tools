// Tests for the MCP tool layer (tools::call_tool), the MCP resources layer
// (resources::list/read/templates_list), the MCP workspace roots state
// (workspace_roots) and the JSON-RPC server.

#include "server/tools.h"
#include "server/tools_internal.h"
#include "server/prompts.h"
#include "server/resources.h"
#include "server/server.h"
#include "server/workspace_roots.h"
#include "engine/cache_manager.h"
#include "engine/knowledge_store.h"
#include "engine/repository.h"
#include "engine/indexer.h"
#include "engine/summary_store.h"
#include "utils/process_runner.h"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

using namespace nlohmann;

static int failures = 0;

static void check(bool cond, const std::string& what) {
    if (cond) {
        std::cout << "  PASS: " << what << "\n";
    } else {
        std::cout << "  FAIL: " << what << "\n";
        ++failures;
    }
}

// Unwrap a tools/call payload: {"content":[{"type":"text","text":"<json>"}],"isError":bool}
static json unwrap(const std::string& raw, bool& is_error) {
    json wrapper = json::parse(raw);
    is_error = wrapper.value("isError", false);
    if (wrapper.contains("content") && !wrapper["content"].empty()) {
        try {
            return json::parse(wrapper["content"][0]["text"].get<std::string>());
        } catch (...) {
            return wrapper["content"][0]["text"];
        }
    }
    return json();
}

static void write_file(const std::string& path, const std::string& content) {
    std::ofstream f(path);
    f << content;
}

// Fixture writes are checked: a silently-failed setup write would make a
// later assertion meaningless (DB-01 test hygiene).
static void must_execute(knowledge_store::KnowledgeStore& store, const std::string& sql,
                         const std::vector<std::string>& params = {}) {
    if (!knowledge_store::KnowledgeStore::statement_ok(store.execute(sql, params))) {
        std::cout << "  FAIL: fixture setup write failed: " << sql << " (" << store.get_error() << ")\n";
        ++failures;
    }
}

int run_tools_tests() {
    failures = 0;
    namespace fs = std::filesystem;

    fs::path tmp = fs::temp_directory_path() / "ai-tools-tool-tests";
    fs::remove_all(tmp);
    fs::create_directories(tmp);
    setenv("HOME", tmp.c_str(), 1);
    setenv("AI_TOOLS_DATA_DIR", (tmp / ".ai-tools").c_str(), 1);
    setenv("AI_TOOLS_COVERAGE_GATE_MS", "0", 1);

    std::string repo_root = (tmp / "sample").string();
    fs::create_directories(repo_root);
    write_file(repo_root + "/main.cpp", R"cpp(
#include "greeter.h"

int main() {
    greet("world");
    return 0;
}
)cpp");
    write_file(repo_root + "/greeter.h", "#pragma once\nvoid greet(const char* name);\n");
    write_file(repo_root + "/greeter.cpp", "#include \"greeter.h\"\n#include <cstdio>\nclass Widget {};\nvoid greet(const char* name) { printf(\"hi %s\\n\", name); }\n");

    repository::RepoInfo repo = repository::get_or_create_repository(repo_root);
    check(!repo.repo_id.empty(), "sample repo registered");

    // ---- MCP-01/MCP-02: schema and handler argument contract ----
    {
        bool err = false;
        json schemas = json::parse(tools::list_tools());
        bool contract_matches = true;
        for (const auto& schema : schemas) {
            const std::string tool_name = schema.at("name").get<std::string>();
            const auto honored = tools::honored_arguments_for(tool_name);
            const json& properties = schema.at("inputSchema").at("properties");
            for (auto it = properties.begin(); it != properties.end(); ++it) {
                if (it.key() == "repo_id") continue; // common routing handled before dispatch
                bool found = false;
                for (const auto& name : honored) if (name == it.key()) found = true;
                if (!found) contract_matches = false;
            }
            for (const auto& name : honored)
                if (!properties.contains(name)) contract_matches = false;
        }
        check(contract_matches, "every declared tool argument has a handler and vice versa");

        json typo = unwrap(tools::call_tool("repository_search",
                                           {{"query", ""}, {"symboltype", "function"}}), err);
        check(err && typo.is_string() && typo.get<std::string>().find("symboltype") != std::string::npos &&
                  typo.get<std::string>().find("symbol_type") != std::string::npos,
              "unknown argument is rejected with a correction hint instead of ignored");

        json wrong_type = unwrap(tools::call_tool("symbol_search",
                                                  {{"name", "main"}, {"limit", "5"}}), err);
        check(err && wrong_type.is_string() && wrong_type.get<std::string>().find("limit") != std::string::npos &&
                  wrong_type.get<std::string>().find("integer") != std::string::npos,
              "wrong JSON argument type is a tool error, not a JSON-RPC exception");

        json bad_enum = unwrap(tools::call_tool("dependency_graph",
                                                {{"file_path", "main.cpp"}, {"direction", "sideways"}}), err);
        check(err && bad_enum.is_string() && bad_enum.get<std::string>().find("both") != std::string::npos,
              "invalid direction enum is rejected with its supported values");

        json bad_symbol_type = unwrap(tools::call_tool("symbol_search",
                                                       {{"name", "main"}, {"symbol_type", "nonsense"}}), err);
        check(err && bad_symbol_type.is_string() &&
                  bad_symbol_type.get<std::string>().find("async_function") != std::string::npos,
              "unsupported symbol_type is rejected explicitly");

        json bad_analysis = unwrap(tools::call_tool("code_analysis", {{"analysis_type", "everything"}}), err);
        check(err && bad_analysis.is_string() &&
                  bad_analysis.get<std::string>().find("stats") != std::string::npos &&
                  bad_analysis.get<std::string>().find("symbols") != std::string::npos,
              "unsupported analysis_type is rejected with the supported modes");

        json both_graph_targets = unwrap(tools::call_tool("dependency_graph",
            {{"file_path", "main.cpp"}, {"symbol", "main"}}), err);
        check(err && both_graph_targets.is_string() &&
                  both_graph_targets.get<std::string>().find("exactly one target") != std::string::npos,
              "dependency_graph refuses two targets rather than silently shadowing file_path");
    }

    // ---- index ----
    {
        bool err;
        json r = unwrap(tools::call_tool("index", {{"repo_id", repo.repo_id}}), err);
        check(!err, "index tool succeeds");
        check(r.value("files_indexed", 0) == 3, "index tool indexed 3 files");

        json by_type = unwrap(tools::call_tool("repository_search",
            {{"repo_id", repo.repo_id}, {"query", "Widget"}, {"symbol_type", "class"}}), err);
        check(!err && by_type["symbols"].size() == 1 &&
                  by_type["symbols"][0].get<std::string>().find("Widget (class)") != std::string::npos,
              "repository_search applies symbol_type to symbol results");

        json by_file_type = unwrap(tools::call_tool("repository_search",
            {{"repo_id", repo.repo_id}, {"query", "greet"}, {"file_type", "header"}}), err);
        bool header_only = !by_file_type["symbols"].empty();
        for (const auto& symbol : by_file_type["symbols"])
            if (symbol.get<std::string>().find("greeter.h") == std::string::npos) header_only = false;
        check(!err && header_only && by_file_type.value("filters_applied", json::array()).size() == 1,
              "repository_search applies file_type to symbols and reports the active filter");

        json cross_filtered = unwrap(tools::call_tool("repository_search",
            {{"query", "greet"}, {"scope", repo_root}, {"file_type", "header"},
             {"symbol_type", "function"}}), err);
        bool cross_headers_only = !cross_filtered["symbols"].empty();
        for (const auto& symbol : cross_filtered["symbols"])
            if (symbol.get<std::string>().find("greeter.h") == std::string::npos) cross_headers_only = false;
        check(!err && cross_headers_only && !cross_filtered["files"].empty(),
              "repository_search applies scope/file_type/symbol_type in cross-repository mode");

        json typed = unwrap(tools::call_tool("symbol_search",
            {{"repo_id", repo.repo_id}, {"name", "Widget"}, {"symbol_type", "class"}}), err);
        check(!err && typed["symbols"].size() == 1 && typed.value("match_mode", "") == "exact_name",
              "symbol_search applies symbol_type and reports exact-name confidence");

        json partial = unwrap(tools::call_tool("symbol_search",
            {{"repo_id", repo.repo_id}, {"name", "idge"}}), err);
        check(!err && !partial["symbols"].empty() && partial.value("match_mode", "") == "substring" &&
                  partial.contains("hint"),
              "symbol_search performs the documented substring fallback and labels it approximate");

        json stats_only = unwrap(tools::call_tool("code_analysis",
            {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"}, {"analysis_type", "stats"}}), err);
        check(!err && stats_only.contains("code_lines") && !stats_only.contains("symbols"),
              "code_analysis stats mode returns line metrics only");
        json symbols_only = unwrap(tools::call_tool("code_analysis",
            {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"}, {"analysis_type", "symbols"}}), err);
        check(!err && symbols_only.contains("symbols") && !symbols_only.contains("code_lines"),
              "code_analysis symbols mode returns symbol counts only");

        json null_optional = unwrap(tools::call_tool("symbol_search",
            {{"name", "main"}, {"repo_id", repo.repo_id}, {"symbol_type", nullptr}}), err);
        check(!err && !null_optional["symbols"].empty(),
              "explicit null optional is omitted without dropping sibling arguments");
    }

    // ---- file_content (inspect, with MCP-03 retrieval modes) ----
    {
        bool err;
        // MCP-03: the default is now the cheap level. A call with no range and no
        // mode must answer the structural question without paying for the source.
        json r = unwrap(tools::call_tool("file_content", {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"}}), err);
        check(!err, "file_content succeeds");
        check(r.value("mode", "") == "outline" && r.value("mode_decided_by", "") == "default",
              "no range and no mode resolves to the cheap 'outline' level");
        check(r.value("language", "") == "cpp", "language reported");
        check(r.contains("content_hash"), "content hash reported");
        check(r.value("index_status", "") == "fresh", "index status fresh");
        check(!r.contains("content") && r.value("content_omitted", false),
              "outline returns no file text (the MCP-03 breaking default)");
        check(!r["symbols"].empty(), "symbols returned from index");
        bool outline_identity = false;
        for (const auto& sym : r["symbols"]) {
            if (sym["name"] == "main" && sym.contains("symbol") && sym.contains("qualified_name") &&
                sym.contains("body_hash") && sym.contains("start_line") && sym.contains("end_line"))
                outline_identity = true;
        }
        check(outline_identity,
              "outline symbols carry the MCP-04 identity (qualified name + lines + body hash)");
        check(!r["symbols"].begin()->contains("signature"),
              "outline does not pay for signature text (mode 'signature' does)");
        check(r.contains("summary_status"), "outline reports the file summary's state, without its text");

        // MCP-03: the whole-file behaviour is still available, only explicitly.
        json explicit_source = unwrap(tools::call_tool("file_content",
            {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"}, {"mode", "source"}}), err);
        check(!err && explicit_source.value("content", "").find("greet") != std::string::npos &&
                  explicit_source.value("mode_decided_by", "") == "explicit",
              "mode 'source' without a range still returns the whole file, when asked");
        check(!explicit_source.value("hint", "").empty(),
              "an unscoped whole-file read says so and names the cheaper options");
        json full = unwrap(tools::call_tool("file_content",
            {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"}, {"mode", "full"}}), err);
        check(!err && full.value("content", "").find("greet") != std::string::npos &&
                  !full.value("summary_status", "").empty() && full.contains("symbols"),
              "mode 'full' is the metadata+symbols+summary+content opt-in");

        // MCP-03: a line range alone implies 'source', so a ranged call written
        // before modes existed behaves exactly as it used to.
        json ranged = unwrap(tools::call_tool("file_content", {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"}, {"start_line", 5}, {"end_line", 6}}), err);
        check(!err && ranged["content"].get<std::string>().find("greet") != std::string::npos, "line range read works");
        check(ranged.value("returned_lines", 0) == 2, "range returns exactly requested lines");
        check(ranged.value("mode", "") == "source" && ranged.value("mode_decided_by", "") == "line_range",
              "a range without mode implies 'source' (back-compat rule, reported)");

        // The other levels: the answer each one exists to give.
        json metadata = unwrap(tools::call_tool("file_content",
            {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"}, {"mode", "metadata"}}), err);
        check(!err && metadata.value("language", "") == "cpp" && !metadata.contains("symbols") &&
                  !metadata.contains("content"),
              "mode 'metadata' answers size/hash/status only (cheapest level)");
        json signatures = unwrap(tools::call_tool("file_content",
            {{"repo_id", repo.repo_id}, {"file_path", "greeter.cpp"}, {"mode", "signature"}}), err);
        bool signature_found = false;
        for (const auto& sym : signatures.value("symbols", json::array()))
            if (sym.value("name", "") == "greet" && sym.value("signature", "").find("void greet") != std::string::npos)
                signature_found = true;
        check(!err && signature_found, "mode 'signature' returns each symbol's declared signature");
        check(!signatures.contains("content") && signatures.value("content_omitted", false),
              "mode 'signature' still returns no file body");

        // invalid range rejected
        unwrap(tools::call_tool("file_content", {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"}, {"start_line", 5}, {"end_line", 2}}), err);
        check(err, "invalid line range rejected");

        // MCP-03 (step 4): AI_TOOLS_FILE_CONTENT_MAX_BYTES truncation cap
        setenv("AI_TOOLS_FILE_CONTENT_MAX_BYTES", "40", 1);
        json capped = unwrap(tools::call_tool("file_content",
            {{"repo_id", repo.repo_id}, {"file_path", "greeter.cpp"}, {"mode", "source"}}), err);
        unsetenv("AI_TOOLS_FILE_CONTENT_MAX_BYTES");
        check(!err && capped.value("content_truncated", false),
              "oversized file_content response is flagged content_truncated");
        check(capped.value("content_bytes_returned", 0) == 40 &&
                  capped.value("content_bytes_total", 0) > 40 &&
                  capped.value("content", "").size() == 40,
              "content is capped exactly at configured bound, reporting total bytes");
        check(capped.value("hint", "").find("start_line=") != std::string::npos &&
                  capped.value("hint", "").find("AI_TOOLS_FILE_CONTENT_MAX_BYTES") != std::string::npos,
              "capped hint gives resumable start_line and points to env override");

        // Verify cap disabled with 0
        setenv("AI_TOOLS_FILE_CONTENT_MAX_BYTES", "0", 1);
        json uncapped = unwrap(tools::call_tool("file_content",
            {{"repo_id", repo.repo_id}, {"file_path", "greeter.cpp"}, {"mode", "source"}}), err);
        unsetenv("AI_TOOLS_FILE_CONTENT_MAX_BYTES");
        check(!err && !uncapped.value("content_truncated", false) &&
                  uncapped.value("content", "").size() > 40,
              "cap <= 0 disables output truncation on file_content");

        // MCP-03 / 11b: symbols pagination on file_content (limit/offset)
        json paged_syms = unwrap(tools::call_tool("file_content",
            {{"repo_id", repo.repo_id}, {"file_path", "greeter.cpp"}, {"mode", "outline"},
             {"limit", 1}, {"offset", 0}}), err);
        check(!err && paged_syms.value("symbols_truncated", false) &&
                  paged_syms.value("symbols_returned", 0) == 1 &&
                  paged_syms.value("symbols_total", 0) >= 2 &&
                  paged_syms.value("symbols_next_offset", -1) == 1,
              "file_content symbols honor limit and publish pagination fields (11b)");
        json paged_syms2 = unwrap(tools::call_tool("file_content",
            {{"repo_id", repo.repo_id}, {"file_path", "greeter.cpp"}, {"mode", "outline"},
             {"limit", 1}, {"offset", 1}}), err);
        check(!err && !paged_syms2["symbols"].empty() &&
                  paged_syms["symbols"][0]["symbol"] != paged_syms2["symbols"][0]["symbol"],
              "file_content symbol pages do not overlap");

        // MCP-01 contract for the new argument: an out-of-domain mode is refused
        // with the levels it may choose from, never silently replaced.
        bool bad_mode_err = false;
        json bad_mode = unwrap(tools::call_tool("file_content",
            {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"}, {"mode", "everything"}}), bad_mode_err);
        check(bad_mode_err && bad_mode.is_string() &&
                  bad_mode.get<std::string>().find("outline") != std::string::npos &&
                  bad_mode.get<std::string>().find("everything") != std::string::npos,
              "an invalid mode enum is rejected naming the supported levels");
    }

    // ---- boundary enforcement ----
    {
        bool err;
        unwrap(tools::call_tool("file_content", {{"repo_id", repo.repo_id}, {"file_path", "../../etc/passwd"}}), err);
        check(err, "path escaping repository rejected");
    }

    // ---- edit ----
    {
        bool err;
        json r = unwrap(tools::call_tool("edit", {
            {"repo_id", repo.repo_id},
            {"file_path", "main.cpp"},
            {"start_line", 5},
            {"end_line", 5},
            {"new_content", "    greet(\"ai-tools\");"}}), err);
        check(!err, "edit succeeds");
        check(r.value("cache_invalidated", false), "edit invalidates cache");

        std::string content = fs::path(repo_root + "/main.cpp");
        std::ifstream f(repo_root + "/main.cpp");
        std::string all((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        check(all.find("greet(\"ai-tools\")") != std::string::npos, "edit replaced correct lines");
        check(all.find("int main()") != std::string::npos, "edit preserved surrounding content");

        // After edit, the index should be refreshed automatically
        json inspected = unwrap(tools::call_tool("file_content", {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"}}), err);
        check(inspected.value("index_status", "") == "fresh", "index fresh after edit");

        // invalid edit range rejected
        unwrap(tools::call_tool("edit", {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"}, {"start_line", 3}, {"end_line", 1}, {"new_content", "x"}}), err);
        check(err, "invalid edit range rejected");

        // Out-of-range line ranges are rejected with explicit errors, never
        // silently clamped (README: "Invalid line ranges are rejected").
        std::string before_out_of_range;
        {
            std::ifstream f(repo_root + "/main.cpp");
            before_out_of_range.assign((std::istreambuf_iterator<char>(f)),
                                       std::istreambuf_iterator<char>());
        }
        // Mirror file_utils::read_lines: the writer always emits a trailing
        // newline, so a buffer ending in '\n' has exactly (newlines) lines.
        int line_count = 1;
        for (char c : before_out_of_range) line_count += (c == '\n');
        if (!before_out_of_range.empty() && before_out_of_range.back() == '\n') --line_count;
        if (line_count < 1) line_count = 1;

        bool range_err = false;
        json r_over = unwrap(tools::call_tool("edit", {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"},
            {"start_line", 2}, {"end_line", line_count + 1}, {"new_content", "x"}}), range_err);
        check(range_err && r_over.is_string() &&
                  r_over.get<std::string>().find("end_line beyond end of file") != std::string::npos,
              "end_line beyond EOF is rejected, not clamped");

        json r_start = unwrap(tools::call_tool("edit", {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"},
            {"start_line", line_count + 2}, {"end_line", line_count + 2}, {"new_content", "x"}}), range_err);
        check(range_err && r_start.is_string() &&
                  r_start.get<std::string>().find("start_line beyond end of file") != std::string::npos,
              "start_line beyond EOF is rejected");

        json r_neg = unwrap(tools::call_tool("edit", {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"},
            {"start_line", 0}, {"end_line", 2}, {"new_content", "x"}}), range_err);
        check(range_err && r_neg.is_string() &&
                  r_neg.get<std::string>().find("start_line must be >= 1") != std::string::npos,
              "start_line < 1 is rejected");

        // The old implicit append (start_line == last_line + 1, previously saved
        // by the silent clamp) is now an ordinary out-of-range rejection.
        json r_append = unwrap(tools::call_tool("edit", {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"},
            {"start_line", line_count + 1}, {"end_line", line_count + 1}, {"new_content", "append"}}), range_err);
        check(range_err, "implicit append past the last line is rejected (no silent clamp)");

        // The file is untouched by every rejected call above.
        std::string after_out_of_range;
        {
            std::ifstream f(repo_root + "/main.cpp");
            after_out_of_range.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        }
        check(before_out_of_range == after_out_of_range,
              "rejected edits leave the file unchanged");

        // Boundary that must KEEP working: end_line == line_count (last line).
        // Content keeps the file valid C++ — the call-graph fixture below parses
        // main.cpp and must still see a complete translation unit.
        json r_edge = unwrap(tools::call_tool("edit", {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"},
            {"start_line", line_count}, {"end_line", line_count},
            {"new_content", "}"}}), range_err);
        check(!range_err, "end_line == last line still accepted");
        std::ifstream f_last(repo_root + "/main.cpp");
        std::string all_last((std::istreambuf_iterator<char>(f_last)), std::istreambuf_iterator<char>());
        check(!all_last.empty() && all_last.back() == '\n',
              "last-line edit rewrites the trailing line");
    }

    // ---- T-02 (DEP-01/DEP-02): editing a header through the edit tool
    // invalidates every file that includes it, end-to-end through MCP ----
    {
        bool err;
        json r = unwrap(tools::call_tool("edit", {
            {"repo_id", repo.repo_id},
            {"file_path", "greeter.h"},
            {"start_line", 2},
            {"end_line", 2},
            {"new_content", "void greet(const char* name);\nvoid greet_again(const char* name);"}}), err);
        check(!err, "edit on a header succeeds");
        check(r.value("cache_invalidated", false), "header edit reports cache invalidation");
        check(r.value("dependents_invalidated", 0) >= 2,
              "header edit reports every file that includes the header (main.cpp + greeter.cpp)");
        bool dependent_listed = false;
        for (const auto& d : r["dependents"])
            if (d.get<std::string>().find("greeter.cpp") != std::string::npos) dependent_listed = true;
        check(dependent_listed, "edit result names a dependent file of the edited header");

        // The dependents' cached knowledge is gone before any rescan: their
        // symbols were dropped by the invalidation, while the edited header
        // itself was re-indexed from the content the edit just wrote.
        json hdr = unwrap(tools::call_tool("file_content", {{"repo_id", repo.repo_id}, {"file_path", "greeter.h"}}), err);
        bool new_sym = false;
        for (const auto& sym : hdr["symbols"]) if (sym["name"] == "greet_again") new_sym = true;
        check(new_sym, "edited header re-indexed from the written snapshot (new symbol visible)");

        // A full index scan re-indexes the stale dependents and restores fresh state.
        json resc = unwrap(tools::call_tool("index", {{"repo_id", repo.repo_id}}), err);
        check(!err && resc.value("status", "") == "indexed", "rescan after header edit succeeds");
        check(resc.value("files_refreshed", 0) >= 1,
              "stale dependents are re-parsed by the rescan (DEP-01 guarantee holds integrated)");

        // An edit to a .cpp that INCLUDES the header must not invalidate the header.
        json r2 = unwrap(tools::call_tool("edit", {
            {"repo_id", repo.repo_id},
            {"file_path", "greeter.cpp"},
            {"start_line", 3},
            {"end_line", 3},
            {"new_content", "void greet(const char* name) { (void)name; }\nvoid greet_again(const char* name) { (void)name; }"}}), err);
        check(!err && r2.value("dependents_invalidated", -1) == 0,
              "editing an includer invalidates nobody (reverse-edge direction)");
    }

    // ---- DEP-03: a change made OUTSIDE the server propagates through every
    // re-indexing entry point, not only through the edit tool ----
    {
        bool err;
        // Simulate an external edit (git checkout, another editor): rewrite
        // greeter.h directly on disk, adding a new function. No tool touched it.
        write_file(repo_root + "/greeter.h",
                   "#pragma once\nvoid greet(const char* name);\nvoid greet_again(const char* name);\nvoid external_added(const char* name);\n");

        // (a) Single-file index of the externally-changed header now reports and
        //     performs the propagation (previously this path reported nothing).
        json single = unwrap(tools::call_tool("index",
            {{"repo_id", repo.repo_id}, {"file_path", "greeter.h"}}), err);
        check(!err, "single-file index of externally changed header succeeds");
        check(single.value("dependents_invalidated", 0) >= 2,
              "single-file index invalidates every file including the header (DEP-03)");
        bool listed_main = false;
        for (const auto& d : single["dependents"])
            if (d.get<std::string>().find("main.cpp") != std::string::npos) listed_main = true;
        check(listed_main, "single-file index names main.cpp as an invalidated dependent");
        // Indexing one file is partial (IDX-01) and now leaves dependents stale:
        // coverage reports that with an actionable hint, not a bare stale count.
        check(single.contains("index_coverage"), "single-file index reports coverage");
        check(single["index_coverage"].value("stale_files", 0) >= 1,
              "coverage shows dependents left stale by the single-file update");
        check(single["index_coverage"].contains("hint"),
              "stale coverage carries a hint on how to settle it (DEP-03 visibility)");

        // (b) The self-heal path (file_content re-parsing a stale header) also
        //     propagates and reports it. Re-touch the header externally first.
        write_file(repo_root + "/greeter.h",
                   "#pragma once\nvoid greet(const char* name);\nvoid greet_again(const char* name);\nvoid external_added(const char* name);\nvoid another_external();\n");
        json fc = unwrap(tools::call_tool("file_content",
            {{"repo_id", repo.repo_id}, {"file_path", "greeter.h"}}), err);
        check(!err, "file_content self-heal succeeds");
        check(fc.value("index_status", "") == "fresh", "self-healed header is fresh");
        bool saw_external_sym = false;
        for (const auto& s : fc["symbols"])
            if (s["name"].get<std::string>() == "another_external") saw_external_sym = true;
        check(saw_external_sym, "self-heal re-parsed the externally changed header");
        check(fc.value("dependents_invalidated", 0) >= 2,
              "file_content self-heal invalidates the dependents (DEP-03)");

        // (c) summary read on the changed header goes through the same path.
        write_file(repo_root + "/greeter.h",
                   "#pragma once\nvoid greet(const char* name);\nvoid greet_again(const char* name);\nvoid external_added(const char* name);\nvoid another_external();\nvoid third_external();\n");
        json sm = unwrap(tools::call_tool("summary",
            {{"repo_id", repo.repo_id}, {"file_path", "greeter.h"}}), err);
        check(!err, "summary read on externally changed header succeeds");
        check(sm.value("dependents_invalidated", 0) >= 2,
              "summary self-heal propagates to dependents (DEP-03)");

        // (d) A full scan that re-indexes an externally-changed header settles
        //     its whole dependent chain inside the scan (stabilization): the
        //     includers it invalidates are re-parsed before coverage is
        //     certified, so no stale record survives and coverage is full_fresh.
        write_file(repo_root + "/greeter.h",
                   "#pragma once\nvoid greet(const char* name);\nvoid greet_again(const char* name);\nvoid external_added(const char* name);\nvoid another_external();\nvoid third_external();\nvoid settled_final(const char* name);\n");
        json full = unwrap(tools::call_tool("index", {{"repo_id", repo.repo_id}}), err);
        check(!err && full.value("status", "") == "indexed", "full rescan after external change succeeds");
        check(full.value("dependents_invalidated", 0) >= 1,
              "full scan reports it invalidated dependents");
        // Order-agnostic settling guarantee: header + both includers re-parsed,
        // whichever of the main loop / stabilization pass did each.
        check(full.value("files_refreshed", 0) + full.value("dependents_refreshed", 0) >= 3,
              "full scan re-parsed the changed header and both of its includers");
        check(full.contains("index_coverage") &&
                  full["index_coverage"].value("stale_files", 0) == 0,
              "no stale record survives the settling scan");
        check(full.value("index_status", "") == "index_full", "coverage full_fresh after settling");

        // (e) After settling, repo-level search sees the new symbol and nothing
        //     stale (no false positives from superseded knowledge).
        json sym = unwrap(tools::call_tool("symbol_search",
            {{"repo_id", repo.repo_id}, {"name", "third_external"}}), err);
        check(!err && !sym["symbols"].empty(),
              "symbol_search finds the externally added symbol after the settling scan");
    }

    // ---- search ----
    {
        bool err;
        json r = unwrap(tools::call_tool("repository_search", {{"repo_id", repo.repo_id}, {"query", "greeter"}}), err);
        check(!err, "search succeeds");
        check(r["files"].size() >= 2, "search finds matching files");

        json scoped = unwrap(tools::call_tool("repository_search", {{"repo_id", repo.repo_id}, {"query", "main"}, {"scope", repo_root + "/subdir"}}), err);
        check(!err && scoped["files"].empty(), "scope filter excludes out-of-scope files");

        // Cross-repo search without repo_id iterates the registry
        json global = unwrap(tools::call_tool("repository_search", {{"query", "main"}}), err);
        check(!err && !global["files"].empty() && !global["symbols"].empty(), "global search (no repo_id) finds files and symbols");
    }

    // ---- symbol_search ----
    {
        bool err;
        json r = unwrap(tools::call_tool("symbol_search", {{"repo_id", repo.repo_id}, {"name", "main"}}), err);
        check(!err, "symbol_search succeeds");
        check(!r["symbols"].empty(), "symbol main found");
    }

    // ---- dependency_graph ----
    {
        bool err;
        json r = unwrap(tools::call_tool("dependency_graph", {{"repo_id", repo.repo_id}, {"file_path", repo_root + "/main.cpp"}, {"direction", "out"}}), err);
        check(!err, "dependency_graph succeeds");
        bool found = false;
        for (const auto& d : r["dependencies"]) if (d.get<std::string>().find("greeter.h") != std::string::npos) found = true;
        check(found, "include dependency resolved to real file");

        json back = unwrap(tools::call_tool("dependency_graph", {{"repo_id", repo.repo_id}, {"file_path", repo_root + "/greeter.h"}, {"direction", "in"}}), err);
        bool found_main = false;
        for (const auto& d : back["dependents"]) if (d.get<std::string>().find("main.cpp") != std::string::npos) found_main = true;
        check(found_main, "reverse dependency lookup works");

        // Symbol-level call graph
        json symdeps = unwrap(tools::call_tool("dependency_graph", {{"repo_id", repo.repo_id}, {"symbol", "greet"}, {"direction", "both"}}), err);
        check(!err, "symbol dependency query succeeds");
        check(symdeps.contains("resolution") && symdeps.contains("match_mode") &&
                  symdeps.contains("ambiguous") && symdeps.contains("candidates") &&
                  symdeps.contains("unresolved_reasons") && symdeps.contains("limitation"),
              "call graph exposes resolution, tier, ambiguity, reasons and limitations");
        bool greet_caller = false;
        for (const auto& c : symdeps["callers"]) if (c.get<std::string>().find("main") != std::string::npos) greet_caller = true;
        check(greet_caller, "symbol callers found (main -> greet)");
        check(!symdeps["edges"].is_array(), "structured edges stay omitted unless include_edges is true");
        json symdeps_edges = unwrap(tools::call_tool("dependency_graph", {{"repo_id", repo.repo_id}, {"symbol", "greet"}, {"direction", "in"}, {"include_edges", true}}), err);
        check(!err && symdeps_edges["edges"].is_array() && !symdeps_edges["edges"].empty() &&
                  symdeps_edges["edges"][0].contains("state") && symdeps_edges["edges"][0].contains("call_line"),
              "include_edges returns structured call facts and resolution state");
        json bad_include_edges = unwrap(tools::call_tool("dependency_graph", {{"repo_id", repo.repo_id}, {"symbol", "greet"}, {"include_edges", "yes"}}), err);
        check(err, "include_edges rejects a value of the wrong type");

        json callees = unwrap(tools::call_tool("dependency_graph", {{"repo_id", repo.repo_id}, {"symbol", "main"}, {"direction", "out"}}), err);
        bool greet_callee = false;
        for (const auto& c : callees["callees"]) if (c.get<std::string>().find("greet") != std::string::npos) greet_callee = true;
        check(greet_callee, "symbol callees found (main -> greet)");
    }

    // ---- summary ----
    {
        bool err;
        json w = unwrap(tools::call_tool("summary", {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"}, {"write", "program entry point"}}), err);
        check(!err && w.value("stored", false), "summary write succeeds");
        json g = unwrap(tools::call_tool("summary", {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"}}), err);
        check(g.value("summary", "") == "program entry point", "summary read back");
        check(g.value("valid", false), "summary marked valid");

        json provenance_on_read = unwrap(tools::call_tool("summary",
            {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"}, {"model_version", "model-x"}}), err);
        check(err && provenance_on_read.is_string() &&
                  provenance_on_read.get<std::string>().find("only with write") != std::string::npos,
              "summary provenance is rejected on reads instead of being ignored");
    }

    // ---- file_tree ----
    {
        bool err;
        json r = unwrap(tools::call_tool("file_tree", {{"path", repo_root}}), err);
        check(!err, "file_tree succeeds");
        check(r["tree"].size() == 3, "file_tree lists entries");
    }

    // ---- MCP-01: reverse transitive dependency traversal ----
    {
        std::string graph_root = (tmp / "reverse-graph").string();
        fs::create_directories(graph_root);
        write_file(graph_root + "/base.h", "#pragma once\nstruct Base {};\n");
        write_file(graph_root + "/middle.h", "#pragma once\n#include \"base.h\"\nstruct Middle : Base {};\n");
        write_file(graph_root + "/top.cpp", "#include \"middle.h\"\nint top() { return 0; }\n");
        repository::RepoInfo graph_repo = repository::get_or_create_repository(graph_root);
        bool err;
        json indexed = unwrap(tools::call_tool("index", {{"repo_id", graph_repo.repo_id}}), err);
        check(!err && indexed.value("status", "") == "indexed", "reverse dependency fixture indexed");

        json direct = unwrap(tools::call_tool("dependency_graph",
            {{"repo_id", graph_repo.repo_id}, {"file_path", "base.h"}, {"direction", "in"}, {"depth", 1}}), err);
        check(!err && direct["dependents"].size() == 1 &&
                  direct["traversal"] == "direct_edges",
              "reverse graph depth 1 returns only direct dependents");

        json transitive = unwrap(tools::call_tool("dependency_graph",
            {{"repo_id", graph_repo.repo_id}, {"file_path", "base.h"}, {"direction", "in"}, {"depth", 3}}), err);
        bool found_middle = false, found_top = false;
        for (const auto& path : transitive["dependents"]) {
            if (path.get<std::string>().find("middle.h") != std::string::npos) found_middle = true;
            if (path.get<std::string>().find("top.cpp") != std::string::npos) found_top = true;
        }
        check(!err && found_middle && found_top && transitive["traversal"] == "transitive_bfs",
              "reverse graph depth >1 traverses dependents transitively");

        json symbol_depth = unwrap(tools::call_tool("dependency_graph",
            {{"repo_id", graph_repo.repo_id}, {"symbol", "top"}, {"direction", "in"}, {"depth", 2}}), err);
        check(!err && symbol_depth.value("depth_not_applied", false) && symbol_depth.contains("depth_hint"),
              "symbol call-graph response states that depth >1 is not applied");
    }

    // ---- repository summary against the knowledge revision (SUM-02, MCP level)
    //
    // Isolated repository: the assertions below change what the repository
    // contains (adding a file retires a summary), and the sample repository's
    // content is relied on by the file/resource assertions around it.
    {
        bool err;
        std::string sum_root = (tmp / "sum-repo").string();
        fs::create_directories(sum_root);
        write_file(sum_root + "/core.cpp", "int core_symbol() { return 1; }\n");

        json indexed = unwrap(tools::call_tool("index", {{"path", sum_root}}), err);
        check(!err, "summary fixture repository indexed");
        std::string sum_id = indexed.value("repo_id", "");
        check(!sum_id.empty(), "summary fixture reports its repo_id");

        // Writing names the version the claim is anchored to, and reports the
        // coverage of the index that measurement came from.
        json w = unwrap(tools::call_tool("summary", {{"repo_id", sum_id},
                                                     {"write", "one-core-symbol repository"},
                                                     {"model_version", "test-model-1"},
                                                     {"prompt_version", "test-prompt-2"}}), err);
        check(!err && w.value("stored", false), "repository summary stored through the tool");
        check(w.value("summary_status", "") == "ok", "the write reports the version it attached to");
        std::string rev_written = w.value("knowledge_revision", "");
        check(rev_written.size() == 64, "the write returns the knowledge revision it anchored to");
        check(w.value("verification_state", "") == "unverified", "a stored claim starts unverified");
        check(w.value("model_version", "") == "test-model-1" &&
                  w.value("prompt_version", "") == "test-prompt-2",
              "the tool records the provenance arguments it was given");
        check(w.contains("index_coverage") &&
                  w["index_coverage"].value("complete", false),
              "the write annotates the coverage its revision was measured against");

        json rd = unwrap(tools::call_tool("summary", {{"repo_id", sum_id}}), err);
        check(!err && rd.value("summary", "") == "one-core-symbol repository" &&
                  rd.value("valid", false) && rd.value("summary_status", "") == "ok",
              "the repository summary reads back valid");
        check(rd.value("knowledge_revision", "") == rev_written,
              "the read reports the same revision the write anchored to");
        check(rd.value("stored_content_hash", "") == rev_written,
              "a valid claim's stored anchor is the current revision");
        check(rd.value("model_version", "") == "test-model-1" &&
                  rd.value("prompt_version", "") == "test-prompt-2" &&
                  !rd.value("created_at", "").empty(),
              "the read returns provenance and provenance timing");
        check(rd.contains("index_coverage") && rd.contains("index_status"),
              "the read annotates coverage next to the revision, without scanning");

        // Reproducing the IDX-04 runtime shape through the tool layer: a file
        // newer than its index stamps, bytes unchanged. The claim must survive.
        auto core_path = fs::weakly_canonical(sum_root + "/core.cpp").string();
        auto core_time = fs::last_write_time(core_path);
        fs::last_write_time(core_path, fs::file_time_type::clock::now() + std::chrono::seconds(10));
        json after_touch = unwrap(tools::call_tool("summary", {{"repo_id", sum_id}}), err);
        check(!err && after_touch.value("valid", false) &&
                  after_touch.value("summary_status", "") == "ok" &&
                  after_touch.value("knowledge_revision", "") == rev_written,
              "an mtime-only change leaves the repository summary valid (knowledge-driven freshness)");
        fs::last_write_time(core_path, core_time);

        // Resources while the claim is current: it is listable and readable.
        json rl = resources::list({{"repo_id", sum_id}});
        bool has_summary = false;
        for (const auto& r : rl["resources"])
            if (r["uri"] == "repo://" + sum_id + "/summary") has_summary = true;
        check(has_summary, "the current repository summary is listed as a resource");
        json rr = resources::read({{"uri", "repo://" + sum_id + "/summary"}});
        check(rr["contents"][0]["text"].get<std::string>() == "one-core-symbol repository",
              "the current summary is readable as a resource");

        // The regression itself: ADDING a file is a change of the knowledge the
        // summary described. The claim must become stale, and the envelope must
        // be distinguishable from "no summary stored".
        write_file(sum_root + "/extra.cpp", "int extra_symbol() { return 2; }\n");
        json rescan = unwrap(tools::call_tool("index", {{"repo_id", sum_id}}), err);
        check(!err, "the added file is picked up by a rescan");
        json stale_read = unwrap(tools::call_tool("summary", {{"repo_id", sum_id}}), err);
        check(!err, "a stale repository summary is still an ok tool call, not a tool error");
        check(stale_read.value("summary", "") == "" && !stale_read.value("valid", true),
              "superseded text is not served (it would misdescribe the repository)");
        check(stale_read.value("summary_status", "") == "stale_repository_knowledge",
              "the envelope states the claim is stale, distinguishable from 'nothing stored'");
        std::string rev_now = stale_read.value("knowledge_revision", "");
        check(rev_now.size() == 64 && rev_now != rev_written,
              "the envelope names the current revision, different from the written anchor");
        check(stale_read.value("stored_content_hash", "") == rev_written,
              "the envelope names the anchor the stale claim was written at");
        check(!stale_read.value("hint", "").empty(), "the envelope carries the recovery instruction");
        check(stale_read.value("model_version", "") == "test-model-1" &&
                  !stale_read.value("created_at", "").empty(),
              "a stale claim still reports who wrote it and when");
        check(stale_read.contains("index_coverage"), "the read annotates coverage");

        // A repository with no indexed records cannot be summarized at all, and
        // says why. The repository is registered through its own path (a path
        // that does not exist would resolve to its parent directory, so create
        // the directory first).
        {
            std::string empty_root = (tmp / "empty-registered").string();
            fs::create_directories(empty_root);
            json registered = unwrap(tools::call_tool("index", {{"path", empty_root}}), err);
            check(!err, "empty repository registered for the no-records case");
            json nowhere = unwrap(tools::call_tool("summary", {{"repo_id", registered.value("repo_id", "")},
                                                               {"write", "text with no knowledge behind it"}}), err);
            check(!nowhere.value("stored", true),
                  "a repository with no indexed records cannot be summarized (nothing was applied)");
            check(!err && nowhere.value("summary_status", "") == "no_indexed_records" &&
                      !nowhere.value("hint", "").empty(),
                  "the refusal names the reason and the next step (index first)");
        }

        // While the claim describes a superseded revision, the resource is
        // neither offered in resources/list nor silently served by resources/read.
        json rl_stale = resources::list({{"repo_id", sum_id}});
        bool listed_stale = false;
        for (const auto& r : rl_stale["resources"])
            if (r["uri"] == "repo://" + sum_id + "/summary") listed_stale = true;
        check(!listed_stale, "a stale repository summary is not listed as a resource");
        std::string stale_message;
        try {
            resources::read({{"uri", "repo://" + sum_id + "/summary"}});
            check(false, "reading a stale repository summary should raise");
        } catch (const resources::resource_error& e) {
            stale_message = e.what();
            check(e.code == -32002, "stale repository summary -> -32002");
        }
        check(stale_message.find("stale") != std::string::npos &&
                  stale_message.find("knowledge revision") != std::string::npos &&
                  stale_message.find(rev_written) != std::string::npos,
              "the resource error names the drift (stored revision vs current) instead of 'missing'");

        // Regenerate for the new revision; the stale history stops being offered.
        json w2 = unwrap(tools::call_tool("summary", {{"repo_id", sum_id},
                                                      {"write", "two-core-symbol repository"}}), err);
        check(!err && w2.value("stored", false) &&
                  w2.value("knowledge_revision", "") != rev_written,
              "the regenerated summary anchors to the new revision");
        json rl2 = resources::list({{"repo_id", sum_id}});
        bool listed_after = false;
        for (const auto& r : rl2["resources"])
            if (r["uri"] == "repo://" + sum_id + "/summary") listed_after = true;
        check(listed_after, "the regenerated summary is listed again");
        json rr2 = resources::read({{"uri", "repo://" + sum_id + "/summary"}});
        check(rr2["contents"][0]["text"].get<std::string>() == "two-core-symbol repository",
              "the regenerated summary is what the resource serves");

        // Dropping the file returns the repository to the revision the first
        // summary was written for. That claim becomes current again — the same
        // cross-version revival the store guarantees at file and symbol level —
        // while the newer claim stays as history for its own revision.
        fs::remove(sum_root + "/extra.cpp");
        unwrap(tools::call_tool("index", {{"repo_id", sum_id}}), err);
        json rl3 = resources::list({{"repo_id", sum_id}});
        bool relisted = false;
        for (const auto& r : rl3["resources"])
            if (r["uri"] == "repo://" + sum_id + "/summary") relisted = true;
        check(relisted, "the claim written for a previous revision is offered again when the repository returns to that revision");
        json rr3 = resources::read({{"uri", "repo://" + sum_id + "/summary"}});
        check(rr3["contents"][0]["text"].get<std::string>() == "one-core-symbol repository",
              "the revived resource serves the claim written for that revision, not the newer prose");

        // A change no stored claim describes retires the current one: the
        // resource disappears, and a direct read reports the drift instead of
        // serving any older prose.
        json ed0 = unwrap(tools::call_tool("edit", {{"repo_id", sum_id}, {"file_path", "core.cpp"},
                                                    {"start_line", 1}, {"end_line", 1},
                                                    {"new_content", "int core_symbol() { return 4; }"}}), err);
        check(!err, "the repository content changes through the edit tool");
        json rl4 = resources::list({{"repo_id", sum_id}});
        bool listed4 = false;
        for (const auto& r : rl4["resources"])
            if (r["uri"] == "repo://" + sum_id + "/summary") listed4 = true;
        check(!listed4, "after a change no claim describes, the repository summary is not offered");
        json drift = unwrap(tools::call_tool("summary", {{"repo_id", sum_id}}), err);
        check(!err && drift.value("summary", "") == "" &&
                  drift.value("summary_status", "") == "stale_repository_knowledge" &&
                  !drift.value("stored_content_hash", "").empty(),
              "and reads report the drift against a stored claim instead of serving text");

        // file_content must expose that its cached summary is derived knowledge of
        // a specific version, with its provenance (SUM-04). MCP-03 splits the two:
        // the cheap default reports the STATE of the claim, and only a mode that
        // asks for summary text pays for the text itself.
        json w3 = unwrap(tools::call_tool("summary", {{"repo_id", sum_id}, {"file_path", "core.cpp"},
                                                      {"write", "core implementation"},
                                                      {"model_version", "test-model-3"}}), err);
        check(!err && w3.value("stored", false), "file summary stored with provenance through the tool");
        json peek = unwrap(tools::call_tool("file_content", {{"repo_id", sum_id}, {"file_path", "core.cpp"}}), err);
        check(!err && peek.value("summary_status", "") == "ok" && !peek.contains("summary"),
              "the default outline reports that a valid summary exists, without its text");
        json fc = unwrap(tools::call_tool("file_content",
            {{"repo_id", sum_id}, {"file_path", "core.cpp"}, {"mode", "summary"}}), err);
        check(!err && fc.value("summary", "") == "core implementation",
              "mode 'summary' attaches the cached summary");
        check(fc.value("summary_state", "") == "ok" &&
                  fc.value("summary_verification_state", "") == "unverified" &&
                  fc.value("summary_model_version", "") == "test-model-3",
              "file_content reports the summary's state and provenance");

        // A file summary reads with an explicit state, and a changed file makes it
        // stale in a way distinguishable from 'never summarized'.
        json fr1 = unwrap(tools::call_tool("summary", {{"repo_id", sum_id}, {"file_path", "core.cpp"}}), err);
        check(!err && fr1.value("summary_status", "") == "ok" && fr1.contains("content_hash"),
              "the file summary read names the content hash it served against");
        json ed = unwrap(tools::call_tool("edit", {{"repo_id", sum_id}, {"file_path", "core.cpp"},
                                                   {"start_line", 1}, {"end_line", 1},
                                                   {"new_content", "int core_symbol() { return 5; }"}}), err);
        check(!err, "the file content is changed through the edit tool");
        json fr2 = unwrap(tools::call_tool("summary", {{"repo_id", sum_id}, {"file_path", "core.cpp"}}), err);
        check(!err && fr2.value("summary", "") == "" && !fr2.value("valid", true),
              "a file summary of superseded content is not served");
        check(fr2.value("summary_status", "") == "stale_file_content" &&
                  !fr2.value("stored_content_hash", "").empty() &&
                  fr2.value("model_version", "") == "test-model-3" &&
                  !fr2.value("hint", "").empty(),
              "the file read reports a stale claim with its anchor, provenance and recovery hint");
        json fr3 = unwrap(tools::call_tool("summary", {{"repo_id", sum_id},
                                                       {"file_path", "core.cpp"}, {"write", "updated core"}}), err);
        check(!err && fr3.value("stored", false), "the regenerated file summary stores");
        json fr4 = unwrap(tools::call_tool("summary", {{"repo_id", sum_id}, {"file_path", "core.cpp"}}), err);
        check(fr4.value("summary", "") == "updated core" &&
                  fr4.value("summary_status", "") == "ok",
              "the regenerated file summary reads back valid");

        repository::RepoInfo summary_repo = repository::lookup_repository(sum_id);
        knowledge_store::KnowledgeStore summary_store_db;
        check(summary_store_db.open(summary_repo.db_path), "file-summary resource store opens");
        cache_manager::CacheManager summary_cache(summary_store_db);
        summary_cache.invalidate(fs::weakly_canonical(sum_root + "/core.cpp").string(), sum_id);
        json invalidated_resources = resources::list({{"repo_id", sum_id}});
        bool invalidated_listed = false;
        for (const auto& r : invalidated_resources["resources"])
            if (r["uri"] == "repo://" + sum_id + "/summary/core.cpp") invalidated_listed = true;
        check(!invalidated_listed, "an invalidated file summary is not listed as a resource");
        try {
            resources::read({{"uri", "repo://" + sum_id + "/summary/core.cpp"}});
            check(false, "reading an invalidated file summary should raise");
        } catch (const resources::resource_error& e) {
            check(e.code == -32002 && std::string(e.what()).find("invalidated") != std::string::npos,
                  "an invalidated file summary resource explains why it is unavailable");
        }
        json settled = unwrap(tools::call_tool("index", {{"repo_id", sum_id}}), err);
        check(!err && settled.value("status", "") == "indexed",
              "a repository scan settles the invalidated file record");
        json revived_resource = resources::read({{"uri", "repo://" + sum_id + "/summary/core.cpp"}});
        check(revived_resource["contents"][0]["text"].get<std::string>() == "updated core",
              "the matching file summary resource returns after re-indexing");
    }

    // ---- self-healing / index-status contract ----
    {
        bool err;

        std::string heal_root = (tmp / "heal").string();
        fs::create_directories(heal_root);
        write_file(heal_root + "/a.cpp", "int helper() { return 1; }\nint use() { return helper(); }\n");

        json s = unwrap(tools::call_tool("repository_search", {{"path", heal_root}, {"query", "helper"}}), err);
        check(!err, "search on new repo succeeds");
        check(s.value("index_status", "") == "auto_indexed", "new repo auto-indexed on first search");
        check(!s["symbols"].empty(), "auto-indexed search finds symbols");
        std::string heal_id = s.value("repo_id", "");

        // IDX-04: reproduce a file whose mtime is newer than its old index
        // timestamps although its bytes still match the stored hash. A
        // repository-level query must use the content hash as the freshness
        // tie-breaker and return real hits, not the old empty gate envelope.
        auto stable_path = heal_root + "/a.cpp";
        auto stable_time = fs::last_write_time(stable_path);
        auto future_time = fs::file_time_type::clock::now() + std::chrono::seconds(10);
        fs::last_write_time(stable_path, future_time);
        auto db_path = repository::lookup_repository(heal_id).db_path;
        knowledge_store::KnowledgeStore freshness_store;
        check(freshness_store.open(db_path), "IDX-04 tool freshness store opens");
        must_execute(freshness_store,
            "UPDATE files SET last_indexed_at = '2000-01-01 00:00:00', "
            "content_verified_at = '2000-01-01 00:00:00' WHERE repo_id = ? AND path = ?",
            {heal_id, fs::weakly_canonical(stable_path).string()});
        json fresh_search = unwrap(
            tools::call_tool("symbol_search", {{"repo_id", heal_id}, {"name", "helper"}}), err);
        check(!err && !fresh_search["symbols"].empty(),
              "repo-level search returns symbols for mtime-only touch (IDX-04)");
        check(fresh_search.value("index_status", "") == "index_full" &&
                  fresh_search["index_coverage"].value("complete", false),
              "mtime-only touch is reported as full coverage, not an empty stale gate");
        json repeated_search = unwrap(
            tools::call_tool("symbol_search", {{"repo_id", heal_id}, {"name", "helper"}}), err);
        check(!err && !repeated_search["symbols"].empty() &&
                  repeated_search.value("index_status", "") == "index_full",
              "consecutive repo-level query remains full and keeps returning hits");

        // The post-scan failure envelope is rare in a healthy repository, so
        // make it deterministic with a conflicting legacy DB row whose path
        // canonicalizes to the same disk file. The scan sees the real path,
        // while the extra row remains touched and blocks the certified claim.
        std::string alias_path = heal_root + "/./a.cpp";
        must_execute(freshness_store,
            "INSERT INTO files (repo_id, path, content_hash, language, file_type, size_bytes, "
            "line_count, last_indexed_at, content_verified_at, is_binary, is_deleted, stale) "
            "SELECT repo_id, ?, 'deliberately-wrong-hash', language, file_type, size_bytes, "
            "line_count, '2000-01-01 00:00:00', '2000-01-01 00:00:00', is_binary, 0, 0 "
            "FROM files WHERE repo_id = ? AND path = ?",
            {alias_path, heal_id, fs::weakly_canonical(stable_path).string()});
        json blocked = unwrap(
            tools::call_tool("symbol_search", {{"repo_id", heal_id}, {"name", "helper"}}), err);
        check(!err && blocked.value("index_status", "") == "index_stale_after_scan",
              "gate reports a distinct status when coverage remains stale after scan");
        check(blocked.contains("hint") && blocked.contains("index_coverage") &&
                  blocked["index_coverage"].value("touched_files", 0) > 0 &&
                  !blocked["index_coverage"]["touched_paths"].empty(),
              "post-scan stale envelope includes hint and touched paths, not a no-hit result");
        must_execute(freshness_store, "DELETE FROM files WHERE repo_id = ? AND path = ?",
                     {heal_id, alias_path});
        auto restored_scan = indexer::index_repository(freshness_store, heal_id);
        check(restored_scan.ok &&
                  indexer::repo_coverage(freshness_store, heal_id, -1).coverage ==
                      indexer::IndexCoverage::full_fresh,
              "removing the injected conflicting row restores a fresh tool-test index");
        fs::last_write_time(stable_path, stable_time);

        // A file changed outside the server is re-parsed inline: fresh + new symbol.
        write_file(heal_root + "/a.cpp", "int helper() { return 1; }\nint use() { return helper(); }\nint brand_new() { return 2; }\n");
        json fc = unwrap(tools::call_tool("file_content", {{"repo_id", heal_id}, {"file_path", "a.cpp"}}), err);
        check(!err, "file_content on externally-changed file succeeds");
        check(fc.value("index_status", "") == "fresh", "externally-changed file self-heals to fresh");
        bool new_sym = false;
        for (const auto& sym : fc["symbols"]) if (sym["name"] == "brand_new") new_sym = true;
        check(new_sym, "self-heal picks up newly added symbol");

        // summary on a non-indexable file must fail loudly, not claim stored.
        // NOTE: the NUL is written as a separate literal on purpose — in C++ a hex
        // escape consumes every following hex digit, so "\x00binary" is ONE escape
        // (\x00b = 0x0B) followed by "inary": 9 bytes, and a 11-byte length request
        // read past the end of it.
        write_file(heal_root + "/data.bin", std::string("\x01\x02\x03" "\0" "binary", 10));
        unwrap(tools::call_tool("summary", {{"repo_id", heal_id}, {"file_path", "data.bin"}, {"write", "x"}}), err);
        check(err, "summary on non-indexable file errors (no false stored)");

        // summary on a source file that was never indexed still stores + reads back.
        write_file(heal_root + "/b.cpp", "int b() { return 3; }\n");
        json w = unwrap(tools::call_tool("summary", {{"repo_id", heal_id}, {"file_path", "b.cpp"}, {"write", "b summary"}}), err);
        check(!err && w.value("stored", false), "summary write self-indexes an unindexed source file");
        json rb = unwrap(tools::call_tool("summary", {{"repo_id", heal_id}, {"file_path", "b.cpp"}}), err);
        check(rb.value("summary", "") == "b summary" && rb.value("valid", false), "self-indexed summary reads back valid");

        // A file deleted outside the server (IDX-02): a repo-level query must
        // reconcile on the fly, and the deleted file's knowledge must not be
        // offered any more.
        write_file(heal_root + "/c.cpp", "int helper_removed() { return 4; }\n");
        json before_del = unwrap(tools::call_tool("repository_search", {{"repo_id", heal_id}, {"query", "c.cpp"}}), err);
        check(!err && !before_del["files"].empty(), "file added outside the server becomes searchable after rescan");
        bool listed_before = false;
        for (const auto& f : before_del["files"])
            if (f["path"].get<std::string>().find("c.cpp") != std::string::npos) listed_before = true;
        check(listed_before, "added file listed by searches");

        fs::remove(heal_root + "/c.cpp");
        json after_del = unwrap(tools::call_tool("repository_search", {{"repo_id", heal_id}, {"query", "c.cpp"}}), err);
        check(!err, "search after external deletion succeeds");
        check(after_del.value("index_status", "") == "reindexed_full", "external deletion triggers a reconciling rescan");
        bool listed_after = false;
        for (const auto& f : after_del["files"])
            if (f["path"].get<std::string>().find("c.cpp") != std::string::npos) listed_after = true;
        check(!listed_after, "deleted file no longer listed by searches");

        json sym_del = unwrap(tools::call_tool("symbol_search", {{"repo_id", heal_id}, {"name", "helper_removed"}}), err);
        check(!err && sym_del["symbols"].empty(), "deleted file's symbol no longer answers symbol searches");
        check(after_del.contains("index_coverage") &&
                  after_del["index_coverage"].value("tombstoned_files", 0) == 1,
              "tool result reports the tombstoned record of the deleted file");
    }

    // ---- pagination (limit/offset) ----
    {
        bool err;
        json r = unwrap(tools::call_tool("repository_search", {{"repo_id", repo.repo_id}, {"query", ""}, {"limit", 2}, {"offset", 0}}), err);
        check(!err, "paginated search succeeds");
        check(r["files"].size() <= 2, "limit caps returned files");
        check(r.value("files_total", 0) >= 3, "files_total reports full match count");
        check(r.value("files_truncated", false), "truncation flagged");
        check(r.value("files_next_offset", -1) == 2, "next_offset provided");

        json p2 = unwrap(tools::call_tool("repository_search", {{"repo_id", repo.repo_id}, {"query", ""}, {"limit", 2}, {"offset", 2}}), err);
        check(!err && p2["files"].size() >= 1, "offset returns the next page");
        // pages must not overlap
        bool overlap = false;
        for (const auto& a : r["files"])
            for (const auto& b : p2["files"])
                if (a["path"] == b["path"]) overlap = true;
        check(!overlap, "pages do not overlap");

        // small result sets stay clean (no pagination noise)
        json small = unwrap(tools::call_tool("symbol_search", {{"repo_id", repo.repo_id}, {"name", "main"}}), err);
        check(!err && !small.contains("symbols_truncated"), "untruncated results carry no pagination fields");
    }

    // ---- qualified call-graph lookup ----
    {
        bool err;
        // A call site "obj.method()" / intra-class "method()" records the bare
        // callee name; querying the qualified symbol must still find the edge.
        write_file(repo_root + "/widget.cpp", R"cpp(
namespace ui {
class Widget {
public:
    void draw();
    void resize();
};
void Widget::draw() { resize(); }
void Widget::resize() { repaint(); }
Widget* make_widget();
void use_indirect() { make_widget()->resize(); }
void overload(int);
void overload(double);
void use_overload() { overload(1); }
void repaint() {}
}
)cpp");
        unwrap(tools::call_tool("index", {{"repo_id", repo.repo_id}, {"file_path", repo_root + "/widget.cpp"}}), err);
        check(!err, "index widget.cpp succeeds");

        json symbol_hit = unwrap(tools::call_tool("symbol_search",
            {{"repo_id", repo.repo_id}, {"name", "ui::Widget::resize"}}), err);
        check(!err && !symbol_hit["symbols"].empty() &&
                  symbol_hit.value("match_mode", "") == "exact_qualified",
              "symbol_search resolves and labels an exact qualified name");

        json q = unwrap(tools::call_tool("dependency_graph", {{"repo_id", repo.repo_id}, {"symbol", "Widget::resize"}, {"direction", "in"}}), err);
        check(!err, "qualified callee callers query succeeds");
        bool found_draw = false;
        for (const auto& c : q["callers"]) if (c.get<std::string>().find("draw") != std::string::npos) found_draw = true;
        check(found_draw, "qualified lookup finds callers of bare-recorded callee (Widget::resize <- draw)");

        json fully = unwrap(tools::call_tool("dependency_graph", {{"repo_id", repo.repo_id}, {"symbol", "ui::Widget::resize"}, {"direction", "in"}}), err);
        bool found_fully = false;
        for (const auto& c : fully["callers"]) if (c.get<std::string>().find("draw") != std::string::npos) found_fully = true;
        check(found_fully, "fully-qualified lookup resolves through bare fallback");

        json overloads = unwrap(tools::call_tool("dependency_graph",
            {{"repo_id", repo.repo_id}, {"symbol", "overload"}, {"direction", "in"}}), err);
        check(!err && overloads.value("ambiguous", false) &&
                  overloads.value("resolution", "") == "ambiguous" &&
                  overloads["candidates"].is_array() && !overloads["candidates"].empty(),
              "ambiguous overload envelope reports candidates and never picks one");

        json indirect = unwrap(tools::call_tool("dependency_graph",
            {{"repo_id", repo.repo_id}, {"symbol", "Widget::resize"}, {"direction", "in"}}), err);
        bool indirect_reason = false;
        for (const auto& reason : indirect["unresolved_reasons"])
            if (reason.value("reason", "") == "indirect_receiver" && reason.value("count", 0) > 0)
                indirect_reason = true;
        check(!err && indirect_reason, "unresolved indirect call reason is aggregated in the MCP envelope");

        // PAR-02: a query spelled like the call site resolves exactly against
        // the recorded spelling and names the receiver, so objectA's and
        // objectB's same-named method stay two distinguishable answers.
        write_file(repo_root + "/receivers.cpp", R"cpp(
struct Runner { void execute(); };
void drive_a(Runner objectA) { objectA.execute(); }
void drive_b(Runner objectB) { objectB.execute(); }
)cpp");
        unwrap(tools::call_tool("index", {{"repo_id", repo.repo_id}, {"file_path", repo_root + "/receivers.cpp"}}), err);
        json exact_site = unwrap(tools::call_tool("dependency_graph",
            {{"repo_id", repo.repo_id}, {"symbol", "objectA.execute"}, {"direction", "in"},
             {"include_edges", true}}), err);
        check(!err, "call-site spelling query succeeds");
        bool only_a = !exact_site["callers"].empty();
        for (const auto& c : exact_site["callers"]) {
            if (c.get<std::string>().find("objectB") != std::string::npos) only_a = false;
            if (c.get<std::string>().find("via objectA") != std::string::npos) only_a = only_a && true;
        }
        check(only_a, "PAR-02: exact call-site query returns only objectA's edge, annotated via objectA");
        check(exact_site["edges"].is_array() && !exact_site["edges"].empty() &&
                  exact_site["edges"][0].value("via", "") == "objectA",
              "structured exact-site edge retains its via receiver");
        json bare_site = unwrap(tools::call_tool("dependency_graph",
            {{"repo_id", repo.repo_id}, {"symbol", "execute"}, {"direction", "in"}}), err);
        bool both_visible = false, both_receivers = false;
        bool saw_a = false, saw_b = false;
        for (const auto& c : bare_site["callers"]) {
            std::string s = c.get<std::string>();
            if (s.find("drive_a") != std::string::npos) saw_a = true;
            if (s.find("drive_b") != std::string::npos) saw_b = true;
            if (s.find("via objectA") != std::string::npos || s.find("via objectB") != std::string::npos) both_receivers = true;
        }
        both_visible = saw_a && saw_b;
        check(both_visible, "PAR-02: bare query still shows both same-tail callers (no edge lost)");
        check(both_receivers, "PAR-02: bare query annotates each call site with its recorded receiver");
        json edge_page = unwrap(tools::call_tool("dependency_graph",
            {{"repo_id", repo.repo_id}, {"symbol", "execute"}, {"direction", "in"},
             {"include_edges", true}, {"limit", 1}, {"offset", 1}}), err);
        check(!err && edge_page["edges"].size() == 1 && edge_page.value("edges_total", 0) >= 2 &&
                  edge_page.value("edges_returned", 0) == 1,
              "include_edges respects limit/offset pagination");
        json annotated_search = unwrap(tools::call_tool("symbol_search",
            {{"repo_id", repo.repo_id}, {"name", "Runner::execute"}}), err);
        check(!err && annotated_search["caller_edges"].is_array() &&
                  !annotated_search["caller_edges"].empty() &&
                  annotated_search["caller_edges"][0].contains("resolution") &&
                  annotated_search["caller_edges"][0].contains("match_mode"),
              "symbol_search annotates callers with resolution and tier");
    }

    // ---- symbol_summary (SUM-01) ----
    {
        bool err;
        write_file(repo_root + "/symsum.cpp", R"cpp(
struct Left { int handle() { return 1; } };
struct Right { int handle() { return 2; } };
int standalone() { return 3; }
)cpp");
        unwrap(tools::call_tool("index", {{"repo_id", repo.repo_id}, {"file_path", repo_root + "/symsum.cpp"}}), err);
        check(!err, "index symsum.cpp succeeds");

        // (a) The inventory answers 'what knowledge do I already have about this
        //     file's symbols?' without reading any body.
        json inv0 = unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}, {"file_path", "symsum.cpp"}}), err);
        check(!err && inv0.contains("symbols"), "per-file symbol inventory succeeds");
        bool saw_standalone_none = false;
        for (const auto& s : inv0["symbols"])
            if (s.value("name", "") == "standalone" && s.value("state", "") == "none") saw_standalone_none = true;
        check(saw_standalone_none, "inventory reports an unsummarized symbol as 'none'");

        json function_inventory = unwrap(tools::call_tool("symbol_summary",
            {{"repo_id", repo.repo_id}, {"file_path", "symsum.cpp"}, {"symbol_type", "function"}}), err);
        bool only_functions = !function_inventory["symbols"].empty();
        bool found_standalone = false;
        for (const auto& symbol : function_inventory["symbols"]) {
            if (symbol.value("symbol_type", "") != "function") only_functions = false;
            if (symbol.value("name", "") == "standalone") found_standalone = true;
        }
        check(!err && only_functions && found_standalone,
              "symbol_type filters per-file symbol_summary inventories");

        json page_on_read = unwrap(tools::call_tool("symbol_summary",
            {{"repo_id", repo.repo_id}, {"file_path", "symsum.cpp"}, {"symbol", "standalone"}, {"limit", 1}}), err);
        check(err && page_on_read.is_string() &&
                  page_on_read.get<std::string>().find("list/inventory modes only") != std::string::npos,
              "symbol_summary pagination is rejected in single-symbol read mode");

        // (b) An ambiguous name is answered with candidates, never by picking one.
        json amb = unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}, {"file_path", "symsum.cpp"}, {"symbol", "handle"}}), err);
        check(!err && amb.value("status", "") == summary_store::symbol_status::kAmbiguous,
              "ambiguous symbol reads as ambiguous, not as a silent pick");
        check(amb["candidates"].size() == 2, "ambiguous read lists both candidate symbols");
        check(amb.contains("hint"), "ambiguous read carries the disambiguation hint");

        // A write against the same ambiguous name fails honestly, with candidates.
        json ambw = unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}, {"file_path", "symsum.cpp"}, {"symbol", "handle"}, {"write", "ambiguous"}}), err);
        check(err && ambw.value("stored", true) == false, "ambiguous write is refused, not silently attached");
        check(ambw.contains("candidates") && ambw["candidates"].size() == 2,
              "refused write carries the candidates to choose from");

        // (c) A qualified symbol round-trips: write, then read the summary back
        //     with its provenance and its body hash.
        json wq = unwrap(tools::call_tool("symbol_summary",
            {{"repo_id", repo.repo_id}, {"file_path", "symsum.cpp"}, {"symbol", "Left::handle"},
             {"write", "left handler"}, {"model_version", "test-model"}, {"prompt_version", "v1"}}), err);
        check(!err && wq.value("stored", false), "qualified symbol summary write succeeds");
        check(wq.value("symbol", "") == "Left::handle", "write echoes the qualified symbol");
        check(wq.contains("body_hash") && !wq["body_hash"].get<std::string>().empty(),
              "write reports the symbol body hash it was stored against");
        check(wq.value("model_version", "") == "test-model" && wq.value("prompt_version", "") == "v1",
              "provenance echoed on write");

        json gq = unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}, {"file_path", "symsum.cpp"}, {"symbol", "Left::handle"}}), err);
        check(!err && gq.value("summary", "") == "left handler" && gq.value("valid", false),
              "qualified summary read back");
        check(gq.value("status", "") == summary_store::symbol_status::kOk, "read reports status ok");
        check(gq.value("model_version", "") == "test-model", "read carries the stored provenance");

        // (d) A missing summary is a stated state, not an empty answer (IDX-04
        //     lesson applied to knowledge).
        json wn = unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}, {"file_path", "symsum.cpp"}, {"symbol", "standalone"}}), err);
        check(!err && wn.value("status", "") == summary_store::symbol_status::kNone &&
                  !wn.contains("summary"),
              "an unsummarized symbol reads as no_summary with a recovery hint");
        check(wn.contains("hint"), "missing summary carries the write hint");

        // An unknown symbol name is distinguished from a missing summary.
        json nf = unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}, {"file_path", "symsum.cpp"}, {"symbol", "no_such_symbol"}}), err);
        check(!err && nf.value("status", "") == summary_store::symbol_status::kNotFound,
              "an unindexed symbol name reads as symbol_not_indexed, never as no_summary");

        // (e) After a write, the inventory marks that symbol 'valid' — so the
        //     agent can pick a symbol it already has knowledge about.
        check(unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}, {"file_path", "symsum.cpp"}, {"symbol", "standalone"}, {"write", "returns three"}}), err).value("stored", false),
              "standalone summary stored");
        json inv1 = unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}, {"file_path", "symsum.cpp"}}), err);
        int valid_count = 0, none_count = 0;
        for (const auto& s : inv1["symbols"]) {
            if (s.value("state", "") == "valid") ++valid_count;
            if (s.value("state", "") == "none") ++none_count;
        }
        check(valid_count >= 2 && none_count >= 1, "inventory marks summarized symbols 'valid'");

        // (f) An edit confined to one symbol makes only that symbol's summary
        //     stale, and the stale answer carries the live line range needed to
        //     refresh it (it never reads like 'nothing was ever stored').
        write_file(repo_root + "/symsum.cpp", R"cpp(
struct Left { int handle() { return 1; } };
struct Right { int handle() { return 2; } };
int standalone() { return 300; }
int standalone_extra() { return 4; }
)cpp");
        json stale = unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}, {"file_path", "symsum.cpp"}, {"symbol", "standalone"}}), err);
        check(!err && stale.value("status", "") == summary_store::symbol_status::kStaleBody,
              "self-healed re-index reports the edited symbol's summary as stale");
        check(stale.contains("start_line") && stale.contains("end_line"),
              "the stale answer carries the symbol's live line range for recovery");
        json other = unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}, {"file_path", "symsum.cpp"}, {"symbol", "Left::handle"}}), err);
        check(!err && other.value("status", "") == summary_store::symbol_status::kOk,
              "the summary of an untouched symbol survives its sibling's edit");

        json fixed = unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}, {"file_path", "symsum.cpp"}, {"symbol", "standalone"}, {"write", "returns three hundred"}}), err);
        check(!err && fixed.value("stored", false), "the stale summary is replaced by a fresh write");
        check(unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}, {"file_path", "symsum.cpp"}, {"symbol", "standalone"}}), err).value("status", "") == summary_store::symbol_status::kOk,
              "the refreshed summary reads as valid");

        // (g) Repository-wide listing goes through the coverage gate (IDX-01) and
        //     is honest about it; a full scan certifies it.
        json partial_list = unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}}), err);
        check(!err, "repo-wide symbol summary listing answers");
        check(partial_list.contains("index_coverage") || partial_list.contains("symbol_summaries"),
              "repo-wide listing reports either its coverage state or its results");
        unwrap(tools::call_tool("index", {{"repo_id", repo.repo_id}}), err);
        json list = unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}}), err);
        check(!err && list.contains("symbol_summaries"), "repo-wide listing succeeds after a certified scan");
        bool listed = false;
        for (const auto& s : list["symbol_summaries"])
            if (s.value("symbol", "") == "standalone" && s.value("state", "") == "valid") listed = true;
        check(listed, "repo-wide listing carries the stored summary with its state");
        json page = unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}, {"limit", 1}}), err);
        check(page["symbol_summaries"].size() <= 1 && page.value("symbol_summaries_truncated", false),
              "repo-wide listing honors limit and flags truncation");

        // (h) A write without a file+symbol target is refused rather than guessed.
        unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}, {"write", "orphan"}}), err);
        check(err, "repo-wide write is rejected (write requires file_path and symbol)");
        unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}, {"file_path", "symsum.cpp"}, {"write", "orphan"}}), err);
        check(err, "per-file write is rejected (write requires a symbol)");

        // (i) Boundary enforcement applies to this tool like the others.
        unwrap(tools::call_tool("symbol_summary", {{"repo_id", repo.repo_id}, {"file_path", "/etc/passwd"}, {"symbol", "standalone"}}), err);
        check(err, "symbol_summary refuses a path outside the repository");
    }

    // ---- symbol_source (MCP-03 'source di un simbolo' + MCP-04 stable identity) ----
    {
        bool err;
        // Fixture reuse: symsum.cpp holds Left::handle, Right::handle (the same bare
        // name in two scopes -> ambiguity) and standalone() (unambiguous).
        const std::string ss = "symsum.cpp";
        knowledge_store::KnowledgeStore store_for_symbols;
        check(store_for_symbols.open(repository::lookup_repository(repo.repo_id).db_path),
              "symbol_source test store opens");

        // (a) Qualified identity resolves to exactly that symbol's body, with the
        //     hash that binds it to the indexed bytes.
        json src = unwrap(tools::call_tool("symbol_source",
            {{"repo_id", repo.repo_id}, {"file_path", ss}, {"symbol", "Left::handle"}}), err);
        check(!err && src.value("found", false) && src.value("status", "") == "ok" &&
                  src.value("match_type", "") == "exact_qualified",
              "symbol_source resolves a qualified name exactly");
        check(src.value("symbol", "") == "Left::handle" && src.value("name", "") == "handle" &&
                  src.value("symbol_type", "") == "function" && src.value("scope", "") == "Left" &&
                  src.value("start_line", 0) == src.value("end_line", -1),
              "the envelope carries the composite identity (file + qualified name + type) and the region");
        check(src.value("content", "").find("return 1") != std::string::npos,
              "mode 'source' (default) returns that symbol's body only");
        check(src.value("content", "").find("Right") == std::string::npos &&
                  src.value("content", "").find("standalone") == std::string::npos,
              "the returned text is the symbol's region, not the file");
        check(!src.value("body_hash", "").empty() && src.value("body_hash_verified", false),
              "the body hash of the indexed snapshot is reported as a verified claim");
        check(src.value("symbol_mode", "") == "source" && src.value("mode_decided_by", "") == "default",
              "symbol_source defaults to the body level");

        // (b) An ambiguous bare name is refused with both candidates, never guessed
        //     (the same rule symbol_summary applies to a summary write).
        json amb = unwrap(tools::call_tool("symbol_source",
            {{"repo_id", repo.repo_id}, {"file_path", ss}, {"symbol", "handle"}}), err);
        check(!err && !amb.value("found", true) &&
                  amb.value("status", "") == summary_store::symbol_status::kAmbiguous,
              "an ambiguous bare name is an explicit state, not an empty answer");
        check(amb.value("candidates", json::array()).size() == 2,
              "the ambiguity answer lists every candidate instead of picking one");
        bool candidates_qualified = true;
        for (const auto& c : amb["candidates"])
            if (c.value("symbol", "").find("::") == std::string::npos) candidates_qualified = false;
        check(candidates_qualified, "candidates are spelled with the qualified identity a later call can use");

        // symbol_type narrows an otherwise ambiguous match to one symbol.
        json typed_handle = unwrap(tools::call_tool("symbol_source",
            {{"repo_id", repo.repo_id}, {"file_path", ss}, {"symbol", "handle"},
             {"symbol_type", "function"}}), err);
        check(!typed_handle.value("found", false) &&
                  typed_handle.value("status", "") == summary_store::symbol_status::kAmbiguous,
              "symbol_type filters candidates but cannot invent a unique match when two remain");

        // (c) mode 'metadata' answers identity without paying for the body.
        json meta = unwrap(tools::call_tool("symbol_source",
            {{"repo_id", repo.repo_id}, {"file_path", ss}, {"symbol", "standalone"},
             {"mode", "metadata"}}), err);
        check(!err && meta.value("found", false) && !meta.contains("content") &&
                  meta.contains("start_line") && meta.contains("body_hash"),
              "mode 'metadata' returns the identity and region, no source text");
        check(meta.value("hint", "").find("symbol_summary") != std::string::npos,
              "the identity-only answer points at the cheaper knowledge path first");

        // (d) A name with no symbol behind it is a state plus what IS available.
        json missing = unwrap(tools::call_tool("symbol_source",
            {{"repo_id", repo.repo_id}, {"file_path", ss}, {"symbol", "not_there"}}), err);
        check(!err && !missing.value("found", true) &&
                  missing.value("status", "") == summary_store::symbol_status::kNotFound,
              "'no such symbol in this indexed file' is its own state");
        check(missing.contains("available_symbols") && !missing["available_symbols"].empty(),
              "a not-found answer offers the qualified names it does know about");

        // A file whose extension no parser owns is a THIRD state: re-indexing it
        // cannot help, and reading its text still works (through file_content).
        write_file(repo_root + "/notes.unknownext", "int not_a_program() { return 0; }\n");
        json unindexable = unwrap(tools::call_tool("symbol_source",
            {{"repo_id", repo.repo_id}, {"file_path", "notes.unknownext"}, {"symbol", "not_a_program"}}), err);
        check(!err && !unindexable.value("found", true) &&
                  unindexable.value("status", "") == summary_store::symbol_status::kNotIndexable,
              "a file outside the indexed set answers file_not_indexable, not symbol_not_indexed");

        // A file with no live index record is a DIFFERENT state, with a different
        // fix. Checked BEFORE any call that could self-heal this file: symbol_source
        // re-parses a never-indexed file inline (DEP-03), so asking for the symbol
        // first would answer from the snapshot it just created and make 'file_not_
        // indexed' unobservable. The right fixture is a query whose name cannot
        // match anything: it forces the empty-match branch, which then has to say
        // WHY (no record) instead of guessing.
        // file_not_indexed must be observable at all, and only one shape makes it
        // so: a never-indexed source file is re-parsed inline by this very tool
        // (DEP-03 self-heal), so its empty answer arrives as 'ok' from the snapshot
        // just built. A record a scan tombstoned (IDX-02, the file was gone at the
        // last scan) is different: every symbol query filters it, and nothing here
        // resurrects it behind the caller's back. That is the state whose fix is an
        // explicit re-index — which is then demonstrated in the same block.
        // file_not_indexed is observable only in the one shape no self-heal can
        // repair behind the caller's back: a record a repository scan reconciled as
        // deleted (IDX-02 tombstone). A source file that was simply never indexed
        // cannot be tested this way — symbol_source re-parses it inline (DEP-03) and
        // answers from the snapshot it just built. A tombstone is different: every
        // symbol query filters it, its symbols were dropped with it, and only an
        // explicit re-index (or a scan seeing the file again) revives it.
        write_file(repo_root + "/unindexed.cpp", "int never_indexed() { return 0; }\n");
        unwrap(tools::call_tool("index", {{"repo_id", repo.repo_id}, {"file_path", repo_root + "/unindexed.cpp"}}), err);
        check(!err, "the file is indexed first so its record exists to lose");
        fs::remove(repo_root + "/unindexed.cpp");
        json scan = unwrap(tools::call_tool("index", {{"repo_id", repo.repo_id}}), err);
        check(!err && scan.value("files_reconciled_deleted", 0) >= 1, "a scan reconciles the deleted file (IDX-02)");
        json nofile = unwrap(tools::call_tool("symbol_source",
            {{"repo_id", repo.repo_id}, {"file_path", "unindexed.cpp"}, {"symbol", "never_indexed"}}), err);
        check(!err && !nofile.value("found", true) &&
                  nofile.value("status", "") == summary_store::symbol_status::kNoFile,
              "'this file is not in the index' stays distinguishable from 'no such symbol'");
        check(nofile.value("hint", "").find("index") != std::string::npos,
              "the state names its own fix (re-index this file)");
        write_file(repo_root + "/unindexed.cpp", "int never_indexed() { return 0; }\n");
        unwrap(tools::call_tool("index", {{"repo_id", repo.repo_id}, {"file_path", repo_root + "/unindexed.cpp"}}), err);
        json after_fix = unwrap(tools::call_tool("symbol_source",
            {{"repo_id", repo.repo_id}, {"file_path", "unindexed.cpp"}, {"symbol", "never_indexed"}}), err);
        check(!err && after_fix.value("found", false) &&
                  after_fix.value("content", "").find("return 0") != std::string::npos,
              "after the re-index the same identity resolves, proving the hint named the real fix");

        // (e) Self-heal: an externally changed file is re-parsed here (through the one
        //     update entry point), so a symbol read never answers line ranges that no
        //     longer match the bytes on disk; and it reports what that invalidated.
        write_file(repo_root + "/src_heal.h",
                   "#pragma once\nint heal_me() { return 1; }\n");
        unwrap(tools::call_tool("index", {{"repo_id", repo.repo_id}, {"file_path", repo_root + "/src_heal.h"}}), err);
        json first = unwrap(tools::call_tool("symbol_source",
            {{"repo_id", repo.repo_id}, {"file_path", "src_heal.h"}, {"symbol", "heal_me"}}), err);
        check(!err && first.value("found", false) &&
                  first.value("content", "").find("return 1") != std::string::npos,
              "a freshly indexed symbol's body reads correctly");
        write_file(repo_root + "/src_heal.h",
                   "#pragma once\nint heal_me() { return 99; }\nint added_outside() { return 2; }\n");
        json healed = unwrap(tools::call_tool("symbol_source",
            {{"repo_id", repo.repo_id}, {"file_path", "src_heal.h"}, {"symbol", "heal_me"}}), err);
        check(!err && healed.value("found", false) &&
                  healed.value("content", "").find("return 99") != std::string::npos,
              "a symbol of an externally changed file is read from the re-indexed snapshot (self-heal)");
        check(healed.contains("index_status"), "the self-heal state is reported");

        // (f) MCP-04's cross-tool contract: the identity file_content's outline shows
        //     is the exact `symbol` argument symbol_source and symbol_summary accept.
        json outline = unwrap(tools::call_tool("file_content",
            {{"repo_id", repo.repo_id}, {"file_path", ss}}), err);
        bool matched_identity = false;
        for (const auto& s : outline.value("symbols", json::array())) {
            if (s.value("symbol", "") == "Left::handle") {
                matched_identity = true;
                json via_outline = unwrap(tools::call_tool("symbol_source",
                    {{"repo_id", repo.repo_id}, {"file_path", ss}, {"symbol", s["symbol"]}}), err);
                check(!err && via_outline.value("found", false) &&
                          via_outline.value("match_type", "") == "exact_qualified",
                      "the qualified name file_content publishes resolves in symbol_source");
                // The same string must select the SAME symbol in the other
                // per-symbol tool. This file's summary for that identity was written
                // against an earlier snapshot and later invalidated, so the honest
                // answer is a stale state — what matters here is that it resolved the
                // identity (echoing it with its live line range) instead of guessing
                // across scopes or answering 'no such symbol'.
                json sum = unwrap(tools::call_tool("symbol_summary",
                    {{"repo_id", repo.repo_id}, {"file_path", ss}, {"symbol", s["symbol"]}}), err);
                check(!err && sum.value("symbol", "") == s["symbol"].get<std::string>() &&
                          sum.value("valid", false) && sum.value("status", "") == "ok" &&
                          sum.value("start_line", 0) == src.value("start_line", -1),
                      "the same identity is valid for symbol_summary, resolving the same symbol at the same region");
            }
        }
        check(matched_identity, "file_content's outline exposes the qualified identity of a scoped symbol");

        // A stored symbol summary survives and stays addressable by that identity.
        json wrote = unwrap(tools::call_tool("symbol_summary",
            {{"repo_id", repo.repo_id}, {"file_path", ss}, {"symbol", "standalone"},
             {"write", "a standalone helper"}}), err);
        check(!err && wrote.value("stored", false), "symbol summary stored for the identity");
        json again = unwrap(tools::call_tool("symbol_source",
            {{"repo_id", repo.repo_id}, {"file_path", ss}, {"symbol", "standalone"}}), err);
        check(!err && again.value("found", false) &&
                  again.value("body_hash", "") == wrote.value("body_hash", ""),
              "symbol_source and symbol_summary agree on the same body hash for the same identity");

        // MCP-03 (step 4): symbol_source body truncation cap
        setenv("AI_TOOLS_FILE_CONTENT_MAX_BYTES", "20", 1);
        json capped_sym = unwrap(tools::call_tool("symbol_source",
            {{"repo_id", repo.repo_id}, {"file_path", ss}, {"symbol", "standalone"}}), err);
        unsetenv("AI_TOOLS_FILE_CONTENT_MAX_BYTES");
        check(!err && capped_sym.value("content_truncated", false),
              "oversized symbol_source body is flagged content_truncated");
        check(capped_sym.value("content_bytes_returned", 0) == 20 &&
                  capped_sym.value("content_bytes_total", 0) > 20 &&
                  capped_sym.value("content", "").size() == 20,
              "symbol_source body is capped at configured bound, reporting total bytes");
        check(capped_sym.value("hint", "").find("capped at 20") != std::string::npos &&
                  capped_sym.value("hint", "").find("AI_TOOLS_FILE_CONTENT_MAX_BYTES") != std::string::npos,
              "capped symbol_source hint points to file_content recovery and env override");

        // (g) Boundary + argument contract, like every other tool.
        unwrap(tools::call_tool("symbol_source",
            {{"repo_id", repo.repo_id}, {"file_path", "/etc/passwd"}, {"symbol", "main"}}), err);
        check(err, "symbol_source refuses a path outside the repository");
        json bad = unwrap(tools::call_tool("symbol_source",
            {{"repo_id", repo.repo_id}, {"file_path", ss}, {"symbol", "standalone"},
             {"mode", "everything"}}), err);
        check(err && bad.is_string() && bad.get<std::string>().find("metadata") != std::string::npos,
              "an invalid symbol_source mode is rejected naming its levels");
        unwrap(tools::call_tool("symbol_source", {{"file_path", ss}, {"symbol", "standalone"}}), err);
        check(err, "symbol_source requires repo_id");
    }
    // ---- execute (SEC-01 / SEC-02: SEC-18, SEC-08, SEC-07) ----
    {
        bool err;
        json r = unwrap(tools::call_tool("execute", {{"repo_id", repo.repo_id}, {"command", "echo hello && echo oops >&2"}}), err);
        check(!err, "execute succeeds");
        // SEC-02: the wait status is classified, not guessed. exit_code is
        // present only for a normal exit, next to its termination kind.
        check(r.value("termination", "") == "exited", "normal exit classified as exited");
        check(r.value("exit_code", -1) == 0, "exit code captured");
        check(r["stdout"].get<std::string>().find("hello") != std::string::npos, "stdout captured");
        check(r["stderr"].get<std::string>().find("oops") != std::string::npos, "stderr captured");
        check(r.contains("duration_ms"), "duration reported");
        check(r.contains("limits"), "the limits in force are echoed in the envelope");
        check(r.value("isolation", "").find("privileges of the AI-Tools process") != std::string::npos,
              "SEC-01: the envelope says the run is bounded, not isolated");

        json failing = unwrap(tools::call_tool("execute", {{"repo_id", repo.repo_id}, {"command", "exit 7"}}), err);
        check(!err && failing.value("exit_code", 0) == 7 && failing.value("termination", "") == "exited",
              "nonzero exit code reported as the command's result (not swallowed)");

        // execute requires repo_id (repository boundary)
        unwrap(tools::call_tool("execute", {{"command", "echo nope"}}), err);
        check(err, "execute without repo_id rejected");

        // ---- SEC-18 (T-11): termination by signal ----
        // WEXITSTATUS on a signaled status used to fabricate an exit code; now
        // the signal is reported and exit_code is explicitly absent.
        json sig = unwrap(tools::call_tool("execute", {{"repo_id", repo.repo_id},
                                                       {"command", "kill -TERM $$"}}), err);
        check(!err, "a signal-terminated command is still a valid result");
        check(sig.value("termination", "") == "signaled", "termination classified as signaled");
        check(sig.value("signal_name", "") == "SIGTERM", "the terminating signal is named");
        check(sig.value("signal", -1) == 15, "signal number reported (SIGTERM = 15)");
        check(sig["exit_code"].is_null(),
              "SEC-02: no exit code is invented for a signaled run");
        // ---- SEC-08: wall-clock timeout, process group killed ----
        setenv("AI_TOOLS_EXECUTE_TIMEOUT_MS", "300", 1);
        auto t0 = std::chrono::steady_clock::now();
        json to = unwrap(tools::call_tool("execute", {{"repo_id", repo.repo_id}, {"command", "sleep 5"}}), err);
        auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        unsetenv("AI_TOOLS_EXECUTE_TIMEOUT_MS");
        check(!err, "a timed-out command answers, it does not hang the tool");
        check(to.value("termination", "") == "timed_out", "termination classified as timed_out");
        check(to.value("signal_name", "") == "SIGKILL", "the watchdog kills with SIGKILL");
        check(to.contains("hint"), "the timeout carries an operational hint");
        check(!to.contains("exit_code") || to["exit_code"].is_null(), "no exit code for a timed-out run");
        check(waited < 4000, "the call returned promptly at the bound (no runaway wait)");
        // The whole process group was killed (kill(-pgid)): the sleep is gone.
        // SIGKILL is delivered to the group synchronously, but each member's
        // exit is async — a single `ps` snapshot can catch the grandchild still
        // mid-teardown (the flake this poll exists to remove). Poll with a bound,
        // without spawning `sleep` (which the probe itself would count); if an
        // orphan were really still live after the bound, its count is reported
        // and the assert fails honestly.
        json probe = unwrap(tools::call_tool("execute", {{"repo_id", repo.repo_id},
                                                         {"command", "deadline=$(( $(date +%s) + 3 )); while :; do c=$(ps -eo stat,comm | awk '$1 !~ /^Z/ && $2 == \"sleep\" { count++ } END { print count+0 }'); [ \"$c\" = 0 ] && { echo 0; break; }; [ $(date +%s) -ge $deadline ] && { echo \"$c\"; break; }; done"}}), err);
        check(!err && probe["stdout"].get<std::string>() == "0\n",
              "SEC-08: no orphaned process survives the timeout (group reaped)");

        // The caller may bound a single call, and stdin is never interactive.
        json quick = unwrap(tools::call_tool("execute", {{"repo_id", repo.repo_id},
                                                         {"command", "sleep 3"}, {"timeout_ms", 300}}), err);
        check(!err && quick.value("termination", "") == "timed_out" &&
                  quick["limits"]["timeout_ms"].get<long long>() == 300,
              "per-call timeout_ms is clamped and enforced");
        json noStdin = unwrap(tools::call_tool("execute", {{"repo_id", repo.repo_id},
                                                           {"command", "cat; echo cat-returned"}}), err);
        check(!err && noStdin["stdout"].get<std::string>() == "cat-returned\n",
              "stdin is /dev/null: a cat-reading command gets EOF and cannot block the tool");

        // The request is clamped: the agent cannot shrink a run to nothing...
        json clamped = unwrap(tools::call_tool("execute", {{"repo_id", repo.repo_id},
                                                           {"command", "echo ok"}, {"timeout_ms", 1}}), err);
        check(!err && clamped["limits"]["timeout_ms"].get<long long>() == 100,
              "timeout_ms clamped to the floor (100 ms)");

        // ---- SEC-07: output cap with honest truncation ----
        setenv("AI_TOOLS_EXECUTE_MAX_OUTPUT_BYTES", "512", 1);
        json big = unwrap(tools::call_tool("execute", {{"repo_id", repo.repo_id},
                                                       {"command", "seq 20000; seq 20000 >&2"}}), err);
        unsetenv("AI_TOOLS_EXECUTE_MAX_OUTPUT_BYTES");
        check(!err, "a huge producer does not break the tool");
        check(big.value("stdout_truncated", false) && big.value("stderr_truncated", false),
              "SEC-07: oversized stdout and stderr are flagged truncated");
        check(big["stdout"].get<std::string>().size() == 512,
              "stdout delivered up to exactly the configured cap (512 bytes)");
        check(big.value("stdout_bytes_total", 0) > 512 && big.value("stderr_bytes_total", 0) > 512,
              "SEC-07: the full sizes are reported even when the text is clamped");

        // ---- SEC-01 kill switch: the operator can turn execution off ----
        setenv("AI_TOOLS_ALLOW_EXECUTE", "0", 1);
        unwrap(tools::call_tool("execute", {{"repo_id", repo.repo_id}, {"command", "echo nope"}}), err);
        check(err, "execute disabled by AI_TOOLS_ALLOW_EXECUTE reports an explicit refusal");
        unsetenv("AI_TOOLS_ALLOW_EXECUTE");
        json back = unwrap(tools::call_tool("execute", {{"repo_id", repo.repo_id}, {"command", "echo back"}}), err);
        check(!err && back["stdout"].get<std::string>().find("back") != std::string::npos,
              "unsetting the kill switch re-enables the tool");

        // ---- SEC-02: a spawn failure is reported as such (via the test seam) ----
        // No dependency on machine state: the same deterministic-fault role
        // set_sql_fault() serves for DB-01, here pointing the shell at a
        // binary that cannot exist.
        process_runner::set_shell_path_for_tests((tmp / "no-such-shell").string());
        json dead = unwrap(tools::call_tool("execute", {{"repo_id", repo.repo_id}, {"command", "echo never"}}), err);
        process_runner::set_shell_path_for_tests("");
        check(!err, "a spawn failure is still an answer, not a hang or a crash");
        check(dead.value("termination", "") == "spawn_failed", "termination classified as spawn_failed");
        check(dead.value("errno", 0) == ENOENT, "spawn_failed carries the exec errno");
        check(dead.contains("errno_message"), "spawn_failed carries a human-readable cause");
        check(dead.contains("hint"), "the spawn failure carries an operational hint");
        check(dead["exit_code"].is_null() && !dead.contains("signal"),
              "SEC-02: no fabricated exit code or signal for a process that never started");
        check(dead.value("stdout", std::string("x")).empty() &&
                  dead.value("stdout_bytes_total", -1) == 0,
              "the capture stays empty and honest when nothing ran");
    }

    // ---- unknown tool ----
    {
        bool err;
        unwrap(tools::call_tool("does_not_exist", json::object()), err);
        check(err, "unknown tool returns error");
    }

    // ---- MCP Resources interface ----
    std::cout << "\n[resources]\n";
    {
        // A stored repository summary makes it listable/readable.
        bool err;
        unwrap(tools::call_tool("summary", {{"repo_id", repo.repo_id}, {"write", "sample C++ greeter repo"}}), err);
        check(!err, "repository summary written");

        // resources/list for a single repository
        json rl = resources::list({{"repo_id", repo.repo_id}});
        check(rl["resources"].is_array() && !rl["resources"].empty(), "resources/list returns resources");
        bool has_index = false, has_summary = false, has_main = false, all_repo_scheme = true, shape_ok = true;
        std::string main_uri;
        for (const auto& r : rl["resources"]) {
            std::string uri = r["uri"].get<std::string>();
            if (uri == "repo://" + repo.repo_id + "/index") has_index = true;
            if (uri == "repo://" + repo.repo_id + "/summary") has_summary = true;
            if (uri == "repo://" + repo.repo_id + "/file/main.cpp") { has_main = true; main_uri = uri; }
            if (uri.rfind("repo://", 0) != 0) all_repo_scheme = false;
            if (!r.contains("name") || !r.contains("mimeType") || !r.contains("annotations")) shape_ok = false;
        }
        check(shape_ok, "every resource carries name/mimeType/annotations");
        check(has_index, "resources/list exposes repo://<id>/index");
        check(has_summary, "resources/list exposes repo://<id>/summary");
        check(has_main, "indexed file exposed as repo://<id>/file/<rel>");
        check(all_repo_scheme, "all repo resources use the repo:// scheme");

        // resources/read: file content
        json rr = resources::read({{"uri", "repo://" + repo.repo_id + "/file/main.cpp"}});
        check(rr["contents"].is_array() && rr["contents"].size() == 1, "resources/read returns a contents array");
        check(rr["contents"][0]["text"].get<std::string>().find("greet(\"ai-tools\")") != std::string::npos,
              "file resource text matches current content");
        check(rr["contents"][0]["mimeType"].get<std::string>() == "text/x-c++", "cpp mime type reported");
        check(rr["contents"][0]["uri"] == "repo://" + repo.repo_id + "/file/main.cpp", "contents echo the uri");

        // resources/read: repository summary
        json rs = resources::read({{"uri", "repo://" + repo.repo_id + "/summary"}});
        check(rs["contents"][0]["text"].get<std::string>() == "sample C++ greeter repo", "repo summary readable");
        check(rs["contents"][0]["mimeType"] == "text/markdown", "summary is text/markdown");

        // files with no valid summary must fail loudly
        try {
            resources::read({{"uri", "repo://" + repo.repo_id + "/summary/greeter.h"}});
            check(false, "missing file summary should raise");
        } catch (const resources::resource_error& e) {
            check(e.code == -32002, "missing file summary -> -32002");
        }

        // resources/read: repository index overview
        json ri = resources::read({{"uri", "repo://" + repo.repo_id + "/index"}});
        json overview = json::parse(ri["contents"][0]["text"].get<std::string>());
        check(overview.value("repo_id", "") == repo.repo_id, "repo index overview carries repo_id");
        check(overview.contains("files") && overview["files"].size() >= 3, "repo index overview lists files");
        bool rel_path = false;
        for (const auto& f : overview["files"]) if (f["path"] == "main.cpp") rel_path = true;
        check(rel_path, "repo index overview uses repository-relative paths");
        bool linked = false;
        for (const auto& f : overview["files"]) if (f["uri"] == main_uri) linked = true;
        check(linked, "overview file entries link back to the file resource uri");

        // file:// for a path inside a registered repository maps to the same file
        json rf = resources::read({{"uri", "file://" + repo_root + "/greeter.cpp"}});
        check(rf["contents"][0]["text"].get<std::string>().find("greet") != std::string::npos,
              "file:// inside a repository reads repository content");

        // file:// escaping every registered repository is rejected
        try {
            resources::read({{"uri", "file:///etc/passwd"}});
            check(false, "file:// outside any registered repo should raise");
        } catch (const resources::resource_error& e) {
            check(e.code == -32002, "file:// outside a repository -> -32002");
        }

        // repo-relative path traversal must not escape the repository root
        try {
            resources::read({{"uri", "repo://" + repo.repo_id + "/file/../../etc/passwd"}});
            check(false, "path traversal should raise");
        } catch (const resources::resource_error& e) {
            check(e.code == -32002, "path traversal in a repo uri -> -32002");
        }

        // unknown repository id
        try {
            resources::read({{"uri", "repo://doesnotexist/index"}});
            check(false, "unknown repo_id should raise");
        } catch (const resources::resource_error& e) {
            check(e.code == -32002, "unknown repository -> -32002");
        }

        // missing uri -> -32602 (Invalid params)
        try {
            resources::read(json{{"not_uri", 1}});
            check(false, "missing uri should raise");
        } catch (const resources::resource_error& e) {
            check(e.code == -32602, "missing uri -> -32602");
        }

        // binary files are not exposed as text resources
        std::string blob;
        blob.push_back('\x00');
        blob.push_back('\x01');
        blob.append("binary payload");
        write_file(repo_root + "/blob.dat", blob);
        try {
            resources::read({{"uri", "repo://" + repo.repo_id + "/file/blob.dat"}});
            check(false, "binary file read should raise");
        } catch (const resources::resource_error& e) {
            check(e.code == -32002, "binary file -> -32002 (not a text resource)");
        }

        // file summaries are listable once written
        unwrap(tools::call_tool("summary", {{"repo_id", repo.repo_id}, {"file_path", "greeter.h"},
                                           {"write", "greeter interface"}}), err);
        json rl2 = resources::list({{"repo_id", repo.repo_id}});
        bool has_file_summary = false;
        for (const auto& r : rl2["resources"])
            if (r["uri"] == "repo://" + repo.repo_id + "/summary/greeter.h") has_file_summary = true;
        check(has_file_summary, "file with a stored summary is listable as a resource");
        json rfs = resources::read({{"uri", "repo://" + repo.repo_id + "/summary/greeter.h"}});
        check(rfs["contents"][0]["text"] == "greeter interface", "file summary resource readable");

        // pagination: cursor/limit
        json p1 = resources::list({{"repo_id", repo.repo_id}, {"limit", 2}});
        check(p1["resources"].size() == 2, "limit caps resources/list page");
        check(p1.contains("nextCursor"), "nextCursor returned when truncated");
        json p2 = resources::list({{"repo_id", repo.repo_id}, {"limit", 2}, {"cursor", p1["nextCursor"]}});
        bool no_overlap = true;
        for (const auto& a : p1["resources"])
            for (const auto& b : p2["resources"])
                if (a["uri"] == b["uri"]) no_overlap = false;
        check(no_overlap && !p2["resources"].empty(), "cursor paginates without overlap");
        json last = resources::list({{"repo_id", repo.repo_id}, {"cursor", "0"}, {"limit", 10000}});
        check(!last.contains("nextCursor"), "unpaged list has no nextCursor");

        // cross-repository list (registry overview + every repo)
        json all = resources::list(json::object());
        bool has_registry = false, has_sample = false;
        for (const auto& r : all["resources"]) {
            std::string uri = r["uri"].get<std::string>();
            if (uri == "repo://registry/index") has_registry = true;
            if (uri == "repo://" + repo.repo_id + "/index") has_sample = true;
        }
        check(has_registry && has_sample, "resources/list without repo_id spans all repositories");
        json reg = resources::read({{"uri", "repo://registry/index"}});
        json reg_json = json::parse(reg["contents"][0]["text"].get<std::string>());
        bool sample_registered = false;
        for (const auto& r : reg_json["repositories"]) if (r["repo_id"] == repo.repo_id) sample_registered = true;
        check(sample_registered, "repo://registry/index lists registered repositories");

        // templates
        json tpl = resources::templates_list(json::object());
        check(tpl["resourceTemplates"].is_array() && tpl["resourceTemplates"].size() >= 5,
              "resources/templates/list returns templates");
        bool file_template = false;
        for (const auto& t : tpl["resourceTemplates"])
            if (t["uriTemplate"] == "repo://{repo_id}/file/{path}") file_template = true;
        check(file_template, "file resource template advertised");
    }

    // ---- MCP Prompts interface ----
    std::cout << "\n[prompts]\n";
    {
        // prompts/list: the three ready-made templates with declared arguments
        json pl = prompts::list(json::object());
        check(pl["prompts"].is_array() && pl["prompts"].size() == 3, "prompts/list returns the templates");
        bool has_arch = false, has_impact = false, has_refactor = false, shape_ok = true;
        for (const auto& p : pl["prompts"]) {
            std::string name = p.value("name", "");
            if (name == "explain-architecture") has_arch = true;
            if (name == "impact-analysis") has_impact = true;
            if (name == "refactor-symbol") has_refactor = true;
            if (!p.contains("description") || !p.contains("arguments") || !p["arguments"].is_array())
                shape_ok = false;
            for (const auto& a : p["arguments"])
                if (!a.contains("name") || !a.contains("required")) shape_ok = false;
        }
        check(has_arch && has_impact && has_refactor, "all three prompt templates are listed");
        check(shape_ok, "every prompt entry carries description and typed arguments");

        // prompts/get: explain-architecture renders grounded messages
        json ga = prompts::get({{"name", "explain-architecture"}, {"arguments", {{"repo_id", repo.repo_id}}}});
        check(ga["messages"].is_array() && !ga["messages"].empty(), "prompts/get returns messages");
        check(ga["messages"][0]["role"] == "user", "message carries a role");
        std::string arch_text = ga["messages"][0]["content"][0]["text"].get<std::string>();
        check(arch_text.find(repo.repo_id) != std::string::npos, "rendered prompt embeds the repo_id");
        check(arch_text.find("dependency") != std::string::npos, "architecture prompt references the dependency graph");
        check(ga.contains("description"), "prompts/get echoes the description");

        // prompts/get: impact-analysis requires `target`
        json gi = prompts::get({{"name", "impact-analysis"},
                                {"arguments", {{"target", "greeter.h"}, {"repo_id", repo.repo_id}}}});
        std::string impact_text = gi["messages"][0]["content"][0]["text"].get<std::string>();
        check(impact_text.find("greeter.h") != std::string::npos, "impact prompt embeds the target");
        check(impact_text.find("direction=in") != std::string::npos, "impact prompt guides dependents lookup");

        // prompts/get: refactor-symbol with optional intent
        json gr = prompts::get({{"name", "refactor-symbol"},
                                {"arguments", {{"symbol", "greet"}, {"intent", "add a timeout"},
                                               {"repo_id", repo.repo_id}}}});
        std::string refactor_text = gr["messages"][0]["content"][0]["text"].get<std::string>();
        check(refactor_text.find("greet") != std::string::npos, "refactor prompt embeds the symbol");
        check(refactor_text.find("add a timeout") != std::string::npos, "refactor prompt embeds the intent");

        // missing required argument -> -32602
        try {
            prompts::get({{"name", "impact-analysis"}});
            check(false, "missing required argument should raise");
        } catch (const prompts::prompt_error& e) {
            check(e.code == -32602, "missing required argument -> -32602");
        }

        // unknown argument -> -32602 (a typo must not silently drop it)
        try {
            prompts::get({{"name", "refactor-symbol"},
                          {"arguments", {{"symbol", "greet"}, {"symbole", "greet"}}}});
            check(false, "unknown argument should raise");
        } catch (const prompts::prompt_error& e) {
            check(e.code == -32602, "unknown argument -> -32602");
        }

        // non-string argument value -> -32602
        try {
            prompts::get({{"name", "impact-analysis"}, {"arguments", {{"target", 42}}}});
            check(false, "non-string argument should raise");
        } catch (const prompts::prompt_error& e) {
            check(e.code == -32602, "non-string argument value -> -32602");
        }

        // unknown prompt -> -32002
        try {
            prompts::get({{"name", "does-not-exist"}});
            check(false, "unknown prompt should raise");
        } catch (const prompts::prompt_error& e) {
            check(e.code == -32002, "unknown prompt -> -32002");
        }

        // missing name -> -32602
        try {
            prompts::get(json::object());
            check(false, "missing name should raise");
        } catch (const prompts::prompt_error& e) {
            check(e.code == -32602, "missing name -> -32602");
        }

        // pagination: cursor/limit
        json p1 = prompts::list({{"limit", 2}});
        check(p1["prompts"].size() == 2, "limit caps prompts/list page");
        check(p1.contains("nextCursor"), "nextCursor returned when truncated");
        json p2 = prompts::list({{"limit", 2}, {"cursor", p1["nextCursor"]}});
        bool no_overlap = true;
        for (const auto& a : p1["prompts"])
            for (const auto& b : p2["prompts"])
                if (a["name"] == b["name"]) no_overlap = false;
        check(no_overlap && !p2["prompts"].empty(), "cursor paginates without overlap");
    }

    // ---- MCP workspace roots (roots/list state + roots-aware resolution) ----
    std::cout << "\n[workspace roots]\n";
    {
        bool err;

        // A workspace folder the client opened inside the sample repository
        // matches that repository (folder-in-repo containment).
        workspace_roots::set_from_roots_array(json::array({
            {{"uri", "file://" + repo_root + "/subdir"}, {"name", "subdir"}},
        }));
        check(!workspace_roots::empty(), "roots stored from a roots/list result");
        bool subdir_match = false;
        for (const auto& id : workspace_roots::workspace_matching_repos())
            if (id == repo.repo_id) subdir_match = true;
        check(subdir_match, "workspace folder inside a repository matches it");

        // Repo-in-folder containment: a workspace root above the repository.
        workspace_roots::set_from_roots_array(json::array({{{"uri", "file://" + tmp.string()}}}));
        bool parent_match = false;
        for (const auto& id : workspace_roots::workspace_matching_repos())
            if (id == repo.repo_id) parent_match = true;
        check(parent_match, "workspace root containing a repository matches it");

        // Percent-encoded file:// URIs decode to canonical paths.
        std::string spaced = (tmp / "with space").string();
        fs::create_directories(spaced);
        workspace_roots::set_from_roots_array(json::array({
            {{"uri", "file://" + (tmp / "with%20space").string()}},
        }));
        check(!workspace_roots::empty() && workspace_roots::roots()[0].find(' ') != std::string::npos,
              "file:// URI percent-decoding resolves the real directory");

        // Non-file schemes are rejected.
        workspace_roots::set_from_roots_array(json::array({{{"uri", "https://example.com/x"}}}));
        check(workspace_roots::empty(), "non-file:// root URIs are rejected");

        // Unrelated workspace root: the repository must NOT resolve implicitly.
        std::string unrelated = (tmp / "unrelated").string();
        fs::create_directories(unrelated);
        workspace_roots::set_from_roots_array(json::array({{{"uri", "file://" + unrelated}}}));
        bool unrelated_leak = false;
        for (const auto& id : workspace_roots::workspace_matching_repos())
            if (id == repo.repo_id) unrelated_leak = true;
        check(!unrelated_leak, "unrelated workspace root does not match the sample repository");

        // An unscoped search now stays inside the announced workspace instead
        // of silently falling back to the whole registry.
        json scoped = unwrap(tools::call_tool("repository_search", {{"query", "main"}}), err);
        check(!err, "unscoped search with unrelated roots succeeds");
        check(scoped.value("search_scope", "") == "workspace_roots",
              "unscoped search reports search_scope=workspace_roots");
        check(scoped.contains("workspace_roots") && scoped["workspace_roots"].size() == 1 &&
                  scoped["workspace_roots"][0].get<std::string>() == unrelated,
              "search result echoes the announced workspace roots");
        check(scoped.value("repositories_searched", -1) == 0,
              "unrelated roots search covers zero repositories");
        check(!scoped.contains("files") || scoped["files"].empty(),
              "unrelated roots search returns no files from other projects");

        // Rooted search: the matching repository is used automatically.
        json rooted = unwrap(tools::call_tool("repository_search", {{"query", "greeter"}}), err);
        check(!err, "search resolves through announced workspace roots");
        check(rooted.value("search_scope", "") == "workspace_roots" ||
                  !rooted.value("repo_id", "").empty(),
              "grounded search reports its scope");

        // execute stays explicit: roots alone never pick a repository for it.
        unwrap(tools::call_tool("execute", {{"command", "echo nope"}}), err);
        check(err, "execute still requires an explicit repository when roots match none");

        workspace_roots::clear();
        check(workspace_roots::empty(), "roots cleared for the next session");
    }

    // ---- server JSON-RPC ----
    std::cout << "[server JSON-RPC]\n";
    {
        json init_req = {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"}, {"params", json::object()}};
        json init_resp = json::parse(server::handle_request(init_req.dump()));
        check(init_resp["result"].contains("protocolVersion"), "initialize returns protocolVersion");
        check(init_resp["result"]["capabilities"].contains("tools"), "capabilities advertise tools");
        check(init_resp["result"]["capabilities"].contains("resources"), "capabilities advertise resources");
        check(init_resp["result"]["capabilities"].contains("prompts"), "capabilities advertise prompts");
        check(init_resp["id"] == 1, "response echoes request id");

        // MCP Roots handshake: a client advertising roots causes the server
        // to issue a roots/list request, and the response updates session state.
        json roots_init = {
            {"jsonrpc", "2.0"}, {"id", 101}, {"method", "initialize"},
            {"params", {{"capabilities", {{"roots", {{"listChanged", true}}}}}}}
        };
        json roots_init_resp = json::parse(server::handle_request(roots_init.dump()));
        check(roots_init_resp.contains("result"), "roots-capable initialize succeeds");
        json roots_poll = json::parse(server::next_pending_request());
        check(roots_poll["method"] == "roots/list", "server polls client with roots/list");
        json roots_response = {
            {"jsonrpc", "2.0"}, {"id", roots_poll["id"]},
            {"result", {{"roots", {{{"uri", "file://" + repo_root}, {"name", "sample"}}}}}}
        };
        check(server::handle_request(roots_response.dump()).empty(), "roots/list response is consumed");
        check(!workspace_roots::empty() && workspace_roots::roots()[0] == repo_root,
              "roots/list response updates workspace roots");
        check(server::handle_request(
                  R"({"jsonrpc":"2.0","method":"notifications/roots/list_changed"})").empty(),
              "roots/list_changed is a notification");
        json roots_refresh = json::parse(server::next_pending_request());
        check(roots_refresh["method"] == "roots/list", "roots/list_changed triggers a refresh poll");
        workspace_roots::clear();

        json list_req = {{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/list"}};
        json list_resp = json::parse(server::handle_request(list_req.dump()));
        check(list_resp["result"]["tools"].is_array() && list_resp["result"]["tools"].size() >= 10, "tools/list returns tool array");

        json call_req = {{"jsonrpc", "2.0"}, {"id", 3}, {"method", "tools/call"},
                         {"params", {{"name", "file_tree"}, {"arguments", {{"path", repo_root}}}}}};
        json call_resp = json::parse(server::handle_request(call_req.dump()));
        check(call_resp.contains("result") && call_resp["result"].contains("content"), "tools/call wrapped in result");

        // ---- payload deduplication (structuredContent carries the bulk body) ----
        // MCP-03: the body only exists when a level asked for it, so the dedup rule
        // is asserted on a call that actually returns one.
        json fc_req = {{"jsonrpc", "2.0"}, {"id", 5}, {"method", "tools/call"},
                       {"params", {{"name", "file_content"},
                                   {"arguments", {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"},
                                                 {"mode", "full"}}}}}};
        json fc_resp = json::parse(server::handle_request(fc_req.dump()));
        check(fc_resp["result"].contains("structuredContent"), "file_content exposes structuredContent");
        check(fc_resp["result"]["structuredContent"].contains("content"), "structuredContent carries the file body");
        json fc_text = json::parse(fc_resp["result"]["content"][0]["text"].get<std::string>());
        check(!fc_text.contains("content"), "text block body trimmed (no duplicated body)");
        check(fc_text.value("content_omitted", false) == true, "text block flags the omitted body");
        check(fc_text.contains("returned_lines") && fc_text.contains("symbols"),
              "text block keeps the metadata and symbols");

        // MCP-03: the default level has no body at all, so there is nothing to
        // duplicate — the envelope is small on the wire, not just in the text block.
        json fc_lean_req = {{"jsonrpc", "2.0"}, {"id", 21}, {"method", "tools/call"},
                            {"params", {{"name", "file_content"},
                                        {"arguments", {{"repo_id", repo.repo_id}, {"file_path", "main.cpp"}}}}}};
        json fc_lean = json::parse(server::handle_request(fc_lean_req.dump()));
        check(!fc_lean["result"]["structuredContent"].contains("content") &&
                  fc_lean["result"]["structuredContent"].value("content_omitted", false),
              "the default outline envelope carries no file body anywhere");

        json bad_req = {{"jsonrpc", "2.0"}, {"id", 4}, {"method", "bogus/method"}};
        json bad_resp = json::parse(server::handle_request(bad_req.dump()));
        check(bad_resp.contains("error") && bad_resp["error"]["code"] == -32601, "unknown method -> -32601");

        // resources wired through the JSON-RPC dispatcher
        json rlist = {{"jsonrpc", "2.0"}, {"id", 6}, {"method", "resources/list"},
                      {"params", {{"repo_id", repo.repo_id}}}};
        json rlist_resp = json::parse(server::handle_request(rlist.dump()));
        check(rlist_resp["result"]["resources"].is_array() && !rlist_resp["result"]["resources"].empty(),
              "resources/list dispatched over JSON-RPC");

        json rread = {{"jsonrpc", "2.0"}, {"id", 7}, {"method", "resources/read"},
                      {"params", {{"uri", "repo://" + repo.repo_id + "/file/main.cpp"}}}};
        json rread_resp = json::parse(server::handle_request(rread.dump()));
        check(rread_resp["result"]["contents"][0]["text"].get<std::string>().find("greet") != std::string::npos,
              "resources/read dispatched over JSON-RPC");

        json rtpl = {{"jsonrpc", "2.0"}, {"id", 8}, {"method", "resources/templates/list"}};
        json rtpl_resp = json::parse(server::handle_request(rtpl.dump()));
        check(rtpl_resp["result"]["resourceTemplates"].is_array(),
              "resources/templates/list dispatched over JSON-RPC");

        json rmissing = {{"jsonrpc", "2.0"}, {"id", 9}, {"method", "resources/read"},
                         {"params", {{"uri", "repo://nope/index"}}}};
        json rmissing_resp = json::parse(server::handle_request(rmissing.dump()));
        check(rmissing_resp["error"]["code"] == -32002, "resources/read unknown resource -> -32002");
        check(rmissing_resp["error"]["data"]["uri"] == "repo://nope/index", "error data carries the uri");

        json rparams = {{"jsonrpc", "2.0"}, {"id", 10}, {"method", "resources/read"},
                        {"params", {{"uri", 42}}}};
        json rparams_resp = json::parse(server::handle_request(rparams.dump()));
        check(rparams_resp["error"]["code"] == -32602, "resources/read invalid params -> -32602");

        json rsub = {{"jsonrpc", "2.0"}, {"id", 11}, {"method", "resources/subscribe"},
                     {"params", {{"uri", "repo://" + repo.repo_id + "/index"}}}};
        json rsub_resp = json::parse(server::handle_request(rsub.dump()));
        check(rsub_resp["error"]["code"] == -32002, "resources/subscribe -> -32002 (not supported)");

        // prompts wired through the JSON-RPC dispatcher
        json plist = {{"jsonrpc", "2.0"}, {"id", 12}, {"method", "prompts/list"}};
        json plist_resp = json::parse(server::handle_request(plist.dump()));
        check(plist_resp["result"]["prompts"].is_array() && plist_resp["result"]["prompts"].size() == 3,
              "prompts/list dispatched over JSON-RPC");

        json pget = {{"jsonrpc", "2.0"}, {"id", 13}, {"method", "prompts/get"},
                     {"params", {{"name", "explain-architecture"},
                                 {"arguments", {{"repo_id", repo.repo_id}}}}}};
        json pget_resp = json::parse(server::handle_request(pget.dump()));
        check(pget_resp["result"]["messages"].is_array() && !pget_resp["result"]["messages"].empty(),
              "prompts/get dispatched over JSON-RPC");

        json punknown = {{"jsonrpc", "2.0"}, {"id", 14}, {"method", "prompts/get"},
                         {"params", {{"name", "nope"}}}};
        json punknown_resp = json::parse(server::handle_request(punknown.dump()));
        check(punknown_resp["error"]["code"] == -32002, "prompts/get unknown prompt -> -32002");
        check(punknown_resp["error"]["data"]["name"] == "nope", "error data carries the prompt name");

        json pparams = {{"jsonrpc", "2.0"}, {"id", 15}, {"method", "prompts/get"},
                        {"params", {{"name", 42}}}};
        json pparams_resp = json::parse(server::handle_request(pparams.dump()));
        check(pparams_resp["error"]["code"] == -32602, "prompts/get invalid params -> -32602");

        std::string notif = server::handle_request(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
        check(notif.empty(), "notifications produce no response");

        std::string garbage = server::handle_request("not json at all");
        json g_resp = json::parse(garbage);
        check(g_resp.contains("error") && g_resp["error"]["code"] == -32600, "malformed request -> -32600");
    }

        // ---- DB-01: failed full scans surface their cause through the MCP envelope ----
        {
          bool err;
          std::string gone_root = (tmp / "scan-fails").string();
          fs::create_directories(gone_root);
          write_file(gone_root + "/a.cpp", "int a_fn() { return 1; }\n");

          json initial = unwrap(tools::call_tool("index", {{"path", gone_root}}), err);
          check(!err && initial.value("status", "") == "indexed",
              "initial full index succeeds and establishes the repository");
          std::string scan_id = initial.value("repo_id", "");
          check(!scan_id.empty(), "initial index response returns repo_id");

          // Make the next repository walk fail after the repository has already
          // been registered and indexed. The tool must not claim success, and it
          // must preserve the engine's cause for the caller.
          fs::remove_all(gone_root);
          json failed = unwrap(tools::call_tool("index", {{"repo_id", scan_id}}), err);
          check(!err, "a failed scan is returned as an index result, not a malformed tool response");
          check(failed.value("status", "") == "index_failed",
              "failed full scan is reported as index_failed, never indexed");
          check(!failed.value("hint", "").empty() &&
                failed["hint"].get<std::string>().find("cannot walk repository") != std::string::npos,
              "the MCP hint includes the concrete repository-walk failure");
          check(failed.contains("index_coverage") &&
                !failed["index_coverage"].value("last_scan_error", "").empty(),
              "coverage metadata preserves the failed scan cause");
          check(failed.value("index_status", "") != "index_full" &&
                !failed.contains("files_refreshed"),
              "failed scan is not represented as complete or refreshed");
        }

    fs::remove_all(tmp);
    std::cout << (failures == 0 ? "\n[tools tests] ALL PASSED\n" : "\n[tools tests] " + std::to_string(failures) + " FAILURES\n");
    return failures;
}
