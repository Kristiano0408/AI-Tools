#include "call_decl_utils.h"

#include <cctype>
#include <cstring>
#include <string>

// PAR-02/PAR-03 shared syntactic helpers (see call_decl_utils.h). Implemented
// once here so cpp_parser and cuda_parser record identical facts through the
// same code path — two copies of a call-site reader is how parser drift starts.
namespace parser {
namespace detail {

namespace {

// PAR-03: every receiver-spelling node kind the C/C++ grammar produces for a
// member call's receiver. A named receiver (identifier / qualified name,
// including `ns::a::b`) is resolvable against recorded declarations; a
// subscripted/called/parenthesized one is display text only.
bool is_named_receiver_kind(const std::string& t) {
    return t == "identifier" || t == "qualified_identifier" ||
           t == "namespace_identifier" || t == "field_identifier" ||
           t == "template_function_id" || t == "template_type_identifier";
}

bool is_expression_receiver_kind(const std::string& t) {
    return t == "subscript_expression" || t == "call_expression" ||
           t == "parenthesized_expression" || t == "lambda_expression" ||
           t == "new_expression" || t == "field_expression";
}

} // namespace

std::string normalize(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool in_space = false;
    for (char c : s) {
        if (c == '\n' || c == '\r' || c == '\t' || c == ' ') {
            if (!out.empty() && !in_space) {
                out.push_back(' ');
                in_space = true;
            }
        } else {
            out.push_back(c);
            in_space = false;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string node_text(TSNode node, const std::string& source) {
    uint32_t start = ts_node_start_byte(node);
    uint32_t end = ts_node_end_byte(node);
    if (end <= start || end > source.size()) return "";
    return source.substr(start, end - start);
}

TSNode child_by_field(TSNode node, const char* field) {
    return ts_node_child_by_field_name(node, field, static_cast<uint32_t>(strlen(field)));
}

bool node_is_named(TSNode node) {
    if (ts_node_is_null(node)) return false;
    return ts_node_is_named(node);
}

std::string bare_tail(std::string s) {
    size_t p = s.rfind("::");
    if (p != std::string::npos) s = s.substr(p + 2);
    size_t lt = s.find('<');
    if (lt != std::string::npos) s = s.substr(0, lt);
    return s;
}

std::string last_segment(const std::string& s) {
    std::string seg = bare_tail(s);
    size_t d = seg.rfind('.');
    if (d != std::string::npos) seg = seg.substr(d + 1);
    return seg;
}

bool has_parse_error(TSNode node) {
    if (ts_node_is_null(node)) return false;
    // PAR-03 guard: an ERROR/MISSING descendant, or an EXTRA node tree-sitter
    // inserted where the source spells none, makes anything read from this
    // subtree suspect. Derived knowledge (a call edge, a declaration, a base
    // list) may only describe nodes the parser really saw.
    if (ts_node_is_extra(node)) return true;
    return ts_node_has_error(node);
}

int call_arg_count(TSNode call_node) {
    TSNode args = child_by_field(call_node, "arguments");
    if (!node_is_named(args)) return -1; // no argument list recorded: unknown arity
    int count = 0;
    uint32_t named = ts_node_named_child_count(args);
    for (uint32_t i = 0; i < named; ++i) {
        TSNode child = ts_node_named_child(args, i);
        const std::string t = ts_node_type(child);
        // PAR-03: a pack expansion (`...`, variadic macro arguments) or an ERROR
        // placeholder makes the written arity unknowable — -1, never a wrong number.
        if (t == "variadic_argument" || t == "expand_variadic_expression" ||
            ts_node_is_error(child) || ts_node_is_missing(child)) {
            return -1;
        }
        ++count;
    }
    return count;
}

CallSiteInfo call_site(TSNode fn, const std::string& source) {
    CallSiteInfo site;
    if (!node_is_named(fn)) return site;
    std::string ft = ts_node_type(fn);

    if (ft == "identifier" || ft == "qualified_identifier" || ft == "field_identifier" ||
        ft == "destructor_name" || ft == "operator_name" || ft == "template_function_id") {
        site.qualified = node_text(fn, source);
        site.bare = bare_tail(site.qualified);
        site.kind = "direct";
        return site;
    }

    if (ft == "field_expression") { // obj.method(...) / obj->method(...)
        TSNode attr = child_by_field(fn, "field");
        if (!node_is_named(attr)) return site;
        site.bare = bare_tail(node_text(attr, source));
        TSNode arg = child_by_field(fn, "argument");
        if (node_is_named(arg)) {
            const std::string arg_type = ts_node_type(arg);
            if (arg_type == "this") {
                site.receiver = "this";
                site.receiver_kind = "this";
            } else if (is_named_receiver_kind(arg_type)) {
                site.receiver = normalize(node_text(arg, source));
                site.receiver_kind = "named";
            } else if (is_expression_receiver_kind(arg_type)) {
                // PAR-03: the text rides along for display (" via vec[i]"); it is
                // never a resolution input — an indirect receiver stays unresolved.
                site.receiver = normalize(node_text(arg, source));
                site.receiver_kind = "expression";
            } else {
                site.receiver = normalize(node_text(arg, source));
                site.receiver_kind = "expression"; // unknown shape: assume the weaker kind
            }
        }
        site.qualified = site.receiver.empty() || site.bare.empty()
                            ? node_text(fn, source)
                            : site.receiver + "." + site.bare;
        site.kind = "method";
        return site;
    }

    if (ft == "subscript_expression") { // vec[i].method(...) — C++ parses the call as subscripted
        TSNode arg = child_by_field(fn, "argument");
        if (node_is_named(arg)) {
            const std::string arg_type = ts_node_type(arg);
            site.receiver_kind = is_named_receiver_kind(arg_type) ? "named" : "expression";
            site.receiver = normalize(node_text(arg, source));
        }
        TSNode indices = child_by_field(fn, "indices");
        if (node_is_named(indices)) {
            uint32_t named = ts_node_named_child_count(indices);
            for (uint32_t i = 0; i < named; ++i) {
                TSNode member = ts_node_named_child(indices, i);
                if (std::string(ts_node_type(member)) == "field_expression") {
                    TSNode field = child_by_field(member, "field");
                    if (node_is_named(field)) site.bare = bare_tail(node_text(field, source));
                    break;
                }
            }
        }
        if (site.bare.empty()) return site; // subscripted call with no member tail: nothing recorded
        site.qualified = site.receiver.empty() ? site.bare : site.receiver + "." + site.bare;
        site.kind = "method";
        return site;
    }

    if (ft == "template_method") { // obj.method<Args>(...)
        TSNode name = child_by_field(fn, "name");
        if (node_is_named(name)) site.bare = bare_tail(node_text(name, source));
        TSNode parent = ts_node_parent(fn);
        if (!ts_node_is_null(parent) && std::string(ts_node_type(parent)) == "field_expression") {
            TSNode arg = child_by_field(parent, "argument");
            if (node_is_named(arg)) {
                const std::string arg_type = ts_node_type(arg);
                if (arg_type == "this") {
                    site.receiver = "this";
                    site.receiver_kind = "this";
                } else if (is_named_receiver_kind(arg_type)) {
                    site.receiver = normalize(node_text(arg, source));
                    site.receiver_kind = "named";
                } else {
                    site.receiver = normalize(node_text(arg, source));
                    site.receiver_kind = "expression";
                }
            }
        }
        site.qualified = site.bare + "<>"; // template arguments are not recorded as text
        site.kind = site.bare.empty() ? "" : "method";
        return site;
    }

    return site;
}

std::string declarator_type_text(TSNode node, const std::string& source) {
    uint32_t count = ts_node_child_count(node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_child(node, i);
        if (!node_is_named(child)) continue; // skip type_qualifier/storage_class_specifier keywords
        const std::string t = ts_node_type(child);
        const bool declarator_like =
            t == "declarator" || t == "init_declarator" || t == "function_declarator" ||
            t == "pointer_declarator" || t == "reference_declarator" || t == "array_declarator" ||
            t == "parenthesized_declarator" || t == "attributed_declarator" ||
            t == "identifier" || t == "field_identifier" || t == "destructor_name" ||
            t == "operator_name" || t == "qualified_identifier" ||
            t == "operator_cast" || t == "template_function_id";
        if (!declarator_like) continue;
        uint32_t start = ts_node_start_byte(node);
        uint32_t end = ts_node_start_byte(child);
        if (ts_node_is_missing(child)) {
            // The declarator is MISSING: the declaration text ends at the node's
            // own end, and the caller must not trust a type read from a broken
            // declaration (the parser guards those subtrees separately).
            end = ts_node_end_byte(node);
        }
        if (end <= start || end > source.size()) return "";
        return normalize(source.substr(start, end - start));
    }
    return "";
}

std::string initializer_new_type(TSNode decl_node, const std::string& source) {
    // PAR-03: `Widget w = new Widget();` / `Widget* p = new Widget[4];` — the
    // resolver may treat the new'd type as what this name holds (state
    // resolved_via_declaration_initializer). Only a direct new_expression child
    // of the initialized value counts; anything deeper is not this declaration's
    // initializer.
    uint32_t count = ts_node_child_count(decl_node);
    for (uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_child(decl_node, i);
        if (!node_is_named(child)) continue;
        const std::string ct = ts_node_type(child);
        TSNode value = child_by_field(child, "value");
        if (!node_is_named(value) &&
            (ct == "argument_list" || ct == "expression" || ct == "initializer_list")) {
            value = child;
        }
        if (!node_is_named(value)) continue;
        const std::string value_type = ts_node_type(value);
        bool is_new = (value_type == "new_expression");
        if (!is_new && value_type == "parenthesized_expression") {
            uint32_t inner = ts_node_named_child_count(value);
            for (uint32_t k = 0; k < inner; ++k) {
                TSNode in = ts_node_named_child(value, k);
                if (std::string(ts_node_type(in)) == "new_expression") { is_new = true; break; }
            }
        }
        if (!is_new) continue;
        TSNode type = child_by_field(value, "type");
        if (!node_is_named(type)) continue;
        std::string t = normalize(node_text(type, source));
        // PAR-03: `new T` where T is spelled with a template argument list — the
        // resolver does not resolve through template arguments (documented gap).
        if (t.find('<') != std::string::npos) continue;
        return t;
    }
    return "";
}

} // namespace detail
} // namespace parser
