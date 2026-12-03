// Minimal test runner for the tree-sitter based parsers (C, C++, Python).
// Verifies symbol extraction and dependency extraction end-to-end.

#include "engine/parser.h"
#include "engine/parser/cpp_parser.h"
#include "engine/parser/python_parser.h"
#include "engine/parser/cuda_parser.h"
#include "engine/knowledge_store.h"
#include "engine/indexer.h"
#include "engine/symbol_index.h"
#include "engine/dependency_graph.h"
#include "engine/summary_store.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

static int failures = 0;

static void check(bool cond, const std::string& what) {
    if (cond) {
        std::cout << "  PASS: " << what << "\n";
    } else {
        std::cout << "  FAIL: " << what << "\n";
        ++failures;
    }
}

int run_parser_tests();

static bool has_symbol(const parser::FileMetadata& md, const std::string& name, const std::string& type) {
    for (const auto& s : md.symbols) {
        if (s.name == name && s.symbol_type == type) return true;
    }
    return false;
}

static bool has_dep(const parser::FileMetadata& md, const std::string& dep) {
    for (const auto& d : md.dependencies) {
        if (d == dep) return true;
    }
    return false;
}

static bool has_call(const parser::FileMetadata& md, const std::string& caller, const std::string& callee) {
    for (const auto& d : md.symbol_deps) {
        if (d.caller == caller && d.callee == callee) return true;
    }
    return false;
}

// PAR-02: the same call edge, checked with what the call SITE recorded — the
// callee spelled as written and the receiver of a member call.
static bool has_call_site(const parser::FileMetadata& md, const std::string& caller,
                          const std::string& callee, const std::string& qualified,
                          const std::string& receiver, const std::string& kind) {
    for (const auto& d : md.symbol_deps) {
        if (d.caller != caller || d.callee != callee) continue;
        if (d.callee_qualified == qualified && d.receiver == receiver && d.call_kind == kind) return true;
    }
    return false;
}

// How many edges share a bare callee tail (used to prove two same-named
// methods on different receivers are NOT collapsed into one edge).
static int count_callee(const parser::FileMetadata& md, const std::string& callee) {
    int n = 0;
    for (const auto& d : md.symbol_deps) if (d.callee == callee) ++n;
    return n;
}

static std::string write_fixture(const std::string& dir, const std::string& name, const std::string& content) {
    std::filesystem::path p = std::filesystem::path(dir) / name;
    std::ofstream f(p);
    f << content;
    f.close();
    return p.string();
}

int run_parser_tests() {
    failures = 0;
    namespace fs = std::filesystem;
    fs::path tmp = fs::temp_directory_path() / "ai-tools-parser-tests";
    fs::create_directories(tmp);

    // ---- C++ ----
    std::cout << "[cpp_parser: C++]\n";
    std::string cpp = write_fixture(tmp, "widget.cpp", R"cpp(
#include "widget.h"
#include <string>

namespace app {

class Widget : public Base {
public:
    void draw(int x, int y) const;
    int resize(int w, int h) {
        return w * h;
    }
private:
    int size_;
};

struct Point {
    int x;
    int y;
};

enum Color { RED, GREEN };

void free_function(int a, int b) {
    (void)a; (void)b;
}

} // namespace app
)cpp");

    parser::FileMetadata md = parser::parse_cpp(cpp);
    check(md.language == "cpp", "language is cpp");
    check(md.file_type == "source", "file_type is source");
    check(md.line_count > 10, "line_count > 10");
    check(has_symbol(md, "app", "namespace"), "namespace app found");
    check(has_symbol(md, "Widget", "class"), "class Widget found");
    check(has_symbol(md, "Point", "struct"), "struct Point found");
    check(has_symbol(md, "Color", "enum"), "enum Color found");
    check(has_symbol(md, "draw", "function"), "method draw found");
    check(has_symbol(md, "resize", "function"), "method resize found");
    check(has_symbol(md, "free_function", "function"), "free_function found");
    check(has_dep(md, "widget.h"), "include widget.h found");
    check(has_dep(md, "string"), "include <string> found");

    // Declaration vs definition
    bool draw_is_decl = false, resize_is_def = false;
    for (const auto& s : md.symbols) {
        if (s.name == "draw") draw_is_decl = s.is_declaration && !s.is_definition;
        if (s.name == "resize") resize_is_def = s.is_definition;
    }
    check(draw_is_decl, "draw marked as declaration");
    check(resize_is_def, "resize marked as definition");

    // Scope tracking
    bool widget_scoped = false;
    for (const auto& s : md.symbols) {
        if (s.name == "resize" && s.scope == "app::Widget") widget_scoped = true;
    }
    check(widget_scoped, "resize scope is app::Widget");

    // ---- Symbol-level call edges (C++) ----
    std::cout << "[symbol call edges: C++]\n";
    std::string calls_cpp = write_fixture(tmp, "calls.cpp", R"cpp(
#include "api.h"

void helper(int x);

int compute(int a, int b) {
    helper(a);
    int r = compute(b, a); // recursion
    return r;
}

class Svc {
public:
    void run() {
        helper(1);
        other();
    }
};

struct Runner {
    void execute();
};

void drive(Runner objectA, Runner objectB, Nested outer) {
    objectA.execute();
    objectB.execute();
    outer.inner.run();
}
)cpp");
    parser::FileMetadata mdcalls = parser::parse_cpp(calls_cpp);
    check(has_call(mdcalls, "compute", "helper"), "compute -> helper call edge");
    check(has_call(mdcalls, "compute", "compute"), "recursive call edge");
    check(has_call(mdcalls, "Svc::run", "helper"), "method call edge with qualified caller");
    check(has_call(mdcalls, "Svc::run", "other"), "unknown callee still captured");

    // PAR-02: the call site records its spelling and receiver, so the same
    // bare tail reached through two receivers stays two distinct edges.
    check(has_call_site(mdcalls, "drive", "execute", "objectA.execute", "objectA", "method"),
          "PAR-02: objectA.execute edge keeps receiver and call-site spelling");
    check(has_call_site(mdcalls, "drive", "execute", "objectB.execute", "objectB", "method"),
          "PAR-02: objectB.execute edge stays distinct from objectA.execute");
    check(count_callee(mdcalls, "execute") == 2, "PAR-02: same-named methods on different receivers not collapsed");
    check(has_call_site(mdcalls, "drive", "run", "outer.inner.run", "outer.inner", "method"),
          "PAR-02: nested receiver expression preserved");
    check(has_call_site(mdcalls, "compute", "helper", "helper", "", "direct"),
          "PAR-02: direct call records qualified spelling with empty receiver");

    // ---- C ----
    std::cout << "[cpp_parser: C]\n";
    std::string c = write_fixture(tmp, "matrix.c", R"c(
#include <stdlib.h>
#include "matrix.h"

typedef struct Matrix {
    int rows;
    int cols;
    double* data;
} Matrix;

Matrix* matrix_create(int rows, int cols) {
    Matrix* m = malloc(sizeof(Matrix));
    m->rows = rows;
    m->cols = cols;
    return m;
}

int matrix_trace(const Matrix* m) {
    int t = 0;
    return t;
}
)c");

    parser::FileMetadata mdc = parser::parse_cpp(c);
    check(mdc.language == "c", "language is c");
    check(has_symbol(mdc, "Matrix", "struct"), "struct Matrix found");
    check(has_symbol(mdc, "matrix_create", "function"), "matrix_create found");
    check(has_symbol(mdc, "matrix_trace", "function"), "matrix_trace found");
    check(has_dep(mdc, "matrix.h"), "include matrix.h found");
    check(has_dep(mdc, "stdlib.h"), "include <stdlib.h> found");

    // ---- Python ----
    std::cout << "[python_parser]\n";
    std::string py = write_fixture(tmp, "service.py", R"py(
import os
from typing import List
from .utils import helper

@dataclass
class Config:
    name: str = "default"
    retries: int = 3

    def validate(self) -> bool:
        return bool(self.name)

async def fetch(url: str) -> str:
    return url

def main(argv: List[str]) -> int:
    cfg = Config()
    return 0 if cfg.validate() else 1
)py");

    parser::FileMetadata mdp = parser::parse_python(py);
    check(mdp.language == "python", "language is python");
    check(has_symbol(mdp, "Config", "class"), "class Config found");
    check(has_symbol(mdp, "validate", "function"), "method validate found");
    check(has_symbol(mdp, "fetch", "async_function"), "async def fetch found");
    check(has_symbol(mdp, "main", "function"), "def main found");
    check(has_dep(mdp, "os"), "import os found");
    check(has_dep(mdp, "typing"), "from typing import found");
    check(has_dep(mdp, "utils"), "from .utils import found");

    // Class scope
    bool validate_scoped = false;
    for (const auto& s : mdp.symbols) {
        if (s.name == "validate" && s.scope == "Config") validate_scoped = true;
    }
    check(validate_scoped, "validate scope is Config");

    // ---- Symbol-level call edges (Python) ----
    std::cout << "[symbol call edges: Python]\n";
    check(has_call(mdp, "main", "Config"), "main -> Config() constructor call");
    check(has_call(mdp, "Config.validate", "bool"), "method call edge with qualified caller");
    // PAR-02: attribute calls keep the spelling and the receiver (no more
    // silent truncation of 'cfg.validate' to 'validate').
    check(has_call_site(mdp, "main", "validate", "cfg.validate", "cfg", "method"),
          "PAR-02: cfg.validate edge keeps receiver and call-site spelling");

    // ---- CUDA ----
    std::cout << "[cuda_parser]\n";
    std::string cu = write_fixture(tmp, "kernel.cu", R"cu(
#include <cuda_runtime.h>
#include "kernels.h"

__global__ void scale_kernel(float* data, float factor, int n) {
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n) data[i] *= factor;
}

__device__ float helper(float x) {
    return x * x;
}

void launch(float* d, int n) {
    scale_kernel<<<(n + 255) / 256, 256>>>(d, 2.0f, n);
}
)cu");

    parser::FileMetadata mdu = parser::parse_cuda(cu);
    check(mdu.language == "cuda", "language is cuda");
    check(mdu.file_type == "cuda", "file_type is cuda");
    check(has_symbol(mdu, "scale_kernel", "kernel"), "__global__ kernel found");
    check(has_symbol(mdu, "helper", "device_function"), "__device__ function found");
    check(has_symbol(mdu, "launch", "function"), "host launch function found");
    check(has_dep(mdu, "cuda_runtime.h"), "include cuda_runtime.h found");
    check(has_dep(mdu, "kernels.h"), "include kernels.h found");

    // ---- Graceful degradation ----
    std::cout << "[graceful degradation]\n";
    parser::FileMetadata missing = parser::parse_file((tmp / "does_not_exist.cpp").string(), "cpp");
    check(missing.symbols.empty(), "missing file returns empty metadata (no crash)");

    std::string broken = write_fixture(tmp, "broken.cpp", "class {{{ broken !! (( ");
    parser::FileMetadata mdb = parser::parse_file(broken, "cpp");
    check(mdb.line_count >= 1, "broken file still parsed without crash");

    std::string other = write_fixture(tmp, "notes.txt", "just some text\n");
    parser::FileMetadata mdt = parser::parse_file(other, "unknown");
    check(mdt.file_type == "other", "unowned file type returns basic metadata");
    check(mdt.symbols.empty(), "unowned file type extracts no symbols");

    // ---- PAR-01: the regex fallback is a DECLARED level, not a catch-all ----
    // parser::regex_source_extensions() is the only way a language reaches the
    // fallback; anything else is 'unknown' and stays outside the index. Before
    // this fix the fallback existed in parse_file but the indexer's own
    // extension list excluded every file it could handle, so it never ran.
    std::cout << "[regex fallback (PAR-01): extension vocabulary]\n";
    static const char* kDeclared[] = {"js", "jsx", "ts", "tsx", "java", "go", "rb", "rs"};
    for (const char* ext : kDeclared) {
        check(parser::get_language_from_extension(ext) == "regex",
              std::string("declared fallback extension .") + ext + " maps to regex");
    }
    static const char* kUnowned[] = {"txt", "md", "json", "csv", "yaml", "bin", "unknownext", ""};
    for (const char* ext : kUnowned) {
        check(parser::get_language_from_extension(ext) == "unknown",
              std::string("undeclared extension .") + ext + " stays unknown");
    }
    {
        // The vocabulary really is one union, and every entry of it is indexable:
        // the walk and the language gate ask the same table (no second list).
        const auto& all = parser::supported_source_extensions();
        bool union_ok = !all.empty(), has_fallback = false, has_grammar = false;
        for (const auto& e : all) {
            if (parser::get_language_from_extension(e.substr(1)) == "unknown") union_ok = false;
            if (e == ".js") has_fallback = true;
            if (e == ".cpp") has_grammar = true;
        }
        check(union_ok && has_fallback && has_grammar,
              "supported extensions are the union of grammar languages and declared fallbacks");
        check(parser::tree_sitter_source_extensions().size() + parser::regex_source_extensions().size()
                  == all.size(),
              "supported extensions are exactly grammar level plus fallback level, no duplicates");
    }

    std::cout << "[regex fallback (PAR-01): extraction]\n";
    const std::string js_src =
        "import config from './config'\n"
        "\n"
        "class Widget {\n"
        "  greet(name) { return name }\n"
        "}\n"
        "\n"
        "function topFn() { return 1 }\n";
    std::string js = write_fixture(tmp, "widget.js", js_src);
    parser::FileMetadata mdjs = parser::parse_file(js, parser::get_language_from_extension("js"), js_src);
    check(mdjs.language == "regex", "a declared fallback file is parsed as language 'regex'");
    check(mdjs.file_type == "source", "a declared fallback file is a source file, not 'other'");
    check(!mdjs.is_binary, "a fallback source file is not binary");
    check(has_symbol(mdjs, "Widget", "class"), "fallback finds class Widget");
    check(has_symbol(mdjs, "topFn", "function"), "fallback finds function topFn");
    check(has_dep(mdjs, "config"), "fallback finds an import dependency");

    // A binary snapshot yields no invented symbols, exactly as in the grammar
    // branches: pattern noise over non-text bytes would otherwise travel into
    // searches and the graph as if it were declarations.
    {
        const std::string bin_src = std::string("function fake() {\n") + std::string("\x00\x01\x02", 3) + "}\n";
        std::string bin = write_fixture(tmp, "payload.js", bin_src);
        parser::FileMetadata mdbin = parser::parse_file(bin, "regex", bin_src);
        check(mdbin.is_binary, "NUL byte detected in a fallback file");
        check(mdbin.symbols.empty(), "binary fallback file yields no invented symbols");
        check(mdbin.dependencies.empty(), "binary fallback file yields no invented dependencies");
    }

    // ---- End-to-end: indexer -> knowledge store -> queries ----
    std::cout << "[indexer end-to-end]\n";
    {
        knowledge_store::KnowledgeStore store;
        std::string db = (tmp / "test.db").string();
        check(store.open(db), "knowledge store opens");

        indexer::index_file(store, cpp, "repo-1");
        indexer::index_file(store, py, "repo-1");

        // PAR-01: the fallback is reachable through the ORDINARY indexing flow,
        // not only through a direct parse_file call — index_file no longer skips
        // a language the parser can actually handle.
        indexer::UpdateReport js_report = indexer::index_file(store, js, "repo-1");
        check(js_report.indexed && !js_report.skipped_language,
              "index_file indexes a declared fallback file instead of skipping it");
        bool js_sym_found = false;
        for (const auto& s : symbol_index::get_file_symbols(store, "repo-1", js))
            if (s.find("topFn") != std::string::npos) js_sym_found = true;
        check(js_sym_found, "fallback symbol is queryable after indexing through index_file");
        auto js_row = store.query("SELECT language, file_type FROM files WHERE path = ?", js);
        check(!js_row.empty() && js_row[0][0] == "regex" && js_row[0][1] == "source",
              "the stored language/file_type of a fallback file describes the fallback level");
        auto js_edge = store.query("SELECT dep_type FROM dependencies WHERE source_path = ? LIMIT 1", js);
        check(!js_edge.empty() && js_edge[0][0] == "import",
              "fallback dependencies are recorded as imports, not includes");

        // An unowned extension is still skipped, and skipping writes no record.
        indexer::UpdateReport txt_report = indexer::index_file(store, other, "repo-1");
        check(!txt_report.indexed && txt_report.skipped_language,
              "an unowned file type is still skipped by the language gate");
        check(store.query("SELECT 1 FROM files WHERE path = ?", other).empty(),
              "a skipped unowned file stores no record");

        check(!indexer::needs_indexing(store, cpp, "repo-1"), "indexed file not stale");

        auto syms = symbol_index::get_file_symbols(store, "repo-1", cpp);
        check(!syms.empty(), "symbols queryable after indexing");

        auto deps = dependency_graph::get_dependencies(store, "repo-1", cpp);
        bool found_widget_h = false;
        for (const auto& d : deps) if (d == "widget.h") found_widget_h = true;
        check(found_widget_h, "dependency queryable after indexing");

        summary_store::store_file_summary(store, "repo-1", cpp, "Widget module");
        check(summary_store::get_file_summary(store, "repo-1", cpp) == "Widget module", "summary stored and retrieved");

        // Modify the file -> hash changes -> needs re-indexing
        {
            std::ofstream f(cpp);
            f << "// changed\n" << R"cpp(
class Widget {
public:
    void draw() {}
};
)cpp";
        }
        check(indexer::needs_indexing(store, cpp, "repo-1"), "modified file detected as stale");
        indexer::index_file(store, cpp, "repo-1");
        check(!indexer::needs_indexing(store, cpp, "repo-1"), "re-indexed file fresh again");
    }

    fs::remove_all(tmp);

    std::cout << (failures == 0 ? "\n[parser tests] ALL PASSED\n" : "\n[parser tests] " + std::to_string(failures) + " FAILURES\n");
    return failures;
}
