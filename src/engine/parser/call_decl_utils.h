#pragma once

#include "../parser.h"

#include <tree_sitter/api.h>

#include <string>
#include <vector>

// PAR-02/PAR-03: the syntactic facts a C-family parser records at a call site,
// plus the shared helpers both cpp_parser and cuda_parser use to capture them.
// Everything here is pure syntax (Tree-sitter node structure): no type
// analysis, no semantic claim. What these helpers record becomes resolvable
// only through query_call_graph (src/engine/call_resolver.h), never here.
namespace parser {
namespace detail {

// What a call site tells us syntactically (see SymbolDependency in parser.h).
struct CallSiteInfo {
    std::string bare;            // matching tail of the callee
    std::string qualified;       // callee spelled as written at the call site
    std::string receiver;        // receiver expression for member calls; "" for direct calls
    std::string kind;            // "direct" | "method"
    std::string receiver_kind;   // "named" | "this" | "expression" | "" (no receiver)
    int arg_count = -1;          // written argument count; -1 = unregistered/variadic
};

// Collapse whitespace/newlines into a single line (signatures are often multi-line).
std::string normalize(const std::string& s);

// Read raw node text.
std::string node_text(TSNode node, const std::string& source);

TSNode child_by_field(TSNode node, const char* field);

// ts_node_child_by_field_name returns a null node when the field is absent;
// calling ts_node_is_named on it dereferences a null child pointer.
bool node_is_named(TSNode node);

// PAR-02: strip namespace qualifiers and template arguments: "shapes::helper",
// "std::forward<Args>" -> "helper", "forward".
std::string bare_tail(std::string s);

// PAR-03: strip dotted receivers too ("obj.method" -> "method"). Used where a
// query needs the trailing member name of a possibly receiver-spelled callee.
std::string last_segment(const std::string& s);

// PAR-02 (minimal form, docs/07 P1-b): derived knowledge must not describe a
// subtree tree-sitter could not parse. A call edge or declaration extracted
// from an ERROR/MISSING-containing subtree is bogus precision: worse than no
// fact at all. This guard keeps the resolution invariant honest — a resolver
// may only reason over records the parser actually saw.
bool has_parse_error(TSNode node);

// PAR-03: arity of a call_expression's `arguments` (argument_list): the number
// of named argument children. 0 for `f()`; -1 when a variadic pack (`...`) is
// present or the argument list is absent — an arity a resolver must not filter on.
int call_arg_count(TSNode call_node);

// PAR-03: the full syntactic reading of a call_expression's callee. `fn` is
// its `function` child. An implicit-`this` member call ("run()" spelled bare
// inside a member function) is classified by the CALLER layer, which knows
// whether it is walking a member body: this function records only what the
// callee node itself spells.
CallSiteInfo call_site(TSNode fn, const std::string& source);

// PAR-03: the declared type text of a declaration/field/parameter node — the
// normalized text from the node start up to its first declarator child. It
// keeps qualifiers and pointer stars ("const Widget *"), which is exactly how
// much the resolver needs: it strips decorations off both sides before
// comparing a receiver's type with a declared member's scope. "" when the node
// has no declarator (nothing can be claimed).
std::string declarator_type_text(TSNode node, const std::string& source);

// PAR-03: initializer evidence for `T o = new T(...)` / `T o(new T(...))` — the
// type spelled by a new_expression inside the initialized value. "" when the
// declaration has no initializer or none of it is a `new`.
std::string initializer_new_type(TSNode decl_node, const std::string& source);

} // namespace detail
} // namespace parser
