#include "parser.h"
#include "parser/cpp_parser.h"
#include "parser/cuda_parser.h"
#include "parser/python_parser.h"
#include "../utils/perf_metrics.h"

#include <fstream>
#include <iterator>
#include <algorithm>
#include <regex>
#include <sstream>

namespace parser {

FileMetadata parse_file(const std::string& file_path, const std::string& language,
                        const std::string& content) {
    PERF_SCOPE("parser.parse_file");
    PERF_COUNTER(std::string("parser.parse_file.lang.") + language);
    // Every branch parses the caller's snapshot: the file is never reopened,
    // so the caller's hash and these results provably describe one version
    // (IDX-03). file_path only identifies the file (path, file_type).
    if (language == "c" || language == "cpp") {
        return parse_cpp(file_path, content);
    }
    if (language == "cuda") {
        return parse_cuda(file_path, content);
    }
    if (language == "python") {
        return parse_python(file_path, content);
    }

    // Declared fallback languages (PAR-01): regex-based structural extraction,
    // basic patterns only, no semantic understanding. Reached only through the
    // extension table, which is what makes it reachable from the ordinary
    // indexing flow: previously the indexer held its own extension list and
    // excluded every language this branch could handle, so this code never ran
    // outside the tests.
    PERF_COUNTER("parser.regex_fallback");
    FileMetadata metadata;
    detail::fill_basic_metadata(metadata, file_path, content);
    metadata.language = language;
    // Pattern extraction over bytes that are not text produces noise, not
    // knowledge, and a binary file's invented "symbols" would then travel into
    // searches and the dependency graph as if they were declarations. The
    // tree-sitter branches already return before symbol extraction on a binary
    // snapshot; the fallback is held to the same bar.
    if (metadata.is_binary) {
        PERF_COUNTER("parser.regex_fallback.binary_no_symbols");
        return metadata;
    }
    metadata.symbols = detail::regex_extract_symbols(content);
    metadata.dependencies = detail::regex_extract_dependencies(content);
    // PAR-02 closure: the fallback now records symbol-level call edges too
    // (previously it emitted only file-level imports, so a js/ts/java/go/rb/rs
    // caller was invisible to get_callers/get_callees and the MCP graph tool).
    // The facts are approximations by construction: pattern-matching cannot see
    // scope or type. A call edge from this extractor records the callee spelling
    // as written, an approximate written-argument count, and whether the
    // receiver reads as a name or an expression — single-file syntax only.
    // Per plan PAR-03: a regex-derived edge can reach `spelling`, `candidates`,
    // or `unresolved`; it must NEVER carry a resolution_* state (the resolver
    // gates on the file's language for exactly this reason).
    metadata.symbol_deps = detail::regex_extract_call_sites(content);
    return metadata;
}

FileMetadata parse_file(const std::string& file_path, const std::string& language) {
    // Disk convenience wrapper: read once, then parse the snapshot. A read
    // failure yields the same minimal metadata as before (no crash).
    std::string content;
    if (!detail::read_file_content(file_path, content)) {
        FileMetadata metadata;
        metadata.path = file_path;
        metadata.language = language;
        return metadata;
    }
    return parse_file(file_path, language, content);
}

// PAR-01: one canonical extension -> language table, declared once here. Every
// "is this file indexable?" question in the codebase answers through this
// function, so the parser's dispatch and the indexer's walk can no longer hold
// separate lists of extensions and drift apart (that drift was PAR-01: the regex
// fallback below was unreachable in the ordinary flow because the indexer's own
// list excluded every extension this function reported as unknown).
//
// Two distinct levels, deliberately separated:
//   * tree-sitter grammars — the real parsers (c/cpp, cuda, python).
//   * regex fallback — DECLARED source extensions with no grammar compiled in.
//     A language only ever reaches the regex fallback through this declaration;
//     an extension absent here is `unknown` and stays outside the index.
// `unknown` is therefore not "an unsupported source language", it is "a file
// this index does not own" (documentation text, data, binaries, ...).
//
// The regex list is a policy choice, not a capability claim: extraction is
// pattern-based and makes no semantic claim (PAR-02/PAR-03 discipline applies
// to whatever it produces). Extensions are lower-case, as get_extension yields.
const std::vector<std::string>& tree_sitter_source_extensions() {
    static const std::vector<std::string> extensions = {
        ".c", ".cpp", ".cc", ".cxx", ".c++",
        ".h", ".hpp", ".hxx", ".hh", ".h++",
        ".cu", ".cuh",
        ".py"};
    return extensions;
}

const std::vector<std::string>& regex_source_extensions() {
    static const std::vector<std::string> extensions = {
        ".js", ".jsx", ".ts", ".tsx",
        ".java", ".go", ".rb", ".rs"};
    return extensions;
}

const std::vector<std::string>& supported_source_extensions() {
    // Built once from the two lists above, so no second list of indexable
    // extensions exists anywhere else (the single definition PAR-01 asks for).
    static const std::vector<std::string> supported = [] {
        std::vector<std::string> all = tree_sitter_source_extensions();
        const auto& regex = regex_source_extensions();
        all.insert(all.end(), regex.begin(), regex.end());
        return all;
    }();
    return supported;
}

// Extension -> "c"|"cpp"|"cuda"|"python"|"regex"|"unknown". `regex` is the
// declared fallback level; the grammar a `regex` file gets parsed with is
// detail::regex_extract_*, never tree-sitter.
std::string get_language_from_extension(const std::string& extension) {
    if (extension == "c") return "c";
    if (extension == "cpp" || extension == "cc" || extension == "cxx" || extension == "c++" ||
        extension == "h" || extension == "hpp" || extension == "hxx" || extension == "hh" ||
        extension == "h++") return "cpp";
    if (extension == "cu" || extension == "cuh") return "cuda";
    if (extension == "py") return "python";
    for (const std::string& declared : regex_source_extensions()) {
        if (extension == declared.substr(1)) return "regex";
    }
    return "unknown";
}

namespace detail {

bool read_file_content(const std::string& file_path, std::string& content) {
    PERF_SCOPE("parser.read_file_content");
    std::ifstream file(file_path, std::ios::binary);
    if (!file.is_open()) {
        return false;
    }
    content.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    PERF_VALUE("parser.read_file_content.bytes", content.size());
    return true;
}

void fill_basic_metadata(FileMetadata& metadata, const std::string& file_path, const std::string& content) {
    metadata.path = file_path;

    // Binary detection: NUL byte in the first chunk
    metadata.is_binary = false;
    size_t check = std::min(content.size(), size_t(8192));
    for (size_t i = 0; i < check; ++i) {
        if (content[i] == '\0') {
            metadata.is_binary = true;
            break;
        }
    }

    // Line count
    metadata.line_count = 0;
    for (char c : content) {
        if (c == '\n') {
            metadata.line_count++;
        }
    }
    if (!content.empty() && content.back() != '\n') {
        metadata.line_count++;
    }

    // File type from extension, through the same extension -> language table
    // that decides indexability (PAR-01): a file the index owns is a source or a
    // header, and a DECLARED fallback language is a source file. Only a file no
    // parser owns is 'other'.
    std::string ext = file_path.substr(file_path.rfind('.') + 1);
    const std::string language = get_language_from_extension(ext);
    if (language == "cpp" &&
        (ext == "h" || ext == "hpp" || ext == "hxx" || ext == "hh" || ext == "h++")) {
        metadata.file_type = "header";
    } else if (language == "cuda") {
        metadata.file_type = "cuda";
    } else if (language != "unknown") {
        metadata.file_type = "source";
    } else {
        metadata.file_type = "other";
    }

    metadata.size_bytes = static_cast<int>(content.size());
}

std::vector<SymbolInfo> regex_extract_symbols(const std::string& content) {
    std::vector<SymbolInfo> symbols;

    // Basic structural patterns: class / function / def / struct / interface declarations
    static const std::regex patterns[] = {
        std::regex("(^|\\s)(class|struct|interface|enum)\\s+([A-Za-z_][A-Za-z0-9_]*)"),
        std::regex("(^|\\s)(function|def|func|fn)\\s+([A-Za-z_][A-Za-z0-9_]*)"),
    };

    std::istringstream stream(content);
    std::string line;
    int line_no = 0;
    while (std::getline(stream, line)) {
        line_no++;
        for (const auto& re : patterns) {
            std::smatch m;
            if (std::regex_search(line, m, re)) {
                SymbolInfo sym;
                sym.name = m[3].str();
                std::string kw = m[2].str();
                sym.symbol_type = (kw == "class" || kw == "interface") ? "class"
                                : (kw == "struct") ? "struct"
                                : (kw == "enum") ? "enum" : "function";
                sym.signature = line;
                sym.start_line = line_no;
                sym.end_line = line_no;
                sym.is_declaration = true;
                symbols.push_back(sym);
                break;
            }
        }
    }
    return symbols;
}

std::vector<std::string> regex_extract_dependencies(const std::string& content) {
    std::vector<std::string> deps;
    static const std::regex import_re("(^|\\s)(import|include|require|use|from)\\s+[<\"']?([^\"'\\s<>;]+)[\"'>]?", std::regex::ECMAScript);

    std::istringstream stream(content);
    std::string line;
    while (std::getline(stream, line)) {
        std::smatch m;
        if (std::regex_search(line, m, import_re)) {
            deps.push_back(m[3].str());
        }
    }
    return deps;
}

// PAR-02 closure: call sites for the regex fallback. Line-leading `name(` or
// `obj.name(` — deliberately narrow (only a call starting a line, or following
// an operator/return), because broad pattern matching invents edges from words
// inside strings and comments and every invented edge is a precision loss in
// the graph.
std::vector<SymbolDependency> regex_extract_call_sites(const std::string& content) {
    std::vector<SymbolDependency> deps;
    static const std::regex call_re(R"((^|[=>(,;{}+\-*/&|!?return\s])([A-Za-z_][A-Za-z0-9_.]*\())");

    // Written argument count of a call whose spelled target ends just before
    // '(' in `line`: scan the line text from that paren to its close, counting
    // top-level commas. A call closed on a later line records -1 (unknown)
    // rather than a guessed number — regex is not a parser and must say so.
    auto written_arg_count = [](const std::string& text, size_t open) -> int {
        int depth = 0;
        int commas = 0;
        for (size_t i = open; i < text.size(); ++i) {
            char c = text[i];
            if (c == '(' || c == '[' || c == '{') {
                ++depth;
            } else if (c == ')' || c == ']' || c == '}') {
                --depth;
                if (depth == 0) return (commas == 0 && i == open) ? 0 : commas + 1;
            } else if (c == ',' && depth == 1) {
                ++commas;
            }
        }
        return -1; // not closed on this line
    };

    std::istringstream stream(content);
    std::string line;
    int line_no = 0;
    while (std::getline(stream, line)) {
        line_no++;
        auto it = std::sregex_iterator(line.begin(), line.end(), call_re);
        auto end = std::sregex_iterator();
        for (; it != end; ++it) {
            const std::smatch& m = *it;
            std::string spelling = m[2].str();
            if (!spelling.empty() && spelling.back() == '(') spelling.pop_back();
            if (spelling.empty()) continue;
            // Skip keywords that pattern-match as calls: control flow is not a call.
            if (spelling == "if" || spelling == "while" || spelling == "for" ||
                spelling == "switch" || spelling == "return" || spelling == "catch" ||
                spelling == "with") {
                continue;
            }
            SymbolDependency dep;
            size_t dot = spelling.rfind('.');
            if (dot != std::string::npos) {
                dep.callee = spelling.substr(dot + 1);
                dep.receiver = spelling.substr(0, dot);
                dep.call_kind = "method";
                // A single-identifier receiver reads as a name; a dotted chain
                // (a.b.c.method) or anything else is an expression to the regex.
                dep.receiver_kind = dep.receiver.find('.') == std::string::npos ? "named"
                                                                                : "expression";
            } else {
                dep.callee = spelling;
                dep.call_kind = "direct";
            }
            dep.callee_qualified = spelling;
            dep.line = line_no;
            // The match ends with '(' (spelling kept it before trimming), so the
            // open paren sits at m.position(2) + spelling.size() in the line.
            size_t open = static_cast<size_t>(m.position(2)) + spelling.size();
            dep.arg_count = written_arg_count(line, open);
            deps.push_back(dep);
        }
    }
    return deps;
}

}

}
