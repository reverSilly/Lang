#pragma once

#include "AstConstPropInternal.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <deque>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace reverSilly::Lang::Opt::Detail {

struct EvalRes {
    AbstractValue val = AbstractValue::bottom();
    bool pure = false;
    Ast::ExprPtr residual{};
};

inline uint64_t subfield_byte_offset(const Runtime::ShapeLayout* root, const std::vector<uint32_t>& path) noexcept {
    uint64_t off = 0;
    const Runtime::ShapeLayout* cur = root;
    for (uint32_t idx : path) {
        if (!cur || idx >= cur->fields.count) return UINT64_MAX;
        const Runtime::FieldEntry& fe = cur->fields.entries_begin()[idx];
        off += fe.offset();
        cur = sl_of(fe.sub_shape_addr());
    }
    return off;
}

inline int expected_arity(Ast::BuiltinKind k) noexcept {
    using K = Ast::BuiltinKind;
    switch (k) {
        case K::This: case K::Caller: case K::In: return 0;
        case K::Shape: case K::Proto: case K::Touch: case K::Drop: case K::Move: case K::Deref:
        case K::Break: case K::Destroy: case K::CoroRootFrame: case K::Evaluate: return 1;
        case K::Allocate: case K::AllocateVal: case K::Bind:
        case K::Field: case K::Write: case K::Resume: return 2;
        case K::Branch: case K::New: return 3;
        case K::Block: return -1;
    }
    return -1;
}

class Analyzer {
public:
    Runtime::RuntimeContext& rt;
    Utility::VirtualStack& pool;
    const ConstPropOptions& opts;
    ConstPropStats& stats;
    std::vector<Diagnostic>& diagnostics;
    struct DiagKey {
        const Ast::Expr* expr = nullptr;
        Diagnostic::Kind kind{};
        bool operator==(const DiagKey&) const noexcept = default;
    };
    struct DiagKeyHash {
        size_t operator()(const DiagKey& k) const noexcept {
            const size_t h1 = std::hash<const Ast::Expr*>{}(k.expr);
            const size_t h2 = std::hash<uint8_t>{}(static_cast<uint8_t>(k.kind));
            return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
        }
    };
    std::unordered_map<DiagKey, size_t, DiagKeyHash> diag_index_;
    std::unordered_map<const Ast::Expr*, ExprRecord> records;
    std::unordered_map<const Ast::Expr*, FrameSummary> frame_summaries;
    std::unordered_map<FrameExprKey, AbstractValue, FrameExprKeyHash> frame_expr_vals;
    std::unordered_map<FrameExprKey, const Runtime::ShapeLayout*, FrameExprKeyHash> intrinsic_frame_shapes;
    std::unordered_map<FrameExprKey, MemAccessProof, FrameExprKeyHash> mem_proofs;
    EscapeSink escape;

    Analyzer(Runtime::RuntimeContext& r, Utility::VirtualStack& p, const ConstPropOptions& o,
             ConstPropStats& st, std::vector<Diagnostic>& diags)
        : rt(r), pool(p), opts(o), stats(st), diagnostics(diags) {
        escape.shapes = &rt.shapes;
        escape.proto_descs = &rt.proto_descs;
    }

    struct EvalBudgetExhausted {};
    const PeOptions* pe = nullptr;
    std::unordered_map<const Ast::Expr*, size_t> copies;
    struct SccMember {
        Runtime::SymbolId sym = 0;
        uint32_t alloc_id = 0;
        uint64_t desc = 0;
        const Ast::AstProtoVal* target = nullptr;
        size_t bind_idx = 0;
    };
    struct SccState {
        std::vector<SccMember> members;
        std::vector<std::optional<FrameStack>> entries;
        std::vector<AbstractValue> ret_in;
        std::vector<std::optional<FrameStack>> back_entries;
    };
    struct LoopBinding {
        Runtime::SymbolId sym = 0;
        uint32_t frame_id = 0;
        uint32_t alloc_id = 0;
        uint64_t desc = 0;
        const Ast::AstProtoVal* target = nullptr;
        LoopBinding* parent = nullptr;
        bool safe = true;
        bool emitting = false;
        size_t non_tail_depth = 0;
        SccState* scc = nullptr;
    };
    struct LoopVersion {
        Runtime::SymbolId sym;
        FrameStack entry;
        AbstractValue result;
        Ast::ExprPtr body;
    };
    std::unordered_map<const Ast::Expr*, std::vector<LoopVersion>> loop_versions;
    LoopBinding* loop = nullptr;
    void invalidate_loops() {
        for (auto* scope = loop; scope; scope = scope->parent) scope->safe = false;
    }
    bool eval_bound_loop(const Ast::ExprPtr& bind, const Ast::ExprPtr& call, const Ast::ExprPtr& drop,
                         FrameStack& fs, size_t depth, Ast::ExprPtr& residual_bind);
    bool eval_mutual_scc(const Ast::SequenceExpr& seq, size_t eval_idx, FrameStack& fs, size_t depth,
                         std::optional<std::vector<Ast::ExprPtr>>& items,
                         std::vector<std::optional<size_t>>& orig_to_res, EvalRes& out_res);
    bool eval_seed_loop(const Ast::ExprPtr& body, std::span<EvalRes> args, FrameStack& fs, size_t depth);
    std::optional<EvalRes> eval_local_call(Runtime::SymbolId sym, const Ast::ExprPtr& code, FrameStack& fs, size_t depth);
    bool is_backedge(const Ast::BuiltinExpr& call, const FrameEnv& frame) const;
    std::optional<size_t> match_scc_backedge(const Ast::BuiltinExpr& call, const FrameEnv& frame) const;
    bool scope_mentions_sym(const LoopBinding& scope, Runtime::SymbolId sym) const noexcept;
    Ast::ExprPtr recursive_version(LoopBinding& binding, const FrameStack& entry, const AbstractValue& ret, size_t depth);
    Ast::ExprPtr clone_version(const Ast::AstProtoVal& target, const Ast::ExprPtr& candidate, size_t overhead);
    EvalRes eval_arm(const Ast::Expr* site, EvalRes& arg, FrameStack& fs, size_t depth);
    Ast::ExprPtr run(const Ast::ExprPtr& root);
    Ast::ExprPtr reify_constant(const AbstractValue& value) const;
    void normalize_target(EvalRes& target);
    Ast::ExprPtr fold_block(std::span<const EvalRes> args, const AbstractValue& value, const FrameStack& fs);
    const Ast::AstProtoVal* direct_target(const EvalRes& target) const;
    Ast::ExprPtr specialize(const Ast::AstProtoVal& target, const Ast::ExprPtr& candidate,
                            std::span<const EvalRes> block_args, bool contains_loop);

    struct ResolvedSlot { FrameEnv* frame = nullptr; Runtime::FieldEntry* fe = nullptr; AbstractSlot* slot = nullptr; bool trapped = false; };
    struct ConstResolvedSlot { const FrameEnv* frame = nullptr; const Runtime::FieldEntry* fe = nullptr; const AbstractSlot* slot = nullptr; bool trapped = false; };

private:
    static constexpr size_t kMaxConstUnroll = 32;
    static constexpr size_t kMaxUnrollDepth = 192;
    static constexpr size_t kMaxUnrollSteps = 1024;

    struct ActiveProto {
        const Ast::Expr* body = nullptr;
        bool is_block = false;
        bool hit_rec = false;
        bool hit_cross_frame_rec = false;
        bool in_fixpoint = false;
        uint32_t entry_dyn_depth = 0;
        size_t unroll_steps = 0;
        uint32_t entry_frame_id = 0;
        size_t entry_stack_depth = 0;
        std::optional<FrameStack> back_acc;
        std::optional<FrameEnv> rec_call_frame;
        AbstractValue ret_val = AbstractValue::bottom();
        bool is_branch_arm = false;
        bool is_unroll = false;
    };

    bool can_bypass_branch_arm(const Ast::Expr* body, const FrameStack& fs) const noexcept {
        size_t outer_idx = active_protos_.size();
        for (size_t i = 0; i < active_protos_.size(); ++i) {
            if (active_protos_[i].body == body) { outer_idx = i; break; }
        }
        if (outer_idx == active_protos_.size()) return false;
        const ActiveProto& outer = active_protos_[outer_idx];
        if (!outer.is_branch_arm || outer.in_fixpoint || dynamic_branch_depth_ <= outer.entry_dyn_depth) {
            return false;
        }
        for (size_t u = active_protos_.size(); u-- > outer_idx + 1;) {
            const ActiveProto& unroll = active_protos_[u];
            if (!unroll.is_unroll || unroll.is_branch_arm ||
                unroll.entry_frame_id != fs.cur().frame_id ||
                unroll.entry_stack_depth != fs.frames.size()) {
                continue;
            }
            bool has_outer_header = false;
            for (size_t h = 0; h < outer_idx; ++h) {
                const ActiveProto& hdr = active_protos_[h];
                if (hdr.body == unroll.body &&
                    hdr.entry_frame_id == unroll.entry_frame_id &&
                    hdr.entry_stack_depth == unroll.entry_stack_depth) {
                    has_outer_header = true;
                    break;
                }
            }
            if (!has_outer_header) continue;
            for (size_t k = u + 1; k < active_protos_.size(); ++k) {
                if (active_protos_[k].body == body) return false;
            }
            return true;
        }
        return false;
    }

    bool can_unroll_rec(const ActiveProto& outer_act, size_t rec_count, size_t depth) {
        if (outer_act.in_fixpoint || dynamic_branch_depth_ != outer_act.entry_dyn_depth || depth >= kMaxUnrollDepth) {
            return false;
        }
        const size_t max_unroll = pe ? pe->max_recursive_unroll : kMaxConstUnroll;
        const bool within_steps = (outer_act.unroll_steps < kMaxUnrollSteps) &&
                                  (!pe || const_eval_steps_ < pe->max_const_eval_steps);
        if (rec_count >= max_unroll || !within_steps) {
            if (pe) ++stats.budget_rejections;
            return false;
        }
        ++stats.recursive_unrolls;
        if (pe) ++const_eval_steps_;
        for (auto& ap_e : active_protos_) ++ap_e.unroll_steps;
        return true;
    }

    std::pair<ActiveProto*, size_t> find_outermost_active(const Ast::Expr* body) noexcept {
        ActiveProto* first = nullptr;
        size_t count = 0;
        for (auto& ap : active_protos_) {
            if (ap.body == body) {
                if (!first) first = &ap;
                ++count;
            }
        }
        return {first, count};
    }

    std::deque<ActiveProto> active_protos_;
    std::unordered_map<const Ast::Expr*, AbstractValue> value_expr_cache_;
    uint32_t next_block_frame_id_ = 1;
    uint32_t dynamic_branch_depth_ = 0;
    size_t const_eval_steps_ = 0;
    bool has_unknown_call_ = false;
    bool in_escaped_pass_ = false;

    uint32_t frame_id_for_block(const Ast::Expr* block_expr, const FrameStack& fs) {
        auto it = frame_summaries.find(block_expr);
        uint32_t fid = (it != frame_summaries.end()) ? it->second.frame_id : next_block_frame_id_++;
        return fs.find(fid) ? next_block_frame_id_++ : fid;
    }

    void record_frame_summary(const Ast::Expr* block_expr, FrameSummary s) {
        if (pe) return;
        auto [it, ins] = frame_summaries.try_emplace(block_expr, std::move(s));
        if (ins) return;
        FrameSummary& c = it->second;
        c.frame_escaped = c.frame_escaped || s.frame_escaped;
        c.has_break = c.has_break || s.has_break;
        if (c.is_static_layout && s.is_static_layout && c.frame_id == s.frame_id && c.body_size == s.body_size &&
            c.body_align == s.body_align && c.closed_shape == s.closed_shape && c.closed_src_offsets == s.closed_src_offsets &&
            c.seed_offsets == s.seed_offsets && c.seed_shapes == s.seed_shapes && c.break_shape == s.break_shape) {
            return;
        }
        c.is_static_layout = false;
        c.frame_escaped = true;
        c.body_size = std::max(c.body_size, s.body_size);
        c.body_align = std::max(c.body_align, s.body_align);
        c.closed_shape = nullptr;
        c.closed_src_offsets.clear();
        c.seed_offsets.clear();
        c.seed_shapes.clear();
        if (c.break_shape != s.break_shape) c.break_shape = nullptr;
    }

    AbstractValue unit_val() const noexcept { return AbstractValue::constant(Runtime::Value{rt.shapes.unit_shape, nullptr}); }

    void record_frame_expr(uint32_t frame_id, const Ast::Expr* e, const AbstractValue& val) {
        if (std::holds_alternative<Ast::ValueExpr>(e->node)) return;
        auto [it, inserted] = frame_expr_vals.emplace(FrameExprKey{frame_id, e}, val);
        if (inserted) return;
        AbstractValue& dst = it->second;
        // Preserve SymbolicSlot when only alloc_id differs within the same frame so fixpoint/branch
        // re-visits at the same physical slot do not poison StaticAnalysis/LlvmStaticFrame into pointer_shape.
        if (const auto* pa = std::get_if<SymbolicSlot>(&dst.data)) {
            if (const auto* pb = std::get_if<SymbolicSlot>(&val.data);
                pb && pa->frame_id == pb->frame_id && pa->offset == pb->offset &&
                pa->field_path == pb->field_path && pa->target_shape == pb->target_shape &&
                pa->mutability == pb->mutability) {
                dst = AbstractValue::sym_slot({
                    pa->frame_id, pa->offset, std::min(pa->alloc_id, pb->alloc_id),
                    pa->field_path, pa->target_shape, pa->mutability,
                });
                return;
            }
        }
        dst = join_values(rt.shapes, opts, dst, val, 0, nullptr);
    }

    void record_expr(uint32_t frame_id, const Ast::Expr* e, const AbstractValue& val, bool pure) {
        record_frame_expr(frame_id, e, val);
        auto& r = records[e];
        if (!r.visited) { r.visited = true; r.summary = val; r.pure = pure; return; }
        r.pure = r.pure && pure;
        r.summary = join_values(rt.shapes, opts, r.summary, val, 0, nullptr);
    }

    void record_mem_proof(uint32_t frame_id, const Ast::Expr* expr, MemAccessProof p) {
        if (pe || !expr) return;
        auto [it, ins] = mem_proofs.try_emplace(FrameExprKey{frame_id, expr}, p);
        if (ins) return;
        MemAccessProof& cur = it->second;
        if (cur.kind == MemSafetyKind::Unsafe || p.kind == MemSafetyKind::Unsafe ||
            cur.target_shape != p.target_shape) {
            cur = {};
            return;
        }
        if (cur.kind == MemSafetyKind::DerefDirect && p.kind == MemSafetyKind::DerefDirect) {
            if (cur.target_frame_id != p.target_frame_id) cur.target_frame_id = 0;
            return;
        }
        if ((cur.kind == MemSafetyKind::WriteDirectLive || cur.kind == MemSafetyKind::WriteDirectAlloca) &&
            (p.kind == MemSafetyKind::WriteDirectLive || p.kind == MemSafetyKind::WriteDirectAlloca)) {
            if (cur.kind == MemSafetyKind::WriteDirectAlloca || p.kind == MemSafetyKind::WriteDirectAlloca) {
                if (cur.target_frame_id != p.target_frame_id) {
                    cur = {};
                } else {
                    cur.kind = MemSafetyKind::WriteDirectAlloca;
                }
            } else if (cur.target_frame_id != p.target_frame_id) {
                cur.target_frame_id = 0;
            }
            return;
        }
        cur = {};
    }

    void mark_unknown_slot_op(const Ast::Expr* e, FrameStack& fs,
                              const AbstractValue* val0 = nullptr, const AbstractValue* val1 = nullptr) {
        fs.mark_external_effect();
        records[e].record_slot_op_unknown(escape);
        if (val0) escape.mark_value_escaped(*val0);
        if (val1) escape.mark_value_escaped(*val1);
    }

    EvalRes trap(const Ast::Expr* e, Diagnostic::Kind kind, std::string msg, FrameStack& fs, size_t depth);
    ConstResolvedSlot resolve_slot_read(const Ast::Expr* e, const SymbolicSlot& ss, FrameStack& fs,
                                        size_t depth, bool require_cur_frame, bool require_direct);
    ResolvedSlot resolve_slot_mut(const Ast::Expr* e, const SymbolicSlot& ss, FrameStack& fs,
                                  size_t depth, bool require_cur_frame, bool require_direct);
    EvalRes eval_expr(const Ast::Expr* expr, FrameStack& fs, size_t depth, const Ast::ExprPtr* source = nullptr);
    EvalRes eval_builtin(const Ast::Expr* expr, const Ast::BuiltinExpr& b, FrameStack& fs, size_t depth,
                         const Ast::ExprPtr* source);
    EvalRes apply_builtin(const Ast::Expr* expr, const Ast::BuiltinExpr& b, std::span<EvalRes> args,
                          bool args_pure, FrameStack& fs, size_t depth, bool emit_residual = false);
    EvalRes eval_branch(const Ast::Expr* expr, std::span<EvalRes> args,
                        bool args_pure, FrameStack& fs, size_t depth);
    EvalRes eval_block(const Ast::Expr* block_expr, std::span<EvalRes> args, FrameStack& fs, size_t depth,
                       bool emit_residual = false);
    const Ast::Expr* resolve_ast_proto_expr(const AbstractValue& pval) const noexcept;
    void widen_frame_slots_for_recursion(FrameEnv& dst, const FrameEnv* rec_frame);
    void clobber_current_frame(FrameEnv& f);
    EvalRes eval_ast_proto_body(const Ast::Expr* body, FrameStack& fs, size_t depth,
                                const Ast::AstProtoVal* target = nullptr, LoopBinding* binding = nullptr,
                                bool branch_arm = false);
    EvalRes apply_ffi_call_effects(uint64_t args_shape_addr, uint64_t ret_shape_addr, FrameStack& fs);
    EvalRes eval_proto(const Ast::Expr* site, const AbstractValue& pval, FrameStack& fs, size_t depth,
                       bool branch_arm = false);
    std::optional<Diagnostic::Kind> check_int_ub(const Runtime::IntBinOp& op, Runtime::Value av, Runtime::Value bv) const noexcept;
    EvalRes eval_intrinsic_abs(const Ast::Expr* site, const Runtime::IntrinsicSpec& spec, FrameStack& fs, size_t depth);
};

} // namespace reverSilly::Lang::Opt::Detail
