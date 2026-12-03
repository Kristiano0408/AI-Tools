#pragma once

#include "../parser.h"

#include <string>
#include <tree_sitter/api.h>
#include <vector>

namespace parser {
namespace detail {

// PAR-03 (C++/CUDA grammar parsers): collect the DECLARED names of one file —
// locals, parameters, class fields, globals and typedef/using aliases — with
// their declared type text, into FileMetadata::declarations. Runs as its own
// pass over the tree so neither cpp_parser nor cuda_parser has to interleave
// declaration logic into symbol extraction (one implementation for both).
//
// Scope discipline: a declaration records the qualified spelling of the
// function definition whose body contains it ("" outside any body), and the
// class containing a field. That is what call_resolver uses to test whether a
// name is in scope at a given call line. A declaration inside a subtree
// tree-sitter could not parse is skipped (docs/07 P1-b minimal form): a type
// read from a broken declaration would seed the resolver with bogus precision.
void collect_declarations(TSNode root, const std::string& source, FileMetadata& metadata);

} // namespace detail
} // namespace parser
