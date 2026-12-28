#pragma once

#include "../ast/Ast.h"

#include <cstddef>
#include <limits>

namespace reverSilly::Lang::Opt {

struct ConstPropAnalysis;

struct InlineOptions {
    bool enabled = true;
    size_t max_body_nodes = std::numeric_limits<size_t>::max();        // Unlimited by default.
    size_t max_block_clone_nodes = std::numeric_limits<size_t>::max(); // Unlimited by default (0 disables).
    size_t max_inline_depth = 1;       // Layer-by-layer expansion: 1 layer per pass, letting ConstProp simplify in between.
    size_t max_added_nodes = std::numeric_limits<size_t>::max();       // Unlimited by default.
    size_t max_recursive_unroll = 0;   // 0 disables recursive expansion; >0 allows bounded self-unrolling.
};

struct InlineStats {
    size_t inlined_eval_sites = 0;
    size_t cloned_block_sites = 0;
    size_t skipped_by_size = 0;
    size_t skipped_by_budget = 0;
    size_t skipped_by_depth_or_cycle = 0;
    size_t added_expr_nodes = 0;
    size_t unshared_nodes = 0;
};

struct InlineResult {
    Ast::ExprPtr root;
    InlineStats stats;
};

// Pure Core AST -> Core AST AOT pass: inlines small literal `#evaluate(AstProtoVal)`
// wrappers and clones their Expr skeletons so downstream 0-CFA analysis assigns
// independent ExprId/ProtoId per call site without merging contexts.
InlineResult inline_small_protos(
    const Ast::ExprPtr& root,
    const InlineOptions& opts = {},
    const ConstPropAnalysis* analysis = nullptr);

} // namespace reverSilly::Lang::Opt
