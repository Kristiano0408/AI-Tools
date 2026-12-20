#include "cpp_parser.h"
#include "../parser.h"
#include "call_decl_utils.h"
#include "declaration_collector.h"
#include "ts_parser_cache.h"
#include "../../utils/perf_metrics.h"

#include <tree_sitter/api.h>

#include <cctype>
#include <cstring>
#include <string>

// Grammar entry points (provided by tree-sitter-c / tree-sitter-cpp)
extern "C" {
extern const TSLanguage* tree_sitter_c(void);
extern const TSLanguage* tree_sitter_cpp(void);
}

namespace parser {

namespace {

// ---- small RAII wrappers around the tree-sitter C API ----

struct TsParser {
    TSParser* p = nullptr;
    TsParser() : p(ts_parser_new()) {}
    ~TsParser() { if (p) ts_parser_delete(p); }
    TsParser(const TsParser&) = delete;
    TsParser& operator=(const TsParser&) = delete;
};

struct TsTree {
    TSTree* t = nullptr;
    TsTree() = default;
    explicit TsTree(TSTree* tree) : t(tree) {}
    ~TsTree() { if (t) ts_tree_delete(t); }
    TsTree(const TsTree&) = delete;
    TsTree& operator=(const TsTree&) = delete;
};

// node_text / normalize / child_by_field / node_is_named come from
// call_decl_utils.h: the C, C++ and CUDA parsers share one implementation of
// every syntactic helper, so a fix to call-site or declaration reading lands
// in exactly one place (PAR-02/PAR-03).
using parser::detail::bare_tail;
using parser::detail::call_arg_count;
using parser::detail::call_site;
using parser::detail::child_by_field;
using parser::detail::has_parse_error;
using parser::detail::CallSiteInfo;
using parser::detail::node_is_named;
using parser::detail::node_text;
using parser::detail::normalize;

// ---- C/C++ symbol extraction ----

class CppSymbolVisitor {
public:
    CppSymbolVisitor(const std::string& source, FileMetadata& metadata, bool is_cpp)
        : source_(source), metadata_(metadata), is_cpp_(is_cpp) {}

    void visit(TSNode node, const std::string& scope, bool in_class_body = false) {
        std::string type = ts_node_type(node);

        if (is_cpp_ && type == "namespace_definition") {
            TSNode name = child_by_field(node, "name");
            // PAR-03/docs/07 P2 minimal: an anonymous namespace has no name field.
            // Spelling its scope as `::` collides with the global scope in every
            // match ("summary_store::::Probe"), so scope-based matching cannot
            // trust it. A unique <unnamed> marker keeps anon members addressable
            // by identity without pretending to know their real name.
            std::string ns_name = node_is_named(name) ? node_text(name, source_) : "<unnamed>";
            SymbolInfo sym;
            sym.name = ns_name;
            sym.symbol_type = "namespace";
            sym.signature = "namespace " + ns_name;
            sym.start_line = ts_node_start_point(node).row + 1;
            sym.end_line = ts_node_end_point(node).row + 1;
            sym.scope = scope;
            sym.is_definition = true;
            metadata_.symbols.push_back(sym);

            std::string child_scope = scope.empty() ? ns_name : scope + "::" + ns_name;
            uint32_t count = ts_node_named_child_count(node);
            for (uint32_t i = 0; i < count; ++i) {
                visit(ts_node_named_child(node, i), child_scope);
            }
            return;
        }

        if (type == "class_specifier" || type == "struct_specifier" || type == "union_specifier") {
            emit_type(node, type, scope);
            // Recurse into the body to collect member functions/fields
            TSNode body = child_by_field(node, "body");
            if (node_is_named(body)) {
                std::string child_scope = qualified(scope, node);
                uint32_t count = ts_node_named_child_count(body);
                for (uint32_t i = 0; i < count; ++i) {
                    visit(ts_node_named_child(body, i), child_scope, /*in_class_body=*/true);
                }
            }
            return;
        }

        if (type == "enum_specifier") {
            SymbolInfo sym;
            TSNode name = child_by_field(node, "name");
            sym.name = node_is_named(name) ? node_text(name, source_) : "";
            sym.symbol_type = "enum";
            sym.signature = normalize(node_text(node, source_));
            sym.start_line = ts_node_start_point(node).row + 1;
            sym.end_line = ts_node_end_point(node).row + 1;
            sym.scope = scope;
            sym.is_definition = true;
            metadata_.symbols.push_back(sym);
            return;
        }

        if (type == "function_definition") {
            // A definition inside a class body is a member: its bare callees are
            // implicit-`this` calls. A definition at namespace/file level is not.
            emit_function(node, scope, in_class_body);
            return;
        }

        if (type == "declaration") {
            // PAR-03/docs/07 P1-b minimal: a declaration tree-sitter could not
            // fully parse yields no symbols at all — a name read from an
            // ERROR/MISSING subtree is the bogus-symbol class docs/07 reports,
            // and it would seed searches, summaries and the resolver.
            if (has_parse_error(node)) return;
            emit_declaration(node, scope);
            return;
        }

        if (is_cpp_ && (type == "field_declaration" || type == "function_declaration" ||
                        type == "prototype_function_declaration")) {
            if (has_parse_error(node)) return;
            emit_declaration(node, scope);
            return;
        }

        if (is_cpp_ && type == "template_declaration") {
            // Descend into the templated declaration
            uint32_t count = ts_node_named_child_count(node);
            for (uint32_t i = 0; i < count; ++i) {
                visit(ts_node_named_child(node, i), scope);
            }
            return;
        }

        // Default: recurse into named children
        uint32_t count = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < count; ++i) {
            visit(ts_node_named_child(node, i), scope);
        }
    }

private:
    std::string qualified(const std::string& scope, TSNode type_node) {
        TSNode name = child_by_field(type_node, "name");
        if (!node_is_named(name)) return scope;
        std::string n = node_text(name, source_);
        return scope.empty() ? n : scope + "::" + n;
    }

    void emit_type(TSNode node, const std::string& ts_type, const std::string& scope) {
        TSNode name = child_by_field(node, "name");
        if (!node_is_named(name)) return; // anonymous struct/union
        SymbolInfo sym;
        sym.name = node_text(name, source_);
        sym.symbol_type = (ts_type == "class_specifier") ? "class" : (ts_type == "union_specifier") ? "union" : "struct";
        sym.signature = normalize(node_text(node, source_));
        sym.start_line = ts_node_start_point(node).row + 1;
        sym.end_line = ts_node_end_point(node).row + 1;
        sym.scope = scope;
        sym.is_definition = node_is_named(child_by_field(node, "body"));
        // PAR-03: the declared base list (C++ only; the C grammar has no
        // base_class_clause). Syntax as written, error-guarded: a base clause in
        // a subtree tree-sitter could not parse records NO bases — an empty
        // list from a broken read is indistinguishable from 'no bases', and the
        // resolver must never walk a hierarchy it cannot trust.
        if (is_cpp_ && !has_parse_error(node)) {
            uint32_t count = ts_node_child_count(node);
            for (uint32_t i = 0; i < count; ++i) {
                TSNode child = ts_node_child(node, i);
                if (!node_is_named(child)) continue; // skip 'class'/'struct' keyword and declarator
                if (std::string(ts_node_type(child)) != "base_class_clause") continue;
                uint32_t named = ts_node_named_child_count(child);
                for (uint32_t k = 0; k < named; ++k) {
                    TSNode base = ts_node_named_child(child, k);
                    const std::string bt = ts_node_type(base);
                    if (bt == "type_identifier" || bt == "qualified_identifier" ||
                        bt == "template_type") {
                        sym.base_types.push_back(normalize(node_text(base, source_)));
                    }
                }
            }
        }
        metadata_.symbols.push_back(sym);
    }

    void emit_function(TSNode node, const std::string& scope, bool in_class_body) {
        TSNode declarator = child_by_field(node, "declarator");
        if (!node_is_named(declarator)) return;

        // Walk through pointer/reference/function declarators down to the identifier
        TSNode cur = declarator;
        while (node_is_named(cur)) {
            std::string t = ts_node_type(cur);
            if (t == "identifier" || t == "field_identifier" || t == "operator_name" ||
                t == "destructor_name" || t == "qualified_identifier" || t == "template_function_id") {
                break;
            }
            TSNode next = child_by_field(cur, "declarator");
            if (!node_is_named(next)) break;
            cur = next;
        }

        SymbolInfo sym;
        sym.name = node_text(cur, source_);
        if (sym.name.empty()) return;
        sym.symbol_type = "function";
        sym.signature = normalize(function_signature(node));
        sym.start_line = ts_node_start_point(node).row + 1;
        sym.end_line = ts_node_end_point(node).row + 1;
        sym.scope = scope;
        sym.is_definition = true;
        // PAR-03: the declared parameter count of this function (arity), read
        // from its parameter_list. -1 when a variadic `...` makes it unknowable.
        // This is what lets a query narrow same-name candidates by written
        // arity; selection by argument TYPE stays out of scope.
        sym.arity = declared_parameter_count(declarator);
        metadata_.symbols.push_back(sym);

        // Symbol-level dependency edges: calls made inside this definition.
        // Nested definitions are attributed to the inner function instead.
        TSNode body = child_by_field(node, "body");
        if (node_is_named(body)) {
            std::string caller = scope.empty() ? sym.name : scope + "::" + sym.name;
            collect_calls(body, caller, /*in_member_body=*/in_class_body);
        }
    }

    static int parameter_list_arity(TSNode params) {
        int count = 0;
        uint32_t named = ts_node_named_child_count(params);
        for (uint32_t i = 0; i < named; ++i) {
            TSNode child = ts_node_named_child(params, i);
            const std::string t = ts_node_type(child);
            // PAR-03: a variadic parameter makes the declared arity unknowable.
            if (t == "variadic_parameter_declaration" || t == "variadic_parameter") return -1;
            if (ts_node_is_error(child) || ts_node_is_missing(child)) return -1;
            ++count;
        }
        return count;
    }

    int declared_parameter_count(TSNode declarator) {
        TSNode params = child_by_field(declarator, "parameters");
        if (!node_is_named(params)) return -1; // no recorded parameter list: unknown
        return parameter_list_arity(params);
    }

    // PAR-02 (syntactic step): capture the call as written plus the receiver
    // when present, so two calls sharing a bare tail ("objectA.execute" vs
    // "objectB.execute") stay distinguishable. PAR-03 adds the written arity
    // and the KIND of the receiver. Still no type analysis: everything below
    // is Tree-sitter node structure, and what it records only becomes a claim
    // through call_resolver's ladder — never here.
    void collect_calls(TSNode node, const std::string& caller, bool in_member_body) {
        std::string t = ts_node_type(node);

        if (t == "function_definition") return; // inner function owns its calls
        // PAR-03: a lambda is an inner scope boundary too. Before this, a
        // lambda body's calls fell into the default recursion and were
        // attributed to the enclosing function — wrong caller attribution.
        // The lambda body records no edges (no caller identity is claimed for
        // it); its captures/callee position are still read as receiver text.
        if (t == "lambda_expression") return;

        // PAR-03/docs/07 P1-b minimal: never derive a call edge from a subtree
        // the parser could not parse. A bogus edge would seed the resolver.
        if (has_parse_error(node)) return;

        if (t == "call_expression") {
            TSNode fn = child_by_field(node, "function");
            CallSiteInfo site = call_site(fn, source_);
            // PAR-03: an implicit-`this` member call — `run()` spelled bare
            // inside a member function body. The grammar gives no `this` node;
            // the fact is the position: a direct callee inside a class member's
            // body. Recorded as receiver_kind "this" so the resolver can read
            // it as <enclosing scope>::<callee> instead of guessing.
            if (site.kind == "direct" && in_member_body && site.receiver.empty() &&
                site.qualified.find("::") == std::string::npos) {
                site.receiver = "this";
                site.receiver_kind = "this";
            }
            if (!site.bare.empty()) {
                SymbolDependency dep;
                dep.caller = caller;
                dep.callee = site.bare;
                dep.callee_qualified = site.qualified;
                dep.receiver = site.receiver;
                dep.call_kind = site.kind;
                dep.line = ts_node_start_point(node).row + 1;
                dep.arg_count = call_arg_count(node);
                dep.receiver_kind = site.receiver_kind;
                metadata_.symbol_deps.push_back(dep);
            }
            // fall through to also capture nested calls in the arguments
        }

        uint32_t count = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < count; ++i) {
            collect_calls(ts_node_named_child(node, i), caller, in_member_body);
        }
    }

    std::string function_signature(TSNode func_node) {
        // Return type + declarator up to (but excluding) the body
        TSNode body = child_by_field(func_node, "body");
        uint32_t start = ts_node_start_byte(func_node);
        uint32_t end = node_is_named(body) ? ts_node_start_byte(body) : ts_node_end_byte(func_node);
        return source_.substr(start, end - start);
    }

    void emit_declaration(TSNode node, const std::string& scope) {
        std::string text = normalize(node_text(node, source_));
        if (text.empty()) return;

        // Function prototype declaration: contains '(' and ends with ';'
        bool is_function_decl = text.find('(') != std::string::npos && text.back() == ';';
        if (is_function_decl) {
            size_t paren = text.find('(');
            size_t end = paren;
            while (end > 0 && (text[end - 1] == ' ' || text[end - 1] == '*')) end--;
            size_t begin = end;
            while (begin > 0 && (isalnum(static_cast<unsigned char>(text[begin - 1])) || text[begin - 1] == '_')) begin--;
            if (begin < end) {
                SymbolInfo sym;
                sym.name = text.substr(begin, end - begin);
                sym.symbol_type = "function";
                sym.signature = text;
                sym.start_line = ts_node_start_point(node).row + 1;
                sym.end_line = ts_node_end_point(node).row + 1;
                sym.scope = scope;
                sym.is_declaration = true;
                // PAR-03: declared arity of a prototype, from its parameter_list
                // node when the grammar produced one. A K&R C declarator without
                // a parameter list records -1 (unknown), never an invented 0.
                TSNode params = child_by_field(node, "parameters");
                if (!node_is_named(params)) {
                    uint32_t child_count = ts_node_child_count(node);
                    for (uint32_t c = 0; c < child_count; ++c) {
                        TSNode ch = ts_node_child(node, c);
                        if (node_is_named(ch) && std::string(ts_node_type(ch)) == "parameter_list") {
                            params = ch;
                            break;
                        }
                    }
                }
                sym.arity = node_is_named(params) ? parameter_list_arity(params) : -1;
                metadata_.symbols.push_back(sym);
            }
            return;
        }

        // typedef / using declaration
        bool is_typedef = text.rfind("typedef ", 0) == 0;
        bool is_using = text.rfind("using ", 0) == 0;
        if (is_typedef || is_using) {
            SymbolInfo sym;
            sym.symbol_type = is_typedef ? "typedef" : "using";
            sym.signature = text;
            // Best-effort name: last identifier before '=' or ';'
            size_t cut = text.find('=');
            if (cut == std::string::npos) cut = text.find(';');
            if (cut != std::string::npos) {
                size_t end = cut;
                while (end > 0 && text[end - 1] == ' ') end--;
                size_t begin = end;
                while (begin > 0 && (isalnum(static_cast<unsigned char>(text[begin - 1])) || text[begin - 1] == '_')) begin--;
                sym.name = text.substr(begin, end - begin);
            }
            sym.start_line = ts_node_start_point(node).row + 1;
            sym.end_line = ts_node_end_point(node).row + 1;
            sym.scope = scope;
            sym.is_definition = true;
            if (!sym.name.empty()) metadata_.symbols.push_back(sym);
            return;
        }

        // Plain variable declaration: collect declarator identifiers
        uint32_t count = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < count; ++i) {
            TSNode child = ts_node_named_child(node, i);
            std::string ct = ts_node_type(child);
            if (ct == "init_declarator" || ct == "declarator") {
                collect_identifiers(child, text, scope, node);
            }
        }
    }

    void collect_identifiers(TSNode node, const std::string& signature, const std::string& scope, TSNode decl_node) {
        std::string t = ts_node_type(node);
        if (t == "identifier") {
            SymbolInfo sym;
            sym.name = node_text(node, source_);
            sym.symbol_type = "variable";
            sym.signature = signature;
            sym.start_line = ts_node_start_point(decl_node).row + 1;
            sym.end_line = ts_node_end_point(decl_node).row + 1;
            sym.scope = scope;
            sym.is_definition = true;
            metadata_.symbols.push_back(sym);
            return;
        }
        uint32_t count = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < count; ++i) {
            collect_identifiers(ts_node_named_child(node, i), signature, scope, decl_node);
        }
    }

    const std::string& source_;
    FileMetadata& metadata_;
    bool is_cpp_;
};

// ---- dependency extraction ----

void extract_includes(TSNode node, const std::string& source, FileMetadata& metadata) {
    std::string t = ts_node_type(node);
    if (t == "preproc_include") {
        TSNode path = child_by_field(node, "path");
        if (node_is_named(path)) {
            std::string dep = node_text(path, source);
            if (!dep.empty() && (dep.front() == '"' || dep.front() == '<')) dep.erase(dep.begin());
            if (!dep.empty() && (dep.back() == '"' || dep.back() == '>')) dep.pop_back();
            if (!dep.empty()) metadata.dependencies.push_back(dep);
        }
        return;
    }
    uint32_t count = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        extract_includes(ts_node_named_child(node, i), source, metadata);
    }
}

} // anonymous namespace

FileMetadata parse_cpp(const std::string& file_path, const std::string& content) {
    FileMetadata metadata;

    detail::fill_basic_metadata(metadata, file_path, content);

    // tree-sitter-c for .c files, tree-sitter-cpp for C++ files
    std::string ext = file_path.substr(file_path.rfind('.') + 1);
    bool is_c = (ext == "c");
    metadata.language = is_c ? "c" : "cpp";

    if (metadata.is_binary) {
        return metadata;
    }

    const TSLanguage* language = is_c ? tree_sitter_c() : tree_sitter_cpp();

    // One parser per thread per language, reused across files: creating and
    // destroying a TSParser for every file was the dominant setup cost once
    // the per-file traffic was parallelized (worker_pool).
    TSParser* parser = thread_parser(language);
    if (!parser) return metadata; // ABI mismatch — degrade gracefully

    TsTree tree;
    {
        PERF_SCOPE("parser.ts_parse_string.cpp");
        PERF_VALUE("parser.ts_parse_string.cpp.bytes", content.size());
        tree.t = ts_parser_parse_string(parser, nullptr, content.c_str(), static_cast<uint32_t>(content.size()));
    }
    if (!tree.t) {
        return metadata; // parsing failure is isolated
    }

    TSNode root = ts_tree_root_node(tree.t);

    // Symbols
    PERF_SCOPE("parser.symbol_visit.cpp");
    CppSymbolVisitor visitor(content, metadata, !is_c);
    uint32_t count = ts_node_named_child_count(root);
    for (uint32_t i = 0; i < count; ++i) {
        visitor.visit(ts_node_named_child(root, i), "");
    }

    // PAR-03: declared names with their types (locals, parameters, fields,
    // globals, aliases) come from a dedicated pass over the same tree, shared
    // verbatim with the CUDA parser (declaration_collector.cpp): one
    // implementation of declaration reading for both C++-family grammars.
    {
        PERF_SCOPE("parser.collect_declarations.cpp");
        detail::collect_declarations(root, content, metadata);
    }

    // Dependencies (#include)
    extract_includes(root, content, metadata);

    return metadata;
}

FileMetadata parse_cpp(const std::string& file_path) {
    // Disk convenience wrapper: read once, then parse the snapshot. A read
    // failure yields the same minimal metadata as before (no crash).
    std::string content;
    if (!detail::read_file_content(file_path, content)) {
        FileMetadata metadata;
        metadata.path = file_path;
        metadata.language = "cpp";
        return metadata;
    }
    return parse_cpp(file_path, content);
}

}
