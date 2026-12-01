#pragma once

#include "Ast.h"

#include <functional>
#include <string>

namespace reverSilly::Lang::Ast {

struct AstPrintOptions {
    // Optional callback to attach inline annotations (e.g., static analysis facts)
    // to any Expr node. Return an empty string to omit annotation for that node.
    std::function<std::string(const Expr*)> annotate_expr;
};

// Formats a Standalone Core AST into a deterministic, human-readable, DAG-pooled
// textual representation (deduplicated @pN prototypes / @sN structs + root entry).
std::string to_text(const ExprPtr& root, const AstPrintOptions& opts = {});

} // namespace reverSilly::Lang::Ast
