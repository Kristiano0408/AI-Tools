#include "declaration_collector.h"
#include "call_decl_utils.h"

#include <tree_sitter/api.h>

#include <string>
#include <vector>

namespace parser {
namespace detail {

namespace {

// The kinds of a declarator chain that name a declared object. A declaration's
// NAME is the identifier at the bottom of its declarator chain — same walk
// emit_function uses for a function's name, applied to variable declarators.
bool names_declaration(const std::string& t) {
    return t == "identifier" || t == "field_identifier" ||
           t == "qualified_identifier" || t == "destructor_name";
}

} // namespace

void collect_declarations(TSNode root, const std::string& source, FileMetadata& metadata) {
    // Implemented as an explicit stack to keep one traversal for every shape
    // (translation unit, function bodies, class bodies, parameter lists).
    struct Frame {
        TSNode node;
        std::string scope;   // enclosing symbol's qualified spelling ("" = file level)
        bool in_body;        // inside a function body: locals are "local"
        bool in_class;       // inside a class/struct/union body: members are "field"
    };

    std::vector<Frame> stack;
    uint32_t top = ts_node_named_child_count(root);
    for (uint32_t i = 0; i < top; ++i) stack.push_back({ts_node_named_child(root, i), "", false, false});

    while (!stack.empty()) {
        Frame frame = stack.back();
        stack.pop_back();
        TSNode node = frame.node;
        if (ts_node_is_null(node)) continue;
        const std::string t = ts_node_type(node);

        // PAR-03 guard: nothing below is trustworthy when the parser could not
        // parse it (docs/07 P1-b minimal form).
        if (has_parse_error(node)) continue;

        if (t == "function_definition") {
            // The enclosing scope of this body is the function's own qualified
            // spelling — exactly what SymbolDependency.caller records, so a
            // declaration and a call site agree on one scope vocabulary.
            TSNode declarator = child_by_field(node, "declarator");
            std::string name;
            TSNode cur = declarator;
            while (node_is_named(cur)) {
                const std::string dt = ts_node_type(cur);
                if (dt == "identifier" || dt == "field_identifier" || dt == "operator_name" ||
                    dt == "destructor_name" || dt == "qualified_identifier" ||
                    dt == "template_function_id") {
                    name = node_text(cur, source);
                    break;
                }
                TSNode next = child_by_field(cur, "declarator");
                if (!node_is_named(next)) break;
                cur = next;
            }
            std::string body_scope = frame.scope;
            if (!name.empty()) {
                body_scope = frame.scope.empty() ? name : frame.scope + "::" + name;
            }
            // Parameters belong to the function's scope (kind "parameter").
            TSNode params = child_by_field(declarator, "parameters");
            if (node_is_named(params)) {
                uint32_t pc = ts_node_named_child_count(params);
                for (uint32_t i = 0; i < pc; ++i) {
                    TSNode p = ts_node_named_child(params, i);
                    const std::string pt = ts_node_type(p);
                    if (pt != "parameter_declaration" && pt != "optional_parameter_declaration") continue;
                    if (has_parse_error(p)) continue;
                    TSNode pdecl = child_by_field(p, "declarator");
                    if (!node_is_named(pdecl)) continue; // unnamed/abstract parameter: nothing declared
                    std::string type_text = declarator_type_text(p, source);
                    std::vector<std::string> names;
                    std::vector<TSNode> pending;
                    pending.push_back(pdecl);
                    while (!pending.empty()) {
                        TSNode d = pending.back();
                        pending.pop_back();
                        const std::string dt = ts_node_type(d);
                        if (names_declaration(dt)) { names.push_back(node_text(d, source)); continue; }
                        uint32_t dc = ts_node_child_count(d);
                        for (uint32_t k = 0; k < dc; ++k) {
                            TSNode c = ts_node_child(d, k);
                            if (node_is_named(c)) pending.push_back(c);
                        }
                    }
                    for (const auto& n : names) {
                        DeclarationInfo decl;
                        decl.name = n;
                        decl.declared_type = type_text;
                        decl.kind = "parameter";
                        decl.scope = body_scope;
                        decl.start_line = ts_node_start_point(p).row + 1;
                        decl.end_line = ts_node_end_point(p).row + 1;
                        metadata.declarations.push_back(decl);
                    }
                }
            }
            TSNode body = child_by_field(node, "body");
            if (node_is_named(body)) {
                uint32_t bc = ts_node_named_child_count(body);
                for (uint32_t i = 0; i < bc; ++i) {
                    stack.push_back({ts_node_named_child(body, i), body_scope, true, false});
                }
            }
            continue;
        }

        if (t == "class_specifier" || t == "struct_specifier" || t == "union_specifier") {
            TSNode name = child_by_field(node, "name");
            std::string class_scope = frame.scope;
            if (node_is_named(name)) {
                std::string n = node_text(name, source);
                class_scope = frame.scope.empty() ? n : frame.scope + "::" + n;
            }
            TSNode body = child_by_field(node, "body");
            if (node_is_named(body)) {
                uint32_t bc = ts_node_named_child_count(body);
                for (uint32_t i = 0; i < bc; ++i) {
                    stack.push_back({ts_node_named_child(body, i), class_scope, false, true});
                }
            }
            continue;
        }

        if (t == "namespace_definition") {
            // PAR-03/docs/07 P2: an anonymous namespace's scope spelling must be
            // identity-unique. `::` alone collides with the global scope in every
            // match, so its members spell their scope as `::<unnamed>::`.
            TSNode name = child_by_field(node, "name");
            std::string ns_name;
            if (node_is_named(name)) {
                ns_name = node_text(name, source);
            } else {
                // Anonymous: tree-sitter-cpp has no name field. Uniquify so
                // scope-based matching cannot confuse two different anon scopes.
                ns_name = "<unnamed>";
            }
            std::string child_scope = frame.scope.empty() ? ns_name : frame.scope + "::" + ns_name;
            uint32_t count = ts_node_named_child_count(node);
            for (uint32_t i = 0; i < count; ++i) {
                stack.push_back({ts_node_named_child(node, i), child_scope, frame.in_body, frame.in_class});
            }
            continue;
        }

        if (t == "declaration" || t == "field_declaration") {
            const bool field = (t == "field_declaration");
            std::string text = normalize(node_text(node, source));
            // typedef / using: recorded as an alias fact — what it renames is
            // kept, following the alias is deliberately not attempted (PAR-03 gap).
            if (text.rfind("typedef ", 0) == 0 || text.rfind("using ", 0) == 0) {
                DeclarationInfo decl;
                decl.kind = "alias";
                size_t cut = text.find('=');
                if (cut == std::string::npos) cut = text.find(';');
                if (cut != std::string::npos) {
                    size_t end = cut;
                    while (end > 0 && text[end - 1] == ' ') end--;
                    size_t begin = end;
                    while (begin > 0 && (std::isalnum(static_cast<unsigned char>(text[begin - 1])) ||
                                         text[begin - 1] == '_')) {
                        begin--;
                    }
                    decl.name = text.substr(begin, end - begin);
                }
                if (!decl.name.empty()) {
                    decl.declared_type = "alias";
                    decl.alias_to = text;
                    decl.scope = frame.scope;
                    decl.start_line = ts_node_start_point(node).row + 1;
                    decl.end_line = ts_node_end_point(node).row + 1;
                    metadata.declarations.push_back(decl);
                }
                continue;
            }

            std::string type_text = declarator_type_text(node, source);
            std::string init_type = initializer_new_type(node, source);
            const std::string kind = field ? "field" : (frame.in_class ? "field" : (frame.in_body ? "local" : "global"));

            uint32_t count = ts_node_child_count(node);
            for (uint32_t i = 0; i < count; ++i) {
                TSNode child = ts_node_child(node, i);
                if (!node_is_named(child)) continue;
                const std::string ct = ts_node_type(child);
                if (ct == "declarator" || ct == "init_declarator") {
                    std::vector<TSNode> pending;
                    pending.push_back(child);
                    while (!pending.empty()) {
                        TSNode d = pending.back();
                        pending.pop_back();
                        const std::string dt = ts_node_type(d);
                        if (names_declaration(dt)) {
                            DeclarationInfo decl;
                            decl.name = node_text(d, source);
                            decl.declared_type = type_text;
                            decl.kind = kind;
                            decl.scope = frame.scope;
                            decl.start_line = ts_node_start_point(node).row + 1;
                            decl.end_line = ts_node_end_point(node).row + 1;
                            // PAR-03: `Foo o;` — the declared type IS the value in
                            // hand. `T o;` (template/typedef spelling) must not be
                            // guessed as a class: initializer_type stays empty and
                            // the resolver leaves any call on it unresolved.
                            decl.initializer_type = init_type;
                            metadata.declarations.push_back(decl);
                            continue;
                        }
                        uint32_t dc = ts_node_child_count(d);
                        for (uint32_t k = 0; k < dc; ++k) {
                            TSNode c = ts_node_child(d, k);
                            if (node_is_named(c)) pending.push_back(c);
                        }
                    }
                }
            }
            // A function pointer declaration (`void (*fp)();`) also has a
            // declarator tree; when no name was found the type text itself is
            // what names it — nothing else to record, and the resolver reads
            // '(' in the recorded type as the indirect-call signal.
            continue;
        }

        // Default: recurse into named children (compound_statement bodies,
        // control statements, template_declaration, linkage_specifier, ...).
        uint32_t count = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < count; ++i) {
            stack.push_back({ts_node_named_child(node, i), frame.scope, frame.in_body, frame.in_class});
        }
    }
}

} // namespace detail
} // namespace parser
