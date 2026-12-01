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
};

struct SymbolDependency {
    std::string caller; // qualified name of the enclosing symbol ("" = file level)
    std::string callee; // name of the called symbol
    int line;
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

}

}
