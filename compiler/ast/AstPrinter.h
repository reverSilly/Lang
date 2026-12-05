#pragma once

#include "Ast.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace reverSilly::Lang::Ast {

struct AstPrintOptions {
    // Optional callback to attach inline annotations (e.g., static analysis facts)
    // to any Expr node. Return an empty string to omit annotation for that node.
    std::function<std::string(const Expr*)> annotate_expr;
    // Optional canonical value ID lookup (e.g., wrapping Analysis::AstIndex::value_id);
    // when set, pooled @vN labels match those IDs 1:1.
    std::function<std::optional<int32_t>(const AstValue&)> value_id_fn;
};

// Formats a Standalone Core AST into a deterministic, human-readable, DAG-pooled
// textual representation (deduplicated @vN values + root entry).
std::string to_text(const ExprPtr& root, const AstPrintOptions& opts = {});

} // namespace reverSilly::Lang::Ast
