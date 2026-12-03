#pragma once

#include "../ast/Ast.h"

#include <cstddef>

namespace reverSilly::Lang::Opt {

struct InlineOptions {
    bool enabled = true;
    size_t max_body_nodes = 64;       // Max Expr nodes in a proto's own skeleton (excluding StructVal envs).
    size_t max_inline_depth = 4;      // Max nested #evaluate inline depth.
    size_t max_added_nodes = 8192;    // Global cap on added Expr nodes across the whole AST.
    size_t max_recursive_unroll = 0;  // 0 disables recursive expansion; >0 allows bounded self-unrolling.
};

struct InlineStats {
    size_t inlined_eval_sites = 0;
    size_t skipped_by_size = 0;
    size_t skipped_by_budget = 0;
    size_t skipped_by_depth_or_cycle = 0;
    size_t added_expr_nodes = 0;
};

struct InlineResult {
    Ast::ExprPtr root;
    InlineStats stats;
};

// Pure Core AST -> Core AST AOT pass: inlines small literal `#evaluate(AstProtoVal)`
// wrappers and clones their Expr skeletons so downstream 0-CFA analysis assigns
// independent ExprId/ProtoId per call site without merging contexts.
InlineResult inline_small_protos(const Ast::ExprPtr& root, const InlineOptions& opts = {});

} // namespace reverSilly::Lang::Opt
