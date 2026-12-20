#include "cuda_parser.h"
#include "../parser.h"
#include "call_decl_utils.h"
#include "declaration_collector.h"
#include "ts_parser_cache.h"
#include "../../utils/perf_metrics.h"

#include <cctype>
#include <cstring>
#include <string>

// Grammar entry point (CUDA is parsed with the C++ grammar; CUDA-specific
// attributes like __global__ appear as attribute_declaration children)
extern "C" {
extern const TSLanguage* tree_sitter_cpp(void);
}

namespace parser {

namespace {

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

// node_text / normalize / child_by_field / node_is_named / call-site reading
// come from call_decl_utils.h: the C, C++ and CUDA parsers share one
// implementation of every syntactic helper (PAR-02/PAR-03).
using parser::detail::bare_tail;
using parser::detail::call_arg_count;
using parser::detail::call_site;
using parser::detail::child_by_field;
using parser::detail::has_parse_error;
using parser::detail::CallSiteInfo;
using parser::detail::node_is_named;
using parser::detail::node_text;
using parser::detail::normalize;

// Detect CUDA qualifiers (__global__, __device__, __host__, __shared__) in the
// text preceding the function declarator.
std::string cuda_qualifier(const std::string& prefix) {
    if (prefix.find("__global__") != std::string::npos) return "kernel";
    if (prefix.find("__device__") != std::string::npos) return "device_function";
    if (prefix.find("__host__") != std::string::npos) return "host_function";
    if (prefix.find("__shared__") != std::string::npos) return "shared_variable";
    return "";
}

class CudaSymbolVisitor {
public:
    CudaSymbolVisitor(const std::string& source, FileMetadata& metadata)
        : source_(source), metadata_(metadata) {}

    void visit(TSNode node, const std::string& scope, bool in_class_body = false) {
        std::string type = ts_node_type(node);

        if (type == "namespace_definition") {
            TSNode name = child_by_field(node, "name");
            // PAR-03/docs/07 P2 minimal: anonymous namespaces spell a unique
            // <unnamed> marker instead of an empty name, so scope-based matching
            // never confuses two anon scopes (see cpp_parser.cpp for the rule).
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

        if (type == "class_specifier" || type == "struct_specifier") {
            TSNode name = child_by_field(node, "name");
            if (node_is_named(name)) {
                SymbolInfo sym;
                sym.name = node_text(name, source_);
                sym.symbol_type = (type == "class_specifier") ? "class" : "struct";
                sym.signature = normalize(node_text(node, source_));
                sym.start_line = ts_node_start_point(node).row + 1;
                sym.end_line = ts_node_end_point(node).row + 1;
                sym.scope = scope;
                sym.is_definition = node_is_named(child_by_field(node, "body"));
                // PAR-03: declared base list, same rule as cpp_parser.cpp:
                // error-guarded, syntax as written.
                if (!has_parse_error(node)) {
                    uint32_t child_count = ts_node_child_count(node);
                    for (uint32_t i = 0; i < child_count; ++i) {
                        TSNode child = ts_node_child(node, i);
                        if (!node_is_named(child)) continue;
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

                TSNode body = child_by_field(node, "body");
                if (node_is_named(body)) {
                    std::string child_scope = scope.empty() ? sym.name : scope + "::" + sym.name;
                    uint32_t count = ts_node_named_child_count(body);
                    for (uint32_t i = 0; i < count; ++i) {
                        visit(ts_node_named_child(body, i), child_scope, /*in_class_body=*/true);
                    }
                }
            }
            return;
        }

        if (type == "function_definition") {
            emit_function(node, scope, in_class_body);
            return;
        }

        if (type == "declaration") {
            // CUDA __global__ kernels sometimes parse as a declaration with an
            // attribute; classify by prefix text
            std::string text = normalize(node_text(node, source_));
            std::string qualifier = cuda_qualifier(text);
            if (!qualifier.empty() && qualifier != "shared_variable" && text.find('(') != std::string::npos) {
                SymbolInfo sym;
                sym.symbol_type = qualifier;
                sym.signature = text;
                // name: identifier before '('
                size_t paren = text.find('(');
                size_t end = paren;
                while (end > 0 && (text[end - 1] == ' ' || text[end - 1] == '*')) end--;
                size_t begin = end;
                while (begin > 0 && (isalnum(static_cast<unsigned char>(text[begin - 1])) || text[begin - 1] == '_')) begin--;
                sym.name = text.substr(begin, end - begin);
                sym.start_line = ts_node_start_point(node).row + 1;
                sym.end_line = ts_node_end_point(node).row + 1;
                sym.scope = scope;
                sym.is_definition = true;
                if (!sym.name.empty()) metadata_.symbols.push_back(sym);
                return;
            }
            return;
        }

        uint32_t count = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < count; ++i) {
            visit(ts_node_named_child(node, i), scope);
        }
    }

private:
    void emit_function(TSNode node, const std::string& scope, bool in_class_body) {
        TSNode declarator = child_by_field(node, "declarator");
        if (!node_is_named(declarator)) return;

        TSNode cur = declarator;
        while (node_is_named(cur)) {
            std::string t = ts_node_type(cur);
            if (t == "identifier" || t == "field_identifier" || t == "operator_name" ||
                t == "destructor_name" || t == "qualified_identifier") {
                break;
            }
            TSNode next = child_by_field(cur, "declarator");
            if (!node_is_named(next)) break;
            cur = next;
        }

        SymbolInfo sym;
        sym.name = node_text(cur, source_);
        if (sym.name.empty()) return;

        // Inspect the text before the declarator for CUDA qualifiers
        TSNode body = child_by_field(node, "body");
        uint32_t start = ts_node_start_byte(node);
        uint32_t decl_start = ts_node_start_byte(declarator);
        std::string prefix = source_.substr(start, decl_start - start);
        std::string qualifier = cuda_qualifier(prefix);

        sym.symbol_type = qualifier.empty() ? "function" : qualifier;
        uint32_t end = node_is_named(body) ? ts_node_start_byte(body) : ts_node_end_byte(node);
        sym.signature = normalize(source_.substr(start, end - start));
        sym.start_line = ts_node_start_point(node).row + 1;
        sym.end_line = ts_node_end_point(node).row + 1;
        sym.scope = scope;
        sym.is_definition = true;
        // PAR-03: declared parameter count (arity), same rule as cpp_parser.cpp.
        sym.arity = declared_parameter_count(declarator);
        metadata_.symbols.push_back(sym);

        // Symbol-level dependency edges: calls made inside this definition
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
            if (t == "variadic_parameter_declaration" || t == "variadic_parameter") return -1;
            if (ts_node_is_error(child) || ts_node_is_missing(child)) return -1;
            ++count;
        }
        return count;
    }

    int declared_parameter_count(TSNode declarator) {
        TSNode params = child_by_field(declarator, "parameters");
        if (!node_is_named(params)) return -1;
        return parameter_list_arity(params);
    }

    void collect_calls(TSNode node, const std::string& caller, bool in_member_body) {
        std::string t = ts_node_type(node);
        if (t == "function_definition") return; // inner function owns its calls
        // PAR-03: a lambda is an inner scope boundary too — its body's calls are
        // not attributed to the enclosing function (same rule as cpp_parser.cpp).
        if (t == "lambda_expression") return;
        // PAR-03/docs/07 P1-b minimal: no derived edge from an unparsable subtree.
        if (has_parse_error(node)) return;

        if (t == "call_expression") {
            TSNode fn = child_by_field(node, "function");
            CallSiteInfo site = call_site(fn, source_);
            // PAR-03: implicit-`this` member call — a direct callee spelled bare
            // inside a class member's body (same rule as cpp_parser.cpp).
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
        }

        uint32_t count = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < count; ++i) {
            collect_calls(ts_node_named_child(node, i), caller, in_member_body);
        }
    }

    const std::string& source_;
    FileMetadata& metadata_;
};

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

FileMetadata parse_cuda(const std::string& file_path, const std::string& content) {
    FileMetadata metadata;

    detail::fill_basic_metadata(metadata, file_path, content);
    metadata.language = "cuda";

    if (metadata.is_binary) {
        return metadata;
    }

    // Thread-local parser reuse (see ts_parser_cache.h).
    TSParser* parser = thread_parser(tree_sitter_cpp());
    if (!parser) return metadata; // ABI mismatch — degrade gracefully

    TsTree tree;
    {
        PERF_SCOPE("parser.ts_parse_string.cuda");
        PERF_VALUE("parser.ts_parse_string.cuda.bytes", content.size());
        tree.t = ts_parser_parse_string(parser, nullptr, content.c_str(), static_cast<uint32_t>(content.size()));
    }
    if (!tree.t) {
        return metadata; // parsing failure is isolated
    }

    TSNode root = ts_tree_root_node(tree.t);

    PERF_SCOPE("parser.symbol_visit.cuda");
    CudaSymbolVisitor visitor(content, metadata);
    uint32_t count = ts_node_named_child_count(root);
    for (uint32_t i = 0; i < count; ++i) {
        visitor.visit(ts_node_named_child(root, i), "");
    }

    // PAR-03: declarations through the SAME collector the C++ parser uses.
    {
        PERF_SCOPE("parser.collect_declarations.cuda");
        detail::collect_declarations(root, content, metadata);
    }

    extract_includes(root, content, metadata);

    return metadata;
}

FileMetadata parse_cuda(const std::string& file_path) {
    // Disk convenience wrapper: read once, then parse the snapshot. A read
    // failure yields the same minimal metadata as before (no crash).
    std::string content;
    if (!detail::read_file_content(file_path, content)) {
        FileMetadata metadata;
        metadata.path = file_path;
        metadata.language = "cuda";
        return metadata;
    }
    return parse_cuda(file_path, content);
}

}
