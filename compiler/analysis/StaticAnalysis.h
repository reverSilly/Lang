#pragma once

#include "../ast/Ast.h"
#include "../ast/AstIndex.h"
#include "../ast/AstInterner.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace reverSilly::Lang::Analysis {

using Ast::BuiltinShapeId;
using Ast::SH_HANDLE;
using Ast::SH_POINTER;
using Ast::SH_PROTOTYPE;
using Ast::SH_RAW1;
using Ast::SH_RAW2;
using Ast::SH_RAW4;
using Ast::SH_RAW8;
using Ast::SH_SYMBOL;
using Ast::SH_UNIT;

// Raw EDB tuples extracted from a deduplicated Core AST DAG (also testable when Souffle is OFF).
struct ExtractedFacts {
    std::vector<std::pair<int32_t, int32_t>> in_proto;
    std::vector<std::pair<int32_t, int32_t>> proto_root;
    std::vector<std::pair<int32_t, int32_t>> expr_builtin;
    std::vector<std::tuple<int32_t, int32_t, int32_t>> expr_arg;
    std::vector<std::pair<int32_t, int32_t>> expr_seq_last;
    std::vector<std::tuple<int32_t, int32_t, int32_t>> expr_seq_item;
    std::vector<std::pair<int32_t, int32_t>> expr_seq_len;
    std::vector<std::pair<int32_t, int32_t>> expr_arg_count;

    std::vector<std::pair<int32_t, int32_t>> expr_const_val;
    std::vector<std::pair<int32_t, int32_t>> val_type_shape;
    std::vector<std::pair<int32_t, int32_t>> val_sym;
    std::vector<std::pair<int32_t, int32_t>> val_proto;
    std::vector<std::pair<int32_t, int32_t>> val_shape;
    std::vector<std::pair<int32_t, int32_t>> val_raw1;
    std::vector<std::tuple<int32_t, int32_t, int32_t>> struct_field;
    std::vector<std::tuple<int32_t, int32_t, int32_t>> shape_field;

    std::vector<int32_t> is_ast_proto;
    std::vector<std::pair<int32_t, int32_t>> proto_return_shape;
    std::vector<int32_t> proto_may_escape_this;
    std::vector<std::pair<int32_t, int32_t>> intrinsic_reads_slot;

    // Single source of truth for ExprId, ValueId (== ProtoId), ShapeId, and SymIdx.
    std::shared_ptr<Ast::AstIndex> index;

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
    size_t const_sym_exprs = 0;
    size_t static_shape_exprs = 0;
};

struct AnalysisResult {
    bool available = false; // true iff compiled with LANG_HAS_SOUFFLE
    AnalysisStats stats;

    // Single source of truth for ExprId, ValueId (== ProtoId), ShapeId, and SymIdx.
    std::shared_ptr<Ast::AstIndex> index;

    struct StaticFallthroughField {
        int32_t sym_id = 0;
        int32_t shape_id = 0;
        std::string name;
        uint64_t offset = 0;
        uint64_t size = 0;
        uint64_t align = 1;
        uint8_t mutability = 0;
    };

    struct StaticFallthroughPlan {
        bool valid = false;
        int32_t closed_shape_id = 0;
        uint64_t total_size = 0;
        uint64_t total_align = 1;
        std::vector<StaticFallthroughField> fields;
    };

    struct StaticAnonSlot {
        int32_t expr_id = 0;  // #block / #allocate / #allocate_val ExprId
        int32_t shape_id = 0; // static ShapeId of the anonymous slot
    };

    std::unordered_set<int32_t> static_frames;
    std::unordered_set<int32_t> frame_always_breaks;
    std::unordered_map<int32_t, int32_t> frame_static_parents;    // child_frame_id -> unique parent_frame_id
    std::unordered_map<int32_t, int32_t> monomorphic_evals;       // expr_id -> proto_id
    std::unordered_map<int32_t, int32_t> monomorphic_blocks;      // expr_id -> proto_id
    std::unordered_map<int32_t, int32_t> monomorphic_branch_then; // branch_expr_id -> proto_id (arg 1)
    std::unordered_map<int32_t, int32_t> monomorphic_branch_else; // branch_expr_id -> proto_id (arg 2)
    std::unordered_map<int32_t, int32_t> expr_const_syms;         // expr_id -> sym_id
    std::unordered_map<int32_t, uint8_t> expr_const_raw1s;        // expr_id -> 0/1
    std::unordered_map<int32_t, int32_t> expr_static_shapes;      // expr_id -> shape_id
    std::unordered_map<int32_t, int32_t> expr_const_shape_vals;   // expr_id -> shape_id
    std::unordered_map<int32_t, int32_t> expr_static_frames;      // expr_id -> target_frame_id
    std::unordered_map<int32_t, std::pair<int32_t, int32_t>> expr_static_slots; // expr_id -> (target_frame_id, sym_id)
    std::unordered_map<int32_t, std::vector<std::pair<int32_t, int32_t>>> frame_static_slots; // frame -> [(sym_id, shape_id)]
    std::unordered_map<int32_t, StaticFallthroughPlan> frame_fallthrough_plans; // frame_id -> deterministic fallthrough plan
    std::unordered_map<uint64_t, int32_t> proto_sret_shapes;                    // (frame_id<<32 | proto_id) -> shape_id
    std::unordered_map<int32_t, int32_t> frame_break_sret_shapes;               // frame_id -> break sret shape_id
    std::unordered_map<int32_t, int32_t> frame_eval_shapes;                     // block_expr_id -> static closed/break ShapeId
    std::unordered_map<int32_t, std::vector<StaticAnonSlot>> frame_anon_slots_map; // static frame_id -> anonymous slots

    bool is_static_frame(const Ast::Expr* block_expr) const;
    int32_t proto_sret_shape(int32_t frame_id, int32_t proto_id) const noexcept;
    int32_t frame_break_sret_shape(int32_t frame_id) const noexcept;
    bool frame_always_breaks_by_id(int32_t frame_id) const;
    const StaticFallthroughPlan* frame_fallthrough_plan(int32_t frame_id) const;
    std::optional<int32_t> frame_eval_shape(int32_t block_expr_id) const;
    std::span<const StaticAnonSlot> frame_anon_slots(int32_t frame_id) const;
    std::optional<int32_t> monomorphic_eval_proto(const Ast::Expr* eval_expr) const;
    std::optional<int32_t> monomorphic_block_proto(const Ast::Expr* block_expr) const;
    std::optional<int32_t> monomorphic_branch_proto(const Ast::Expr* branch_expr, int32_t branch_idx) const;
    std::optional<std::string_view> expr_const_symbol(const Ast::Expr* expr) const;
    std::optional<int32_t> expr_static_shape(const Ast::Expr* expr) const;
    std::optional<int32_t> expr_const_shape_val(const Ast::Expr* expr) const;
    std::optional<int32_t> expr_static_frame(const Ast::Expr* expr) const;
    std::optional<std::pair<int32_t, int32_t>> expr_static_slot(const Ast::Expr* expr) const;
    const Ast::AstShape* shape_layout(int32_t shape_id) const noexcept;

    // Formats concise inline annotations suitable for Ast::AstPrintOptions::annotate_expr.
    std::string describe_expr(const Ast::Expr* expr) const;
};

bool static_analysis_available() noexcept;
ExtractedFacts extract_facts(const Ast::ExprPtr& root);
AnalysisResult analyze_ast(const Ast::ExprPtr& root);

} // namespace reverSilly::Lang::Analysis
