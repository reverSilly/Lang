#pragma once

#include "../ast/Ast.h"
#include "../opt/AstConstProp.h"
#include "AstIndex.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace reverSilly::Lang::Analysis {

// Raw EDB tuples extracted from a deduplicated Core AST DAG + ConstPropResult (testable when Souffle is OFF).
struct ExtractedFacts {
    std::vector<std::pair<int32_t, int32_t>> in_proto;
    std::vector<std::pair<int32_t, int32_t>> proto_root;
    std::vector<std::pair<int32_t, int32_t>> expr_builtin;
    std::vector<std::tuple<int32_t, int32_t, int32_t>> expr_arg;
    std::vector<std::tuple<int32_t, int32_t, int32_t>> proto_call_site;
    std::vector<int32_t> expr_always_ft;
    std::vector<std::pair<int32_t, int32_t>> expr_cf_1;
    std::vector<std::pair<int32_t, int32_t>> expr_cf_len;
    std::vector<std::tuple<int32_t, int32_t, int32_t>> expr_cf_child;

    std::vector<int32_t> is_ast_proto;
    std::vector<int32_t> is_non_ast_proto;
    std::vector<int32_t> proto_may_escape_this;

    // AstConstProp SSOT facts (Expr*-keyed)
    std::vector<std::pair<int32_t, int32_t>> cp_eval_target;
    std::vector<int32_t> cp_eval_unknown;
    std::vector<std::pair<int32_t, int32_t>> cp_block_target;
    std::vector<int32_t> cp_block_unknown;
    std::vector<std::tuple<int32_t, int32_t, int32_t>> cp_branch_target;
    std::vector<std::pair<int32_t, int32_t>> cp_branch_unknown;
    std::vector<std::pair<int32_t, int32_t>> cp_branch_dead;
    std::vector<int32_t> cp_frame_layout_ok;
    std::vector<int32_t> cp_frame_has_closed_shape;
    std::vector<std::tuple<int32_t, int32_t, int32_t>> cp_frame_ptr_frame;
    std::vector<std::tuple<int32_t, int32_t, int32_t>> cp_frame_ptr_slot;
    std::vector<std::pair<int32_t, int32_t>> cp_frame_ptr_unknown;
    std::vector<std::pair<int32_t, int32_t>> cp_complete_this;

    // Single source of truth for ExprId, ValueId (== ProtoId), ShapeId, and SymIdx.
    std::shared_ptr<AstIndex> index;

    size_t total_block_sites = 0;
    size_t total_eval_sites = 0;
};

struct AnalysisStats {
    size_t unique_exprs = 0;
    size_t unique_values = 0;
    size_t unique_shapes = 0;
    size_t total_block_sites = 0;
    size_t static_frames = 0;
    size_t monomorphic_blocks = 0;
    size_t total_eval_sites = 0;
    size_t monomorphic_evals = 0;
};

struct AnalysisResult {
    bool available = false; // true iff compiled with LANG_HAS_SOUFFLE
    AnalysisStats stats;

    // Single source of truth for ExprId, ValueId (== ProtoId), ShapeId, and SymIdx.
    std::shared_ptr<AstIndex> index;

    std::unordered_set<int32_t> static_frames;
    std::unordered_set<int32_t> static_frame_allocas;
    std::unordered_set<int32_t> frame_always_breaks;
    std::unordered_map<int32_t, int32_t> monomorphic_evals;       // expr_id -> proto_id
    std::unordered_map<int32_t, int32_t> monomorphic_blocks;      // expr_id -> proto_id
    std::unordered_map<int32_t, int32_t> monomorphic_branch_then; // branch_expr_id -> proto_id (arg 1)
    std::unordered_map<int32_t, int32_t> monomorphic_branch_else; // branch_expr_id -> proto_id (arg 2)

    bool is_static_frame(const Ast::Expr* block_expr) const;
    bool is_static_frame_alloca_by_id(int32_t frame_id) const;
    bool frame_always_breaks_by_id(int32_t frame_id) const;
    std::optional<int32_t> monomorphic_eval_proto(const Ast::Expr* eval_expr) const;
    std::optional<int32_t> monomorphic_block_proto(const Ast::Expr* block_expr) const;
    std::optional<int32_t> monomorphic_branch_proto(const Ast::Expr* branch_expr, int32_t branch_idx) const;
    const Ast::AstShape* shape_layout(int32_t shape_id) const noexcept;

    // Formats concise inline annotations suitable for Ast::AstPrintOptions::annotate_expr.
    std::string describe_expr(const Ast::Expr* expr) const;
};

bool static_analysis_available() noexcept;
ExtractedFacts extract_facts(const Ast::ExprPtr& root, const Opt::ConstPropAnalysis& cp);
AnalysisResult analyze_ast(const Ast::ExprPtr& root, const Opt::ConstPropAnalysis& cp);
AnalysisResult analyze_ast(const Ast::ExprPtr& root);

} // namespace reverSilly::Lang::Analysis
