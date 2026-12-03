#pragma once

#include <string>
#include <vector>

namespace parser {

struct SymbolInfo {
    std::string name;
    std::string symbol_type;
    std::string signature;
    int start_line;
    int end_line;
    std::string scope;
    bool is_declaration;
    bool is_definition;
    bool is_exported;
    // PAR-03: the declared base list of a class/struct (C++/CUDA only): the
    // type spellings written in its base_class_clause, kept as syntax. An
    // empty vector means "no bases recorded" — for a type with no base clause
    // that IS the answer, for a language or a parse-error-guarded subtree it
    // means unknown (the resolver never infers a hierarchy from an empty list
    // it cannot distinguish from an unrecorded one).
    std::vector<std::string> base_types;
    // PAR-03: declared parameter count of a function/method row. -1 = not
    // recorded or variadic (a `...` makes the arity unknowable); >= 0 is the
    // number of declared parameters. Used only to narrow same-name candidates
    // by written arity — selection by argument TYPE is out of scope by design.
    int arity = -1;
};

// PAR-02 (syntactic step): a call edge carries, besides the bare callee tail
// used for name matching, the callee spelled as written at the call site and
// the receiver expression when the call is a method call. This disambiguates
// `objectA.execute()` from `objectB.execute()` without any type analysis: it
// is still pure syntax (Tree-sitter), and it makes NO semantic claim —
// overload, virtual dispatch, function pointer, template and indirect calls
// remain unresolved (documented limitation, not a bug to hide).
// PAR-03 (static step): the call site also records its arity and what KIND of
// receiver it spells. arg_count is the number of argument expressions written
// at the call site (-1 = unregistered/variadic: a call through `...`, a macro,
// or a fallback parser that cannot parse the parentheses reliably); it lets a
// query narrow same-tail candidates by arity, never select an overload by
// argument TYPE. receiver_kind classifies the receiver syntactically:
//   "named"      — a single name (identifier / qualified name): resolvable
//                  against recorded declarations;
//   "this"       — an implicit or explicit `this` member call: resolvable
//                  through the enclosing scope;
//   "expression" — subscripted/called/parenthesized receiver (`vec[i].h()`,
//                  `factory()->k()`): text kept for display only, never a
//                  resolution input;
//   ""           — no receiver (direct call) or not recorded (legacy rows).
struct SymbolDependency {
    std::string caller;            // qualified name of the enclosing symbol ("" = file level)
    std::string callee;            // bare tail of the called symbol, as before (matching identity)
    std::string callee_qualified;  // callee text as written ("objectA.execute", "ns::func", "self.run")
    std::string receiver;          // receiver expression for method calls ("objectA", "this", "self"); "" for direct calls
    std::string call_kind;         // "direct" | "method" | "" (older parsers / regex)
    int line;
    int arg_count = -1;            // PAR-03: written argument count, -1 = unknown/variadic
    std::string receiver_kind;     // PAR-03: "named" | "this" | "expression" | ""
};

// PAR-03 (C++/CUDA only): one DECLARED name with its declared type, captured
// as syntax at indexing time. This is the fact a query needs to turn a call
// site's receiver NAME into a TYPE: `Widget w; w.draw();` records that `w` is
// declared `Widget`, so the resolver can look up `Widget::draw` in the live
// symbol inventory. kind:
//   "local" | "parameter" | "field" | "global" — declaration sites;
//   "alias" — typedef/using: alias_to records what it renames, and the
//             resolver deliberately does NOT follow aliases (documented gap).
// declared_type is the normalized type text preceding the declarator
// ("const Widget *", "int"); empty when the declaration has no type the
// parser can name (`auto x;` -> empty: deduction stays unresolved). When the
// declaration initializes through `new T`, initializer_type records T.
struct DeclarationInfo {
    std::string name;
    std::string declared_type;
    std::string kind;
    std::string alias_to;
    std::string initializer_type;
    std::string scope;      // the enclosing symbol's qualified spelling ("" = file level)
    int start_line = 0;
    int end_line = 0;
};

struct FileMetadata {
    std::string path;
    std::string language;
    std::string file_type;
    int size_bytes;
    int line_count;
    bool is_binary;
    std::vector<SymbolInfo> symbols;
    std::vector<std::string> dependencies;
    std::vector<SymbolDependency> symbol_deps;
    // PAR-03: declared names with their types (C++/CUDA grammar parsers only;
    // python and the regex fallback record none — "no declarations" is the
    // documented spelling-only state, not missing data).
    std::vector<DeclarationInfo> declarations;
};

// Parse a file from disk and extract metadata.
// Reads the file once; on read failure returns minimal metadata (no crash).
FileMetadata parse_file(const std::string& file_path, const std::string& language);

// Parse a file from an already-read byte snapshot (IDX-03).
// The caller keeps the buffer it hashed and passes it here, so symbols,
// dependencies and basic metadata provably describe the exact bytes the
// caller hashed. file_path is used only for identity (path/file_type),
// never reopened.
FileMetadata parse_file(const std::string& file_path, const std::string& language,
                        const std::string& content);

// ---------------------------------------------------------------------------
// PAR-01: which files the index owns, declared once.
//
// get_language_from_extension() is the single extension -> language vocabulary:
// the parser's dispatch and the indexer's walk (scan_indexable_files,
// repo_coverage) and its language gate (index_snapshot/index_file) all ask the
// same question, so they cannot hold two lists that drift apart. That drift is
// what PAR-01 reported: the regex fallback below existed but was unreachable in
// the ordinary indexing flow, because the indexer's own extension list excluded
// every file the fallback could handle.
//
// Three levels, deliberately separated:
//   * a tree-sitter language ("c" | "cpp" | "cuda" | "python") — a real parser;
//   * "regex" — a DECLARED source extension with no grammar compiled in, parsed
//     by the regex fallback below (structural patterns, no semantic claim);
//   * "unknown" — no parser owns this file. It stays outside the index.
// "unknown" is therefore not "a source language we do not support", it is
// "a file this index does not own": documentation, data, binaries, and any
// source language absent from regex_source_extensions().
// ---------------------------------------------------------------------------

// Get language from file extension (extension without dot):
// "c" | "cpp" | "cuda" | "python" | "regex" | "unknown".
std::string get_language_from_extension(const std::string& extension);

// Extensions handled by a tree-sitter grammar, as ".ext" spellings.
const std::vector<std::string>& tree_sitter_source_extensions();

// Extensions handled by the regex fallback, as ".ext" spellings. This list is
// the policy boundary of the fallback: a language becomes indexable here and
// nowhere else. Extraction here is pattern-based only.
const std::vector<std::string>& regex_source_extensions();

// Every extension the index owns: tree-sitter ∪ regex. A file is indexable
// exactly when its extension is in this list.
const std::vector<std::string>& supported_source_extensions();

// Shared helpers used by the tree-sitter language parsers
namespace detail {

// Read raw file bytes; returns false if the file cannot be read.
bool read_file_content(const std::string& file_path, std::string& content);

// Populate path/language/file_type/size/line_count/binary from raw content.
void fill_basic_metadata(FileMetadata& metadata, const std::string& file_path, const std::string& content);

// Regex-based fallback (priority 3): basic class/function/import declarations.
std::vector<SymbolInfo> regex_extract_symbols(const std::string& content);
std::vector<std::string> regex_extract_dependencies(const std::string& content);

// PAR-03: the fallback also records direct call sites as spelling-only edges
// (a line-leading `name(` matches), with an APPROXIMATE arity: the number of
// top-level commas inside the outer parentheses, -1 when the parentheses
//cannot be parsed. No receiver is claimed ("" / kind ""), no declarations,
// no base types — a fallback edge can never reach a resolution_* state.
std::vector<SymbolDependency> regex_extract_call_sites(const std::string& content);

}

}
