#include "AstConstPropInternal.h"

#include "../runtime/AstValueBridge.h"
#include "../runtime/PureOps.h"
#include "../utility/Overloaded.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <unordered_set>

namespace reverSilly::Lang::Opt {

using namespace Runtime;
using namespace Detail;

namespace {

// ============================================================================
// 1. AST Structural Utilities
// ============================================================================

void collect_protos_val(const Ast::AstValue& av, std::vector<const Ast::Expr*>& out,
                        std::unordered_set<const Ast::Expr*>& seen) {
    if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av.data)) {
        if (ap->ast && seen.insert(ap->ast.get()).second) out.push_back(ap->ast.get());
    } else if (const auto* sv = std::get_if<Ast::StructVal>(&av.data)) {
        for (const auto& f : sv->fields) collect_protos_val(f.value, out, seen);
    }
}

void collect_protos(const Ast::Expr* e, std::vector<const Ast::Expr*>& out,
                    std::unordered_set<const Ast::Expr*>& seen_e,
                    std::unordered_set<const Ast::Expr*>& seen_p) {
    if (!e || !seen_e.insert(e).second) return;
    if (const auto* ve = std::get_if<Ast::ValueExpr>(&e->node)) collect_protos_val(ve->value, out, seen_p);
    else if (const auto* seq = std::get_if<Ast::SequenceExpr>(&e->node)) {
        for (const auto& i : seq->items) collect_protos(i.get(), out, seen_e, seen_p);
    } else if (const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node)) {
        for (const auto& a : b->args) collect_protos(a.get(), out, seen_e, seen_p);
    }
}

bool value_references_frame(const AbstractValue& v, uint32_t fid) noexcept {
    if (const auto* sf = std::get_if<SymbolicFrame>(&v.data)) return sf->frame_id == fid;
    if (const auto* ss = std::get_if<SymbolicSlot>(&v.data)) return ss->frame_id == fid;
    if (const auto* sv = std::get_if<ShapedValue>(&v.data)) {
        for (const auto& [_, fv] : sv->known_fields) {
            if (value_references_frame(fv, fid)) return true;
        }
    }
    return false;
}

struct EvalRes { AbstractValue val = AbstractValue::bottom(); bool pure = false; };

int expected_arity(Ast::BuiltinKind k) noexcept {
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

// ============================================================================
// 2. Abstract Interpreter
// ============================================================================

class Analyzer {
public:
    RuntimeContext& rt;
    Utility::VirtualStack& pool;
    const ConstPropOptions& opts;
    ConstPropStats& stats;
    std::vector<Diagnostic>& diagnostics;
    std::unordered_map<const Ast::Expr*, ExprRecord> records;
    std::unordered_map<const Ast::Expr*, FrameSummary> frame_summaries;
    std::unordered_map<const Ast::Expr*, const ShapeLayout*> intrinsic_frame_shapes;
    EscapeSink escape;

    Analyzer(RuntimeContext& r, Utility::VirtualStack& p, const ConstPropOptions& o,
             ConstPropStats& st, std::vector<Diagnostic>& diags)
        : rt(r), pool(p), opts(o), stats(st), diagnostics(diags) {}

    void run(const Ast::ExprPtr& root) {
        if (!root) return;
        {
            FrameStack fs;
            fs.frames.push_back(FrameEnv{});
            EvalRes root_res = eval_expr(root.get(), fs, 0);
            escape.mark_value_escaped(root_res.val);
            if (!fs.frames.empty() && !fs.frames[0].is_closed_world()) {
                escape.mark_frame_escaped(fs.frames[0].frame_id);
            }
        }
        std::vector<const Ast::Expr*> protos;
        std::unordered_set<const Ast::Expr*> seen_e, seen_p;
        collect_protos(root.get(), protos, seen_e, seen_p);
        for (size_t i = 0; i < protos.size(); ++i) {
            collect_protos(protos[i], protos, seen_e, seen_p);
        }
        std::unordered_set<const Ast::Expr*> escaped_seen_e;
        collect_escaped_protos(root.get(), false, escaped_seen_e);
        for (const Ast::Expr* body : protos) collect_escaped_protos(body, false, escaped_seen_e);

        // Only re-analyze escaped protos if reachable execution from root hit an unknown call;
        // dead/unvisited protos are skipped in analyze_only mode to avoid tainting reachable summaries.
        std::unordered_set<const Ast::Expr*> dyn_done;
        auto run_dyn = [&](const Ast::Expr* body) {
            dyn_done.insert(body);
            FrameStack fs;
            FrameEnv env;
            env.frame_id = next_block_frame_id_++;
            env.has_untracked_layout = true;
            env.has_untracked_binds = true;
            escape.mark_frame_escaped(env.frame_id);
            fs.frames.push_back(std::move(env));
            eval_expr(body, fs, 1);
        };
        if (has_unknown_call_) {
            for (const Ast::Expr* body : protos)
                if (!dyn_done.contains(body) && escaped_protos_.contains(body)) run_dyn(body);
        }
        if (!opts.analyze_only) {
            for (const Ast::Expr* body : protos)
                if (!dyn_done.contains(body) && !(records.contains(body) && records[body].visited)) run_dyn(body);
        }
    }

private:
    static constexpr size_t kMaxConstUnroll = 8;
    static constexpr size_t kMaxUnrollDepth = 64;
    static constexpr size_t kMaxUnrollSteps = 16;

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
    };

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

    std::vector<ActiveProto> active_protos_;
    std::unordered_set<const Ast::Expr*> escaped_protos_;
    std::unordered_map<const Ast::Expr*, AbstractValue> value_expr_cache_;
    uint32_t next_block_frame_id_ = 1;
    uint32_t dynamic_branch_depth_ = 0;
    bool has_unknown_call_ = false;

    uint32_t frame_id_for_block(const Ast::Expr* block_expr, const FrameStack& fs) {
        auto it = frame_summaries.find(block_expr);
        uint32_t fid = (it != frame_summaries.end()) ? it->second.frame_id : next_block_frame_id_++;
        return fs.find(fid) ? next_block_frame_id_++ : fid;
    }

    void record_frame_summary(const Ast::Expr* block_expr, FrameSummary s) {
        auto [it, ins] = frame_summaries.emplace(block_expr, std::move(s));
        if (ins) return;
        FrameSummary& c = it->second;
        c.frame_escaped = c.frame_escaped || s.frame_escaped;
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

    void collect_escaped_val(const Ast::AstValue& av) {
        if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av.data)) {
            if (ap->ast) escaped_protos_.insert(ap->ast.get());
        } else if (const auto* sv = std::get_if<Ast::StructVal>(&av.data)) {
            for (const auto& f : sv->fields) collect_escaped_val(f.value);
        }
    }

    void collect_escaped_protos(const Ast::Expr* e, bool is_direct_callee, std::unordered_set<const Ast::Expr*>& seen) {
        if (!e) return;
        if (const auto* ve = std::get_if<Ast::ValueExpr>(&e->node)) {
            if (!is_direct_callee) collect_escaped_val(ve->value);
            return;
        }
        if (!seen.insert(e).second) return;
        if (const auto* seq = std::get_if<Ast::SequenceExpr>(&e->node)) {
            for (const auto& i : seq->items) collect_escaped_protos(i.get(), false, seen);
        } else if (const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node)) {
            if (b->kind == Ast::BuiltinKind::Proto && b->args.size() == 1) {
                collect_escaped_protos(b->args[0].get(), is_direct_callee, seen);
                return;
            }
            for (size_t i = 0; i < b->args.size(); ++i) {
                const bool callee =
                    (i == 0 && (b->kind == Ast::BuiltinKind::Evaluate || b->kind == Ast::BuiltinKind::Block || b->kind == Ast::BuiltinKind::New)) ||
                    ((i == 1 || i == 2) && b->kind == Ast::BuiltinKind::Branch);
                collect_escaped_protos(b->args[i].get(), callee, seen);
            }
        }
    }

    AbstractValue unit_val() const noexcept { return AbstractValue::constant(Value{rt.shapes.unit_shape, nullptr}); }

    void record_expr(const Ast::Expr* e, const AbstractValue& val, bool pure) {
        auto& r = records[e];
        if (!r.visited) { r.visited = true; r.summary = val; r.pure = pure; }
        else { r.summary = join_values(rt.shapes, opts, r.summary, val, 0, nullptr); r.pure = r.pure && pure; }
    }

    void mark_unknown_slot_op(const Ast::Expr* e, FrameStack& fs,
                              const AbstractValue* val0 = nullptr, const AbstractValue* val1 = nullptr) {
        fs.mark_external_effect();
        records[e].record_slot_op_unknown(escape);
        if (val0) escape.mark_value_escaped(*val0);
        if (val1) escape.mark_value_escaped(*val1);
    }

    EvalRes trap(const Ast::Expr* e, Diagnostic::Kind kind, std::string msg, FrameStack& fs, size_t depth) {
        if (e) records[e].may_trap_self = true;
        fs.mark_external_effect();
        fs.cur().flow = FlowState::Diverged;
        if (opts.trap_policy != TrapPolicy::PreserveRuntimeTrap) {
            const bool hi = (kind == Diagnostic::Kind::DivByZero ||
                             kind == Diagnostic::Kind::WriteToImmutable ||
                             kind == Diagnostic::Kind::WriteShapeMismatch);
            if (depth == 0 || hi) {
                auto sev = (depth == 0 && opts.trap_policy == TrapPolicy::RejectUnconditional)
                               ? Diagnostic::Severity::Error : Diagnostic::Severity::Warning;
                diagnostics.push_back({sev, kind, e, std::move(msg)});
                ++stats.diagnostics_emitted;
            }
        }
        return {AbstractValue::bottom(), false};
    }

    struct ResolvedSlot { FrameEnv* frame = nullptr; FieldEntry* fe = nullptr; AbstractSlot* slot = nullptr; bool trapped = false; };

    ResolvedSlot resolve_slot(const Ast::Expr* e, const SymbolicSlot& ss, FrameStack& fs,
                              size_t depth, bool require_cur_frame, bool require_direct) {
        if ((require_cur_frame && ss.frame_id != fs.cur().frame_id) ||
            (require_direct && !ss.field_path.empty())) {
            trap(e, Diagnostic::Kind::DerefUninitOrDropped, "invalid slot target", fs, depth);
            return {nullptr, nullptr, nullptr, true};
        }
        FrameEnv* f = fs.find(ss.frame_id);
        if (!f) {
            trap(e, Diagnostic::Kind::DerefUninitOrDropped, "access to dead frame slot", fs, depth);
            return {nullptr, nullptr, nullptr, true};
        }
        if (auto it = f->slot_vals.find(ss.offset); it != f->slot_vals.end() && it->second.alloc_id == ss.alloc_id)
            if (FieldEntry* fe = f->dyn.find_direct_slot(ss.offset)) return {f, fe, &it->second, false};
        if (f->is_closed_world()) {
            trap(e, Diagnostic::Kind::DerefUninitOrDropped, "access to dropped slot", fs, depth);
            return {f, nullptr, nullptr, true};
        }
        return {f, nullptr, nullptr, false};
    }

    EvalRes eval_expr(const Ast::Expr* expr, FrameStack& fs, size_t depth) {
        if (!expr) return {AbstractValue::top(), false};
        EvalRes res = std::visit(Utility::Overloaded{
            [&](const Ast::ValueExpr& ve) -> EvalRes {
                if (auto it = value_expr_cache_.find(expr); it != value_expr_cache_.end()) return {it->second, true};
                uint8_t* m = rt.mark();
                AbstractValue av = persist_val(rt, pool, intern_ast_value(rt, ve.value));
                rt.reset(m);
                return {value_expr_cache_.emplace(expr, std::move(av)).first->second, true};
            },
            [&](const Ast::SequenceExpr& seq) -> EvalRes {
                if (seq.items.empty()) return {AbstractValue::top(), false};
                bool pure = true;
                AbstractValue last = AbstractValue::top();
                for (const auto& item : seq.items) {
                    EvalRes r = eval_expr(item.get(), fs, depth);
                    pure = pure && r.pure;
                    if (fs.cur().flow != FlowState::Normal) return {AbstractValue::bottom(), false};
                    last = std::move(r.val);
                }
                return {std::move(last), pure};
            },
            [&](const Ast::BuiltinExpr& b) -> EvalRes { return eval_builtin(expr, b, fs, depth); },
        }, expr->node);
        record_expr(expr, res.val, res.pure);
        return res;
    }

    EvalRes eval_builtin(const Ast::Expr* expr, const Ast::BuiltinExpr& b, FrameStack& fs, size_t depth) {
        std::vector<EvalRes> args;
        args.reserve(b.args.size());
        bool args_pure = true;
        for (const auto& arg : b.args) {
            EvalRes r = eval_expr(arg.get(), fs, depth);
            args_pure = args_pure && r.pure;
            if (fs.cur().flow != FlowState::Normal) return {AbstractValue::bottom(), false};
            args.push_back(std::move(r));
        }

        const int arity = expected_arity(b.kind);
        if ((arity >= 0 && args.size() != static_cast<size_t>(arity)) ||
            (b.kind == Ast::BuiltinKind::Block && (args.size() < 2 || (args.size() - 2) % 3 != 0))) {
            return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "builtin arity mismatch", fs, depth);
        }

        const auto ptr_sl = sl_of(rt.shapes.pointer_shape);
        const auto raw1_sl = sl_of(rt.shapes.raw1_shape);
        const auto sym_sl = sl_of(rt.shapes.symbol_shape);

        using K = Ast::BuiltinKind;
        switch (b.kind) {
            case K::This:
                return {AbstractValue::sym_frame(fs.cur().frame_id, std::make_shared<const AbstractFrameShape>(fs.cur())), args_pure};
            case K::Caller:        return {AbstractValue::shaped(sl_of(rt.shapes.handle_shape)), args_pure};
            case K::In:            return {AbstractValue::shaped(ptr_sl), args_pure};
            case K::New: {
                fs.mark_external_effect();
                escape.mark_value_escaped(args[0].val);
                if (const Ast::Expr* body = resolve_ast_proto_expr(args[0].val);
                    body && !find_outermost_active(body).first) {
                    FrameStack coro_fs;
                    auto& cf = coro_fs.frames.emplace_back();
                    cf.frame_id = next_block_frame_id_++;
                    escape.mark_frame_escaped(cf.frame_id);
                    active_protos_.push_back(ActiveProto{body, true, false, false, true, dynamic_branch_depth_, 0, cf.frame_id, coro_fs.frames.size(), std::nullopt, std::nullopt});
                    eval_expr(body, coro_fs, depth + 1);
                    active_protos_.pop_back();
                }
                return {AbstractValue::shaped(sl_of(rt.shapes.handle_shape)), false};
            }
            case K::Destroy:       fs.mark_external_effect(); return {AbstractValue::shaped(raw1_sl), false};
            case K::CoroRootFrame: fs.mark_external_effect(); return {AbstractValue::shaped(ptr_sl), false};
            case K::Resume:        fs.mark_external_effect(); escape.mark_value_escaped(args[1].val); fs.weaken_all_mut(rt.shapes, &escape); return {unit_val(), false};

            case K::Shape: {
                const ShapeLayout* sl = args[0].val.shape_layout(rt.shapes);
                if (!sl) return {AbstractValue::shaped(ptr_sl), args_pure};
                return {push_const(pool, rt.shapes.pointer_shape, PointerLayout{addr_of(sl), rt.shapes.shape_meta, 0, {}}), args_pure};
            }
            case K::Proto: {
                if (const ShapeLayout* d_sl = args[0].val.shape_layout(rt.shapes);
                    d_sl && d_sl != sl_of(rt.shapes.proto_desc_shape)) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#proto arg not ProtoDesc", fs, depth);
                }
                if (auto did = read_const<uint64_t>(args[0].val, rt.shapes.proto_desc_shape)) {
                    if (const ProtoDescObject* desc = rt.proto_descs.get(*did)) {
                        const bool is_ffi_extern = std::holds_alternative<FfiExternDesc>(desc->payload);
                        if (is_ffi_extern) {
                            records[expr].may_trap_self = true;
                            fs.mark_external_effect();
                        }
                        return {AbstractValue::sym_proto(desc), args_pure && !is_ffi_extern};
                    }
                }
                fs.mark_external_effect();
                return {AbstractValue::shaped(sl_of(rt.shapes.prototype_shape)), false};
            }

            case K::Allocate:
            case K::AllocateVal: {
                auto mb = read_const<uint8_t>(args[1].val, rt.shapes.raw1_shape);
                const ShapeLayout* sl = nullptr;
                AbstractValue init;
                if (b.kind == K::Allocate) {
                    if (auto sp = read_const<PointerLayout>(args[0].val, rt.shapes.pointer_shape);
                        sp && rt.shapes.is_valid_shape_ptr(*sp)) {
                        sl = sl_of(sp->addr);
                        init = (sl->size == 0) ? AbstractValue::constant(Value{sp->addr, nullptr}) : AbstractValue::shaped(sl);
                    }
                } else {
                    sl = args[0].val.shape_layout(rt.shapes);
                    init = args[0].val;
                }
                if (sl && mb) {
                    uint32_t aid = 0;
                    const SlotState st = (b.kind == K::AllocateVal) ? SlotState::Live : SlotState::Uninitialized;
                    const uint64_t off = fs.cur().alloc_slot(addr_of(sl), st, *mb != 0, std::move(init), aid);
                    const SlotKey k = make_slot_key(fs.cur().frame_id, aid);
                    records[expr].record_slot_op(k, escape);
                    if (b.kind == K::AllocateVal) escape.record_store(k, args[0].val);
                    return {AbstractValue::sym_slot({fs.cur().frame_id, off, aid, {}, sl, static_cast<uint8_t>(*mb != 0)}), false};
                }
                mark_unknown_slot_op(expr, fs, b.kind == K::AllocateVal ? &args[0].val : nullptr);
                uint32_t aid = 0;
                const SlotState st = (b.kind == K::AllocateVal) ? SlotState::Live : SlotState::Uninitialized;
                const uint8_t mut_b = mb ? static_cast<uint8_t>(*mb != 0) : 1;
                const uint64_t off = fs.cur().alloc_slot(0, st, mut_b != 0, AbstractValue::top(), aid);
                fs.cur().has_untracked_layout = true;
                escape.mark_frame_escaped(fs.cur().frame_id);
                return {AbstractValue::sym_slot({fs.cur().frame_id, off, aid, {}, nullptr, mut_b}), false};
            }

            case K::Touch: {
                if (const ShapeLayout* p_sl = args[0].val.shape_layout(rt.shapes); p_sl && p_sl != ptr_sl) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#touch arg not Pointer", fs, depth);
                }
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    auto r = resolve_slot(expr, *ss, fs, depth, true, true);
                    if (r.trapped) return {AbstractValue::bottom(), false};
                    if (r.fe) {
                        if (r.fe->slot_state() == SlotState::Live)
                            return trap(expr, Diagnostic::Kind::DerefUninitOrDropped, "#touch on live slot", fs, depth);
                        r.frame->dyn.mark_slot_live(ss->offset);
                        if (ss->alloc_id != 0) records[expr].record_slot_op(make_slot_key(ss->frame_id, ss->alloc_id), escape);
                        else { records[expr].record_slot_op_unknown(escape); escape.mark_frame_escaped(ss->frame_id); }
                    } else {
                        mark_unknown_slot_op(expr, fs, &args[0].val);
                    }
                } else {
                    mark_unknown_slot_op(expr, fs);
                    for (const FieldEntry& fe : fs.cur().dyn.entries)
                        if (fe.slot_state() == SlotState::Uninitialized) { fs.cur().has_untracked_layout = true; break; }
                }
                return {unit_val(), false};
            }

            case K::Bind: {
                const ShapeLayout* s_sl = args[0].val.shape_layout(rt.shapes);
                const ShapeLayout* p_sl = args[1].val.shape_layout(rt.shapes);
                if ((s_sl && s_sl != sym_sl) || (p_sl && p_sl != ptr_sl)) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#bind invalid arg shape", fs, depth);
                }
                if (!s_sl || !p_sl) fs.mark_external_effect();
                auto sym = read_const<SymbolId>(args[0].val, rt.shapes.symbol_shape);
                const auto* ss = std::get_if<SymbolicSlot>(&args[1].val.data);
                auto& cur = fs.cur();
                if (sym && ss && ss->field_path.empty()) {
                    auto sit = cur.slot_vals.find(ss->offset);
                    const bool match = ss->frame_id == cur.frame_id && sit != cur.slot_vals.end() && sit->second.alloc_id == ss->alloc_id;
                    const FieldEntry* fe = match ? cur.dyn.find_direct_slot(ss->offset) : nullptr;
                    if (const FieldEntry* existing = cur.dyn.field(*sym)) {
                        if (auto esit = cur.slot_vals.find(existing->offset()); esit != cur.slot_vals.end()) {
                            escape.mark_slot_live(make_slot_key(cur.frame_id, esit->second.alloc_id));
                        }
                    }
                    if (!fe || fe->is_bound() || cur.dyn.field(*sym)) {
                        records[expr].record_slot_op_unknown(escape);
                        if (ss->alloc_id != 0) escape.mark_slot_live(make_slot_key(ss->frame_id, ss->alloc_id));
                        else escape.mark_frame_escaped(ss->frame_id);
                        const bool def_false = cur.is_closed_world() || cur.dyn.field(*sym) || (fe && fe->is_bound()) || ss->frame_id != cur.frame_id;
                        return {def_false ? push_const<uint8_t>(pool, rt.shapes.raw1_shape, 0) : AbstractValue::shaped(raw1_sl), false};
                    }
                    if (cur.has_untracked_binds) {
                        records[expr].record_slot_op_unknown(escape);
                        escape.mark_value_escaped(args[1].val);
                        return {AbstractValue::shaped(raw1_sl), false};
                    }
                    const bool ok = cur.dyn.bind(*sym, ss->offset, addr_of(ss->target_shape));
                    if (ok && ss->alloc_id != 0) records[expr].record_slot_op(make_slot_key(ss->frame_id, ss->alloc_id), escape);
                    else records[expr].record_slot_op_unknown(escape);
                    return {push_const<uint8_t>(pool, rt.shapes.raw1_shape, ok ? 1 : 0), false};
                }
                records[expr].record_slot_op_unknown(escape);
                // Non-direct-slot pointers (constant/arena pointers, frame pointers, nested field paths,
                // or null/shape-meta ShapedValues) can never refer to an unbound direct slot of `cur`.
                if (ss && (!ss->field_path.empty() || ss->frame_id != cur.frame_id)) {
                    return {push_const<uint8_t>(pool, rt.shapes.raw1_shape, 0), false};
                }
                if (std::holds_alternative<SymbolicFrame>(args[1].val.data) ||
                    read_const<PointerLayout>(args[1].val, rt.shapes.pointer_shape).has_value()) {
                    return {push_const<uint8_t>(pool, rt.shapes.raw1_shape, 0), false};
                }
                if (const auto* sv = std::get_if<ShapedValue>(&args[1].val.data); sv && sv->layout == ptr_sl) {
                    AbstractValue addr_av = field_at_idx(args[1].val, rt.shapes, ptr_sl, 0);
                    auto a0 = read_const<uint64_t>(addr_av, rt.shapes.raw8_shape);
                    const auto* asym = std::get_if<SymbolicAddr>(&addr_av.data);
                    if ((a0 && *a0 == 0) || (asym && asym->shape)) {
                        return {push_const<uint8_t>(pool, rt.shapes.raw1_shape, 0), false};
                    }
                }
                if (sym) {
                    if (const FieldEntry* existing = cur.dyn.field(*sym)) {
                        if (auto esit = cur.slot_vals.find(existing->offset()); esit != cur.slot_vals.end()) {
                            escape.mark_slot_live(make_slot_key(cur.frame_id, esit->second.alloc_id));
                        }
                        return {push_const<uint8_t>(pool, rt.shapes.raw1_shape, 0), false};
                    }
                }
                cur.has_untracked_layout = cur.has_untracked_binds = true;
                fs.mark_external_effect();
                escape.mark_frame_escaped(cur.frame_id);
                return {AbstractValue::shaped(raw1_sl), false};
            }

            case K::Drop: {
                if (const ShapeLayout* p_sl = args[0].val.shape_layout(rt.shapes); p_sl && p_sl != ptr_sl) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#drop arg not Pointer", fs, depth);
                }
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    auto r = resolve_slot(expr, *ss, fs, depth, false, true);
                    if (r.trapped) return {AbstractValue::bottom(), false};
                    if (r.fe) {
                        fs.mark_outer_mutation(ss->frame_id);
                        r.frame->drop_slot(ss->offset, addr_of(ss->target_shape));
                        if (ss->alloc_id != 0) records[expr].record_slot_op(make_slot_key(ss->frame_id, ss->alloc_id), escape);
                        else { records[expr].record_slot_op_unknown(escape); escape.mark_frame_escaped(ss->frame_id); }
                    } else {
                        mark_unknown_slot_op(expr, fs, &args[0].val);
                        if (r.frame) {
                            fs.mark_outer_mutation(ss->frame_id);
                            clobber_current_frame(*r.frame);
                        }
                    }
                } else {
                    mark_unknown_slot_op(expr, fs);
                    fs.clobber_all_frames(&escape);
                }
                return {unit_val(), false};
            }

            case K::Move: {
                if (const ShapeLayout* p_sl = args[0].val.shape_layout(rt.shapes); p_sl && p_sl != ptr_sl) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#move arg not Pointer", fs, depth);
                }
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    auto r = resolve_slot(expr, *ss, fs, depth, false, true);
                    if (r.trapped) return {AbstractValue::bottom(), false};
                    AbstractValue out = ss->target_shape ? AbstractValue::shaped(ss->target_shape) : AbstractValue::top();
                    if (ss->alloc_id != 0) escape.mark_slot_live(make_slot_key(ss->frame_id, ss->alloc_id));
                    else escape.mark_frame_escaped(ss->frame_id);
                    if (r.fe && r.slot) {
                        if (r.fe->slot_state() != SlotState::Live) {
                            return trap(expr, Diagnostic::Kind::DerefUninitOrDropped, "#move uninit slot", fs, depth);
                        }
                        fs.mark_outer_mutation(ss->frame_id);
                        out = read_field_at(r.slot->value, rt.shapes, ss->field_path, &escape);
                        r.frame->drop_slot(ss->offset, addr_of(ss->target_shape));
                    } else {
                        records[expr].may_trap_self = true;
                        fs.mark_external_effect();
                        if (r.fe) r.frame->drop_slot(ss->offset, addr_of(ss->target_shape));
                        else if (r.frame) {
                            fs.mark_outer_mutation(ss->frame_id);
                            clobber_current_frame(*r.frame);
                        }
                    }
                    return {std::move(out), false};
                }
                records[expr].may_trap_self = true;
                fs.clobber_all_frames(&escape);
                if (const auto* sv = std::get_if<ShapedValue>(&args[0].val.data); sv && sv->layout == ptr_sl) {
                    AbstractValue sp_av = field_at_idx(args[0].val, rt.shapes, ptr_sl, 1);
                    if (const auto* sp_sym = std::get_if<SymbolicAddr>(&sp_av.data); sp_sym && sp_sym->shape) {
                        return {AbstractValue::shaped(sp_sym->shape), false};
                    }
                }
                return {AbstractValue::top(), false};
            }

            case K::Field: {
                const ShapeLayout* p_sl = args[0].val.shape_layout(rt.shapes);
                const ShapeLayout* s_sl = args[1].val.shape_layout(rt.shapes);
                if ((p_sl && p_sl != ptr_sl) || (s_sl && s_sl != sym_sl)) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#field invalid arg shape", fs, depth);
                }
                if (!p_sl || !s_sl) fs.mark_external_effect();
                const bool pure = args_pure && p_sl == ptr_sl && s_sl == sym_sl;
                auto sym = read_const<SymbolId>(args[1].val, rt.shapes.symbol_shape);
                if (!sym) {
                    escape.mark_value_escaped(args[0].val);
                    return {AbstractValue::shaped(ptr_sl), pure};
                }
                if (auto p = read_const<PointerLayout>(args[0].val, rt.shapes.pointer_shape)) {
                    PointerLayout sub = shape_field_of(*p, *sym);
                    if (!sub.is_null() && sub.addr >= p->addr &&
                        is_host_ptr_field(rt.shapes, p->shape_ptr, sub.addr - p->addr)) {
                        return {AbstractValue::shaped(ptr_sl), pure};
                    }
                    return {push_const(pool, rt.shapes.pointer_shape, sub), pure};
                }
                if (const auto* sf = std::get_if<SymbolicFrame>(&args[0].val.data)) {
                    FrameEnv* f = fs.find(sf->frame_id);
                    if (!f || !sf->shape) {
                        escape.mark_frame_escaped(sf->frame_id);
                        return {AbstractValue::sym_slot({sf->frame_id, UINT64_MAX, 0, {}, nullptr, 1}), pure};
                    }
                    const FieldEntry* fe = sf->shape->dyn.field(*sym);
                    if (!fe) {
                        if (!sf->shape->has_untracked_binds) {
                            return {push_const(pool, rt.shapes.pointer_shape, PointerLayout{}), pure};
                        }
                        escape.mark_frame_escaped(sf->frame_id);
                        return {AbstractValue::sym_slot({sf->frame_id, UINT64_MAX, 0, {}, nullptr, 1}), pure};
                    }
                    const FieldEntry* live = f->dyn.find_direct_slot(fe->offset());
                    auto sit = f->slot_vals.find(fe->offset());
                    if (live && sit != f->slot_vals.end() && live->sub_shape_addr() == fe->sub_shape_addr() && live->mutability() == fe->mutability())
                        return {AbstractValue::sym_slot({sf->frame_id, fe->offset(), sit->second.alloc_id, {}, sl_of(fe->sub_shape_addr()), fe->mutability()}), pure};
                    escape.mark_frame_escaped(sf->frame_id);
                    return {AbstractValue::sym_slot({sf->frame_id, UINT64_MAX, 0, {}, nullptr, 1}), pure};
                }
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    if (!ss->target_shape) {
                        escape.mark_value_escaped(args[0].val);
                        return {AbstractValue::shaped(ptr_sl), pure};
                    }
                    const FieldEntry* arr = ss->target_shape->fields.entries_begin();
                    for (uint32_t i = 0; i < ss->target_shape->fields.count; ++i) {
                        if (arr[i].sym == *sym) {
                            SymbolicSlot next = *ss;
                            next.field_path.push_back(i);
                            next.target_shape = sl_of(arr[i].sub_shape_addr());
                            next.mutability = (ss->mutability && arr[i].mutability()) ? 1 : 0;
                            return {AbstractValue::sym_slot(std::move(next)), pure};
                        }
                    }
                    return {push_const(pool, rt.shapes.pointer_shape, PointerLayout{}), pure};
                }
                if (const auto* sv = std::get_if<ShapedValue>(&args[0].val.data); sv && sv->layout == ptr_sl) {
                    AbstractValue sp_av = field_at_idx(args[0].val, rt.shapes, ptr_sl, 1);
                    if (const auto* sp_sym = std::get_if<SymbolicAddr>(&sp_av.data); sp_sym && sp_sym->shape) {
                        const ShapeLayout* target_sl = sp_sym->shape;
                        const FieldEntry* arr = target_sl->fields.entries_begin();
                        for (uint32_t i = 0; i < target_sl->fields.count; ++i) {
                            if (arr[i].sym == *sym) {
                                const ShapeLayout* sub_sl = sl_of(arr[i].sub_shape_addr());
                                AbstractValue addr_av = field_at_idx(args[0].val, rt.shapes, ptr_sl, 0);
                                AbstractValue mut_av = field_at_idx(args[0].val, rt.shapes, ptr_sl, 2);
                                auto base_mut = read_const<uint8_t>(mut_av, rt.shapes.raw1_shape);
                                const uint8_t res_mut = (base_mut && *base_mut != 0 && arr[i].mutability()) ? 1 : 0;
                                if (const auto* base_sym = std::get_if<SymbolicAddr>(&addr_av.data);
                                    base_sym && base_sym->shape && rt.shapes.owns(addr_of(base_sym->shape)) &&
                                    !is_host_ptr_field(rt.shapes, addr_of(target_sl), arr[i].offset())) {
                                    PointerLayout sub{addr_of(base_sym->shape) + arr[i].offset(),
                                                      arr[i].sub_shape_addr(), res_mut, {}};
                                    return {push_const(pool, rt.shapes.pointer_shape, sub), pure};
                                }
                                std::vector<ShapedField> kf;
                                kf.emplace_back(1u, AbstractValue::sym_addr(sub_sl));
                                if (base_mut) kf.emplace_back(2u, push_const<uint8_t>(pool, rt.shapes.raw1_shape, res_mut));
                                return {AbstractValue::shaped(ptr_sl, std::move(kf)), pure};
                            }
                        }
                        return {push_const(pool, rt.shapes.pointer_shape, PointerLayout{}), pure};
                    }
                }
                return {AbstractValue::shaped(ptr_sl), pure};
            }

            case K::Deref: {
                if (const ShapeLayout* p_sl = args[0].val.shape_layout(rt.shapes); p_sl && p_sl != ptr_sl) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#deref arg not Pointer", fs, depth);
                }
                if (auto p = read_const<PointerLayout>(args[0].val, rt.shapes.pointer_shape)) {
                    if (p->is_null()) return trap(expr, Diagnostic::Kind::DerefNullPtr, "#deref null pointer", fs, depth);
                    if (p->shape_ptr != 0 && rt.shapes.owns(p->shape_ptr) && p->addr != 0) {
                        try {
                            uint8_t* m = rt.mark();
                            AbstractValue av = persist_val(rt, pool, rt.deref(*p));
                            rt.reset(m);
                            return {std::move(av), args_pure};
                        } catch (const std::runtime_error&) {
                            records[expr].may_trap_self = true;
                            fs.mark_external_effect();
                            return {AbstractValue::shaped(sl_of(p->shape_ptr)), false};
                        }
                    }
                    records[expr].may_trap_self = true;
                    fs.mark_external_effect();
                    return {AbstractValue::top(), false};
                }
                if (const auto* sf = std::get_if<SymbolicFrame>(&args[0].val.data)) {
                    records[expr].may_trap_self = true;
                    fs.mark_external_effect();
                    escape.mark_frame_escaped(sf->frame_id);
                    return {AbstractValue::top(), false};
                }
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    // Keep slot live this round; if #deref folds to a constant, the next round reclaims it.
                    if (ss->alloc_id != 0) escape.mark_slot_live(make_slot_key(ss->frame_id, ss->alloc_id));
                    else escape.mark_frame_escaped(ss->frame_id);
                    auto r = resolve_slot(expr, *ss, fs, depth, false, false);
                    if (r.trapped) return {AbstractValue::bottom(), false};
                    if (!r.fe || !r.slot) {
                        records[expr].may_trap_self = true;
                        fs.mark_external_effect();
                        return {ss->target_shape ? AbstractValue::shaped(ss->target_shape) : AbstractValue::top(), false};
                    }
                    if (r.fe->slot_state() != SlotState::Live) return trap(expr, Diagnostic::Kind::DerefUninitOrDropped, "#deref uninit slot", fs, depth);
                    return {read_field_at(r.slot->value, rt.shapes, ss->field_path, &escape), args_pure};
                }
                if (const auto* sv = std::get_if<ShapedValue>(&args[0].val.data); sv && sv->layout == ptr_sl) {
                    AbstractValue addr_av = field_at_idx(args[0].val, rt.shapes, ptr_sl, 0);
                    AbstractValue sp_av = field_at_idx(args[0].val, rt.shapes, ptr_sl, 1);
                    if (auto a0 = read_const<uint64_t>(addr_av, rt.shapes.raw8_shape); a0 && *a0 == 0) {
                        return trap(expr, Diagnostic::Kind::DerefNullPtr, "#deref null pointer", fs, depth);
                    }
                    if (const auto* base_sym = std::get_if<SymbolicAddr>(&addr_av.data);
                        base_sym && base_sym->shape && rt.shapes.owns(addr_of(base_sym->shape))) {
                        if (const auto* sp_sym = std::get_if<SymbolicAddr>(&sp_av.data);
                            sp_sym && sp_sym->shape && rt.shapes.owns(addr_of(sp_sym->shape))) {
                            try {
                                uint8_t* m = rt.mark();
                                AbstractValue av = persist_val(
                                    rt, pool, rt.deref(PointerLayout{addr_of(base_sym->shape),
                                                                     addr_of(sp_sym->shape), 0, {}}));
                                rt.reset(m);
                                return {std::move(av), args_pure};
                            } catch (const std::runtime_error&) {
                                records[expr].may_trap_self = true;
                                fs.mark_external_effect();
                                return {AbstractValue::shaped(sp_sym->shape), false};
                            }
                        }
                    }
                    records[expr].may_trap_self = true;
                    fs.mark_external_effect();
                    if (const auto* sp_sym = std::get_if<SymbolicAddr>(&sp_av.data); sp_sym && sp_sym->shape) {
                        return {AbstractValue::shaped(sp_sym->shape), false};
                    }
                }
                records[expr].may_trap_self = true;
                fs.mark_external_effect();
                return {AbstractValue::top(), false};
            }

            case K::Write: {
                if (const ShapeLayout* p_sl = args[0].val.shape_layout(rt.shapes); p_sl && p_sl != ptr_sl) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#write target not Pointer", fs, depth);
                }
                const ShapeLayout* val_sl = args[1].val.shape_layout(rt.shapes);
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    if (ss->target_shape && val_sl && ss->target_shape != val_sl) {
                        return trap(expr, Diagnostic::Kind::WriteShapeMismatch, "#write shape mismatch", fs, depth);
                    }
                    auto r = resolve_slot(expr, *ss, fs, depth, false, false);
                    if (r.trapped) return {AbstractValue::bottom(), false};
                    if (!r.fe || !r.slot) {
                        mark_unknown_slot_op(expr, fs, &args[0].val, &args[1].val);
                        fs.weaken_all_mut(rt.shapes, &escape);
                        return {unit_val(), false};
                    }
                    fs.mark_outer_mutation(ss->frame_id);
                    const SlotKey k = make_slot_key(ss->frame_id, ss->alloc_id);
                    if (ss->alloc_id != 0) records[expr].record_slot_op(k, escape);
                    else records[expr].record_slot_op_unknown(escape);
                    if (escape.is_slot_escaped(k)) {
                        escape.mark_value_escaped(args[1].val);
                    } else if (ss->alloc_id != 0) {
                        escape.record_store(k, args[1].val);
                    }
                    if (ss->field_path.empty()) {
                        if (r.fe->slot_state() == SlotState::Live && !r.fe->mutability()) {
                            return trap(expr, Diagnostic::Kind::WriteToImmutable, "#write to immutable slot", fs, depth);
                        }
                        r.frame->dyn.mark_slot_live(ss->offset);
                        r.slot->value = (args[1].val.is_top() && ss->target_shape) ? AbstractValue::shaped(ss->target_shape) : args[1].val;
                    } else {
                        if (r.fe->slot_state() != SlotState::Live) return trap(expr, Diagnostic::Kind::DerefUninitOrDropped, "#write uninit sub-field", fs, depth);
                        if (ss->mutability == 0) return trap(expr, Diagnostic::Kind::WriteToImmutable, "#write immutable sub-field", fs, depth);
                        r.slot->value = write_field_at(pool, opts, r.slot->value, rt.shapes, ss->field_path, args[1].val, 0, &escape);
                    }
                    return {unit_val(), false};
                }
                mark_unknown_slot_op(expr, fs, &args[0].val, &args[1].val);
                if (auto p = read_const<PointerLayout>(args[0].val, rt.shapes.pointer_shape)) {
                    if (p->is_null()) return trap(expr, Diagnostic::Kind::DerefNullPtr, "#write null pointer", fs, depth);
                    if (p->mutability == 0) return trap(expr, Diagnostic::Kind::WriteToImmutable, "#write immutable pointer", fs, depth);
                }
                fs.weaken_all_mut(rt.shapes, &escape);
                return {unit_val(), false};
            }

            case K::Break:
                fs.cur().break_acc = join_values(rt.shapes, opts, fs.cur().break_acc, args[0].val, 0, &escape);
                fs.cur().flow = FlowState::Broke;
                return {AbstractValue::bottom(), false};

            case K::Evaluate: {
                if (const ShapeLayout* s = args[0].val.shape_layout(rt.shapes);
                    s && s != sl_of(rt.shapes.prototype_shape)) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#evaluate arg not Prototype", fs, depth);
                }
                EvalRes r = eval_proto(expr, args[0].val, fs, depth);
                return {std::move(r.val), args_pure && r.pure};
            }

            case K::Branch: return eval_branch(expr, args, args_pure, fs, depth);
            case K::Block:  return eval_block(expr, args, fs, depth);
        }
        return {AbstractValue::top(), false};
    }

    EvalRes eval_branch(const Ast::Expr* expr, const std::vector<EvalRes>& args,
                        bool args_pure, FrameStack& fs, size_t depth) {
        const auto raw1_sl = sl_of(rt.shapes.raw1_shape);
        const auto proto_sl = sl_of(rt.shapes.prototype_shape);
        const ShapeLayout *c_sl = args[0].val.shape_layout(rt.shapes),
                          *t_sl = args[1].val.shape_layout(rt.shapes),
                          *e_sl = args[2].val.shape_layout(rt.shapes);
        if ((c_sl && c_sl != raw1_sl) || (t_sl && t_sl != proto_sl) || (e_sl && e_sl != proto_sl)) {
            return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#branch invalid arg shape", fs, depth);
        }
        const bool c_ok = c_sl == raw1_sl, t_ok = t_sl == proto_sl, e_ok = e_sl == proto_sl;
        auto rec_br = [&](BranchDec d) {
            auto& r = records[expr];
            r.branch_dec = (r.branch_dec == BranchDec::Unvisited) ? d
                         : (r.branch_dec == d ? d : BranchDec::KeepOriginal);
            r.cond_raw1 = r.cond_raw1 && c_ok;
            r.then_proto = r.then_proto && t_ok;
            r.else_proto = r.else_proto && e_ok;
        };

        if (!c_ok || !t_ok || !e_ok) fs.mark_external_effect();
        if (auto cond = read_const<uint8_t>(args[0].val, rt.shapes.raw1_shape)) {
            rec_br(*cond != 0 ? BranchDec::FoldToThen : BranchDec::FoldToElse);
            EvalRes arm = eval_proto(expr, *cond != 0 ? args[1].val : args[2].val, fs, depth);
            return {std::move(arm.val), args_pure && c_ok && t_ok && e_ok && arm.pure};
        }
        rec_br(BranchDec::KeepOriginal);
        ++dynamic_branch_depth_;
        FrameStack t_fs = fs, e_fs = fs;
        EvalRes t_res = eval_proto(expr, args[1].val, t_fs, depth + 1);
        EvalRes e_res = eval_proto(expr, args[2].val, e_fs, depth + 1);
        --dynamic_branch_depth_;
        AbstractValue merged = merge_branch_stacks(rt.shapes, opts, fs, t_fs, e_fs, t_res.val, e_res.val, &escape);
        return {std::move(merged), args_pure && c_ok && t_ok && e_ok && t_res.pure && e_res.pure && fs.cur().flow == FlowState::Normal};
    }

    EvalRes eval_block(const Ast::Expr* block_expr, const std::vector<EvalRes>& args, FrameStack& fs, size_t depth) {
        const auto ptr_sl = sl_of(rt.shapes.pointer_shape);
        const Ast::Expr* body = resolve_ast_proto_expr(args[0].val);
        auto is_mut = read_const<uint8_t>(args[1].val, rt.shapes.raw1_shape);
        const uint32_t child_fid = frame_id_for_block(block_expr, fs);
        if (!body) {
            has_unknown_call_ = true;
            records[block_expr].block_fold_dec = BlockFoldDec::KeepOriginal;
            for (size_t i = 2; i < args.size(); i += 3) escape.mark_value_escaped(args[i + 1].val);
            escape.mark_frame_escaped(child_fid);
            fs.clobber_all_frames(&escape);
            fs.cur().alloc_unknown_placeholder();
            record_frame_summary(block_expr, FrameSummary{block_expr, child_fid, false, 0, 1, nullptr, {}, {}, {}, nullptr, true});
            return {AbstractValue::shaped(ptr_sl), false};
        }

        std::vector<uint64_t> seed_offsets;
        std::vector<const ShapeLayout*> seed_shapes;
        auto make_child = [&](bool widen_seeds, const FrameEnv* rec_frame) {
            FrameEnv c;
            c.frame_id = child_fid;
            seed_offsets.clear();
            seed_shapes.clear();
            for (size_t i = 2; i < args.size(); i += 3) {
                auto sym = read_const<SymbolId>(args[i].val, rt.shapes.symbol_shape);
                auto sm = read_const<uint8_t>(args[i + 2].val, rt.shapes.raw1_shape);
                const ShapeLayout* seed_sl = args[i + 1].val.shape_layout(rt.shapes);
                if (sym && sm && !c.has_untracked_binds && c.dyn.field(*sym) == nullptr) {
                    if (seed_sl) {
                        uint32_t aid = 0;
                        AbstractValue sval = args[i + 1].val;
                        bool widened = false;
                        if (widen_seeds && seed_sl->size > 0) {
                            bool invariant = false;
                            if (rec_frame) {
                                if (const FieldEntry* rfe = rec_frame->dyn.field(*sym)) {
                                    if (auto rit = rec_frame->slot_vals.find(rfe->offset()); rit != rec_frame->slot_vals.end()) {
                                        if (abstract_values_equal(rt.shapes, sval, rit->second.value)) {
                                            invariant = true;
                                        }
                                    }
                                }
                            }
                            if (!invariant) {
                                escape.mark_value_escaped(args[i + 1].val);
                                sval = AbstractValue::shaped(seed_sl);
                                widened = true;
                            }
                        }
                        const uint64_t off = c.alloc_slot(addr_of(seed_sl), SlotState::Live, *sm != 0, std::move(sval), aid);
                        // Block seed arguments are never stripped by dead-slot rewriting, so
                        // keeping seed slots live prevents dropping a `#drop` on a seed that
                        // would otherwise remain bound when the frame closes or rebinds.
                        escape.mark_slot_live(make_slot_key(c.frame_id, aid));
                        if (!widened) escape.record_store(make_slot_key(c.frame_id, aid), args[i + 1].val);
                        (void)c.dyn.bind(*sym, off, addr_of(seed_sl));
                        seed_offsets.push_back(off);
                        seed_shapes.push_back(seed_sl);
                    } else {
                        escape.mark_value_escaped(args[i + 1].val);
                        uint32_t aid = 0;
                        const uint64_t off = c.alloc_slot(0, SlotState::Live, *sm != 0, AbstractValue::top(), aid);
                        escape.mark_slot_live(make_slot_key(c.frame_id, aid));
                        (void)c.dyn.bind(*sym, off, 0);
                        c.has_untracked_layout = true;
                    }
                } else {
                    escape.mark_value_escaped(args[i + 1].val);
                    c.has_untracked_layout = true;
                    c.has_untracked_binds = true;
                    c.has_external_effect = true;
                    c.alloc_unknown_placeholder();
                }
            }
            return c;
        };

        auto [outer_act, rec_count] = find_outermost_active(body);
        const bool is_outermost = (outer_act == nullptr);
        if (!is_outermost) {
            const bool can_unroll = !outer_act->in_fixpoint && rec_count < kMaxConstUnroll &&
                                    outer_act->unroll_steps < kMaxUnrollSteps &&
                                    dynamic_branch_depth_ == outer_act->entry_dyn_depth &&
                                    depth < kMaxUnrollDepth;
            if (can_unroll) {
                for (auto& ap_e : active_protos_) ++ap_e.unroll_steps;
            }
            if (!can_unroll) {
                records[block_expr].block_fold_dec = BlockFoldDec::KeepOriginal;
                for (size_t i = 2; i < args.size(); i += 3) escape.mark_value_escaped(args[i + 1].val);
                outer_act->hit_rec = true;
                FrameEnv rec_child = make_child(false, nullptr);
                if (!outer_act->rec_call_frame) {
                    outer_act->rec_call_frame = std::move(rec_child);
                } else {
                    widen_frame_slots_for_recursion(*outer_act->rec_call_frame, &rec_child);
                }
                fs.cur().flow = FlowState::Diverged;
                return {AbstractValue::bottom(), false};
            }
        }

        FrameStack saved_fs;
        if (is_outermost) saved_fs = fs;
        fs.frames.push_back(make_child(false, nullptr));
        active_protos_.push_back(ActiveProto{body, true, false, false, false, dynamic_branch_depth_, 0,
                                             fs.cur().frame_id, fs.frames.size(), std::nullopt, std::nullopt});
        eval_expr(body, fs, is_outermost ? depth : depth + 1);
        ActiveProto blk_act = std::move(active_protos_.back());
        active_protos_.pop_back();
        FrameEnv done = std::move(fs.frames.back());
        fs.frames.pop_back();

        if (is_outermost && blk_act.hit_rec) {
            fs = std::move(saved_fs);
            fs.weaken_all_mut(rt.shapes, &escape);
            fs.frames.push_back(make_child(true, blk_act.rec_call_frame ? &*blk_act.rec_call_frame : nullptr));
            active_protos_.push_back(ActiveProto{body, true, false, false, true, dynamic_branch_depth_, 0,
                                                 fs.cur().frame_id, fs.frames.size(), std::nullopt, std::nullopt});
            eval_expr(body, fs, depth);
            active_protos_.pop_back();
            done = std::move(fs.frames.back());
            fs.frames.pop_back();
            done.has_external_effect = true;
        }

        if (!done.is_closed_world() || done.flow == FlowState::Diverged) {
            escape.mark_frame_escaped(done.frame_id);
        }
        const bool blk_escaped = !done.is_closed_world() || escape.is_frame_escaped(done.frame_id);
        FrameSummary fsum{block_expr, done.frame_id, done.is_closed_world(), done.dyn.peak_size,
                          done.dyn.open_shape.align ? done.dyn.open_shape.align : 1, nullptr, {},
                          done.is_closed_world() ? std::move(seed_offsets) : std::vector<uint64_t>{},
                          done.is_closed_world() ? std::move(seed_shapes) : std::vector<const ShapeLayout*>{},
                          done.break_acc.shape_layout(rt.shapes), blk_escaped};

        if (done.flow == FlowState::Diverged && done.break_acc.is_bottom()) {
            records[block_expr].block_fold_dec = BlockFoldDec::KeepOriginal;
            escape.mark_frame_escaped(done.frame_id);
            escape.mark_frame_escaped(fs.cur().frame_id);
            fsum.frame_escaped = true;
            record_frame_summary(block_expr, std::move(fsum));
            fs.cur().flow = FlowState::Diverged;
            return {AbstractValue::bottom(), false};
        }

        AbstractValue bval = done.break_acc;
        if (done.flow == FlowState::Normal) {
            for (const FieldEntry& fe : done.dyn.entries) {
                if (fe.is_bound() && fe.slot_state() == SlotState::Live) {
                    if (auto sit = done.slot_vals.find(fe.offset()); sit != done.slot_vals.end()) {
                        escape.mark_slot_live(make_slot_key(done.frame_id, sit->second.alloc_id));
                    }
                }
            }
            CloseOutcome closed = close_static_frame(rt, pool, opts, done);
            if (fsum.is_static_layout && closed.closed.shape) {
                fsum.closed_shape = closed.closed.shape;
                fsum.closed_src_offsets = std::move(closed.closed.src_offsets);
            }
            bval = join_values(rt.shapes, opts, done.break_acc, closed.value, 0, &escape);
        }
        if (value_references_frame(bval, done.frame_id)) {
            escape.mark_frame_escaped(done.frame_id);
            fsum.frame_escaped = true;
        }
        record_frame_summary(block_expr, std::move(fsum));

        const bool block_ext = done.has_external_effect || !is_mut.has_value() || done.flow == FlowState::Diverged;
        if (block_ext) fs.mark_external_effect();
        {
            auto& brec = records[block_expr];
            const bool can_fold = !block_ext && bval.is_const();
            const uint8_t mut_b = is_mut ? static_cast<uint8_t>(*is_mut != 0) : 0;
            if (!can_fold) {
                brec.block_fold_dec = BlockFoldDec::KeepOriginal;
            } else if (brec.block_fold_dec == BlockFoldDec::Unvisited) {
                brec.block_fold_dec = BlockFoldDec::FoldToAllocVal;
                brec.block_fold_val = bval;
                brec.block_fold_mut = mut_b;
            } else if (brec.block_fold_dec == BlockFoldDec::FoldToAllocVal) {
                if (brec.block_fold_mut != mut_b || !abstract_values_equal(rt.shapes, brec.block_fold_val, bval)) {
                    brec.block_fold_dec = BlockFoldDec::KeepOriginal;
                }
            }
        }

        if (const ShapeLayout* res_sl = bval.shape_layout(rt.shapes); res_sl && is_mut) {
            uint32_t aid = 0;
            const uint64_t off = fs.cur().alloc_slot(addr_of(res_sl), SlotState::Live, *is_mut != 0, bval, aid);
            escape.record_store(make_slot_key(fs.cur().frame_id, aid), bval);
            return {AbstractValue::sym_slot({fs.cur().frame_id, off, aid, {}, res_sl, static_cast<uint8_t>(*is_mut != 0)}), false};
        }
        fs.mark_external_effect();
        escape.mark_value_escaped(bval);
        uint32_t aid = 0;
        const uint8_t mut_b = is_mut ? static_cast<uint8_t>(*is_mut != 0) : 1;
        const uint64_t off = fs.cur().alloc_slot(0, SlotState::Live, mut_b != 0, AbstractValue::top(), aid);
        fs.cur().has_untracked_layout = true;
        escape.mark_frame_escaped(fs.cur().frame_id);
        return {AbstractValue::sym_slot({fs.cur().frame_id, off, aid, {}, nullptr, mut_b}), false};
    }

    const Ast::Expr* resolve_ast_proto_expr(const AbstractValue& pval) const noexcept {
        if (const auto* sp = std::get_if<SymbolicProto>(&pval.data); sp && sp->desc) {
            if (const auto* ap = std::get_if<AstProtoDesc>(&sp->desc->payload)) return ap->ast.get();
        }
        return nullptr;
    }

    void widen_frame_slots_for_recursion(FrameEnv& dst, const FrameEnv* rec_frame) {
        if (!rec_frame) {
            for (auto& [_, slot] : dst.slot_vals) {
                if (const ShapeLayout* sl = slot.value.shape_layout(rt.shapes); sl && sl->size > 0) {
                    escape.mark_value_escaped(slot.value);
                    slot.value = AbstractValue::shaped(sl);
                } else if (!slot.value.shape_layout(rt.shapes)) {
                    escape.mark_value_escaped(slot.value);
                    slot.value = AbstractValue::top();
                }
            }
            return;
        }
        std::unordered_map<uint64_t, SymbolId> off_to_sym;
        for (const FieldEntry& fe : dst.dyn.entries) {
            if (fe.is_bound()) off_to_sym.emplace(fe.offset(), fe.sym);
        }
        for (auto& [off, slot] : dst.slot_vals) {
            bool matched = false;
            if (auto sit = off_to_sym.find(off); sit != off_to_sym.end()) {
                if (const FieldEntry* rfe = rec_frame->dyn.field(sit->second)) {
                    if (auto rit = rec_frame->slot_vals.find(rfe->offset()); rit != rec_frame->slot_vals.end()) {
                        AbstractValue joined = join_values(rt.shapes, opts, slot.value, rit->second.value, 0, &escape);
                        if (!abstract_values_equal(rt.shapes, slot.value, joined)) {
                            escape.mark_value_escaped(slot.value);
                            escape.mark_value_escaped(rit->second.value);
                            if (const ShapeLayout* sl = joined.shape_layout(rt.shapes); sl && sl->size > 0) {
                                slot.value = AbstractValue::shaped(sl);
                            } else {
                                slot.value = joined;
                            }
                        }
                        matched = true;
                    }
                }
            }
            if (!matched) {
                if (const ShapeLayout* sl = slot.value.shape_layout(rt.shapes); sl && sl->size > 0) {
                    escape.mark_value_escaped(slot.value);
                    slot.value = AbstractValue::shaped(sl);
                } else if (!slot.value.shape_layout(rt.shapes)) {
                    escape.mark_value_escaped(slot.value);
                    slot.value = AbstractValue::top();
                }
            }
        }
    }

    void clobber_current_frame(FrameEnv& f) {
        escape.mark_frame_escaped(f.frame_id);
        for (auto& [_, slot] : f.slot_vals) {
            escape.mark_value_escaped(slot.value);
            const ShapeLayout* sl = slot.value.shape_layout(rt.shapes);
            slot.value = sl ? AbstractValue::shaped(sl) : AbstractValue::top();
        }
        f.has_untracked_layout = true;
        f.has_untracked_binds = true;
        f.has_external_effect = true;
        f.alloc_unknown_placeholder();
    }

    EvalRes eval_ast_proto_body(const Ast::Expr* body, FrameStack& fs, size_t depth) {
        auto [outer_act, rec_count] = find_outermost_active(body);
        if (outer_act) {
            const bool same_frame = !outer_act->is_block &&
                                    fs.cur().frame_id == outer_act->entry_frame_id &&
                                    fs.frames.size() == outer_act->entry_stack_depth;
            const bool can_unroll = !outer_act->in_fixpoint && rec_count < kMaxConstUnroll &&
                                    outer_act->unroll_steps < kMaxUnrollSteps &&
                                    dynamic_branch_depth_ == outer_act->entry_dyn_depth &&
                                    depth < kMaxUnrollDepth;
            if (can_unroll) {
                for (auto& ap_e : active_protos_) ++ap_e.unroll_steps;
            }
            if (!can_unroll) {
                if (same_frame) {
                    outer_act->hit_rec = true;
                    if (fs.cur().flow == FlowState::Normal) {
                        if (!outer_act->back_acc) outer_act->back_acc = fs;
                        else join_loop_stacks(rt.shapes, opts, *outer_act->back_acc, fs, false, &escape);
                    }
                    fs.cur().flow = FlowState::Diverged;
                    return {AbstractValue::bottom(), false};
                }
                if (outer_act->is_block) {
                    outer_act->hit_rec = true;
                    fs.cur().flow = FlowState::Diverged;
                    return {AbstractValue::bottom(), false};
                }
                // Cross-frame recursion of an #evaluate'd proto (entered via a nested #block):
                // not a back-edge into outer_act's frame. Summarize conservatively in the
                // current frame without corrupting outer_act's loop fixpoint or immutable ancestors.
                outer_act->hit_cross_frame_rec = true;
                if (!outer_act->rec_call_frame) {
                    outer_act->rec_call_frame = fs.cur();
                } else {
                    widen_frame_slots_for_recursion(*outer_act->rec_call_frame, &fs.cur());
                }
                fs.mark_external_effect();
                fs.weaken_all_mut(rt.shapes, &escape);
                clobber_current_frame(fs.cur());
                fs.cur().break_acc = AbstractValue::top();
                return {AbstractValue::top(), false};
            }
            active_protos_.push_back(ActiveProto{body, false, false, false, false, dynamic_branch_depth_, 0,
                                                 fs.cur().frame_id, fs.frames.size(), std::nullopt, std::nullopt});
            EvalRes r = eval_expr(body, fs, depth + 1);
            active_protos_.pop_back();
            return {std::move(r.val), r.pure && fs.cur().flow == FlowState::Normal};
        }

        constexpr int kMaxFixpointIters = 4;
        FrameStack iter_in = fs;
        FrameStack cur_fs = iter_in;
        active_protos_.push_back(ActiveProto{body, false, false, false, false, dynamic_branch_depth_, 0,
                                             cur_fs.cur().frame_id, cur_fs.frames.size(), std::nullopt, std::nullopt});
        EvalRes r = eval_expr(body, cur_fs, depth);
        ActiveProto act = std::move(active_protos_.back());
        active_protos_.pop_back();
        if (!act.hit_rec) {
            if (act.hit_cross_frame_rec) {
                FrameStack widened_fs = iter_in;
                widened_fs.weaken_all_mut(rt.shapes, &escape);
                widen_frame_slots_for_recursion(widened_fs.cur(), act.rec_call_frame ? &*act.rec_call_frame : nullptr);
                active_protos_.push_back(ActiveProto{body, false, false, false, true, dynamic_branch_depth_, 0,
                                                     widened_fs.cur().frame_id, widened_fs.frames.size(), std::nullopt, std::nullopt});
                EvalRes rw = eval_expr(body, widened_fs, depth);
                active_protos_.pop_back();
                cur_fs.weaken_all_mut(rt.shapes, &escape);
                cur_fs.cur().break_acc = join_values(rt.shapes, opts, cur_fs.cur().break_acc,
                                                     widened_fs.cur().break_acc, 0, &escape);
                r.val = join_values(rt.shapes, opts, r.val, rw.val, 0, &escape);
                fs = std::move(cur_fs);
                fs.mark_external_effect();
                return {std::move(r.val), false};
            }
            fs = std::move(cur_fs);
            return {std::move(r.val), r.pure && fs.cur().flow == FlowState::Normal};
        }

        bool converged = false;
        for (int iter = 0; iter < kMaxFixpointIters; ++iter) {
            if (!act.back_acc) { converged = true; break; }
            FrameStack next_in = iter_in;
            join_loop_stacks(rt.shapes, opts, next_in, *act.back_acc, iter >= 1, &escape);
            if (frame_stacks_equal(rt.shapes, iter_in, next_in)) { converged = true; break; }
            iter_in = std::move(next_in);
            cur_fs = iter_in;
            active_protos_.push_back(ActiveProto{body, false, false, false, true, dynamic_branch_depth_, 0,
                                                 cur_fs.cur().frame_id, cur_fs.frames.size(), std::nullopt, std::nullopt});
            r = eval_expr(body, cur_fs, depth);
            act = std::move(active_protos_.back());
            active_protos_.pop_back();
        }
        if (!converged) {
            iter_in.weaken_all_mut(rt.shapes, &escape);
            clobber_current_frame(iter_in.cur());
            cur_fs = std::move(iter_in);
            active_protos_.push_back(ActiveProto{body, false, false, false, true, dynamic_branch_depth_, 0,
                                                 cur_fs.cur().frame_id, cur_fs.frames.size(), std::nullopt, std::nullopt});
            r = eval_expr(body, cur_fs, depth);
            active_protos_.pop_back();
        }
        fs = std::move(cur_fs);
        fs.mark_external_effect();
        return {std::move(r.val), false};
    }

    EvalRes eval_proto(const Ast::Expr* site, const AbstractValue& pval, FrameStack& fs, size_t depth) {
        if (const auto* sp = std::get_if<SymbolicProto>(&pval.data); sp && sp->desc) {
            return std::visit(Utility::Overloaded{
                [&](const IntrinsicDesc& id) -> EvalRes { return eval_intrinsic_abs(site, id.spec, fs, depth); },
                [&](const AstProtoDesc& ap) -> EvalRes {
                    if (!ap.ast) return {AbstractValue::top(), false};
                    return eval_ast_proto_body(ap.ast.get(), fs, depth);
                },
                [&](const FfiBindPtrDesc&) -> EvalRes {
                    fs.mark_external_effect();
                    escape.mark_frame_escaped(fs.cur().frame_id);
                    return {AbstractValue::shaped(sl_of(rt.shapes.prototype_shape)), false};
                },
                [&](const FfiExternDesc& fe) -> EvalRes {
                    fs.mark_external_effect();
                    escape.mark_frame_escaped(fs.cur().frame_id);
                    for (const auto& [_, slot] : fs.cur().slot_vals) escape.mark_value_escaped(slot.value);
                    fs.weaken_all_mut(rt.shapes, &escape);
                    uint64_t ret_addr = fe.binding.ret_shape_addr;
                    return {ret_addr ? AbstractValue::shaped(sl_of(ret_addr)) : AbstractValue::top(), false};
                },
                [&](const AotFnDesc&) -> EvalRes {
                    has_unknown_call_ = true;
                    fs.clobber_all_frames(&escape);
                    return {AbstractValue::top(), false};
                },
            }, sp->desc->payload);
        }
        has_unknown_call_ = true;
        fs.clobber_all_frames(&escape);
        return {AbstractValue::top(), false};
    }

    // ========================================================================
    // 3. All 6 Core Intrinsic Classes (SSOT via Runtime::intrinsic_signature)
    // ========================================================================

    std::optional<Diagnostic::Kind> check_int_ub(const IntBinOp& op, Value av, Value bv) const noexcept {
        auto run = [&]<typename U>() -> std::optional<Diagnostic::Kind> {
            U a = 0, b = 0;
            std::memcpy(&a, av.ptr, sizeof(U));
            std::memcpy(&b, bv.ptr, sizeof(U));
            using K = IntBinKind;
            if ((op.op == K::SDiv || op.op == K::SRem) && (!scalar_div_nonzero(b) || !scalar_sdiv_no_overflow(a, b)))
                return Diagnostic::Kind::DivByZero;
            if ((op.op == K::UDiv || op.op == K::URem) && !scalar_div_nonzero(b))
                return Diagnostic::Kind::DivByZero;
            if ((op.op == K::Shl || op.op == K::AShr || op.op == K::LShr) && !scalar_shift_ok(b))
                return Diagnostic::Kind::ShiftOutOfRange;
            return std::nullopt;
        };
        if (op.width == 1) return run.template operator()<uint8_t>();
        if (op.width == 2) return run.template operator()<uint16_t>();
        if (op.width == 4) return run.template operator()<uint32_t>();
        if (op.width == 8) return run.template operator()<uint64_t>();
        return std::nullopt;
    }

    EvalRes eval_intrinsic_abs(const Ast::Expr* site, const IntrinsicSpec& spec, FrameStack& fs, size_t depth) {
        const auto& cur = fs.cur();
        if (site && cur.is_closed_world()) {
            const ShapeLayout* sl = sl_of(cur.dyn.intern_open_shape(rt.shapes));
            auto [it, ins] = intrinsic_frame_shapes.emplace(site, sl);
            if (!ins && it->second != sl) it->second = nullptr;
        }
        const auto sig = intrinsic_signature(spec);
        std::array<std::pair<SymbolId, Value>, 3> seeds{};
        size_t seed_count = 0;
        bool all_const = true;

        std::array<const AbstractValue*, 3> abs_args{};
        size_t abs_count = 0;
        bool has_unverified_arg = false;
        for (const auto& req : sig.params()) {
            const FieldEntry* fe = cur.dyn.field(req.sym);
            auto sit = fe ? cur.slot_vals.find(fe->offset()) : cur.slot_vals.end();
            if (fe && sit != cur.slot_vals.end()) {
                escape.mark_slot_live(make_slot_key(cur.frame_id, sit->second.alloc_id));
            }
            if (!fe || sit == cur.slot_vals.end() || fe->slot_state() != SlotState::Live) {
                if (cur.is_closed_world()) {
                    return trap(site, !fe ? Diagnostic::Kind::InvalidBuiltinArgShape
                                          : Diagnostic::Kind::DerefUninitOrDropped,
                                "intrinsic: missing or uninit input slot", fs, depth);
                }
                all_const = false;
                has_unverified_arg = true;
                abs_args[abs_count++] = nullptr;
                continue;
            }
            if (const ShapeLayout* sl = sit->second.value.shape_layout(rt.shapes)) {
                if ((req.shape && sl != req.shape) || (req.width != 0 && sl->size != req.width)) {
                    return trap(site, Diagnostic::Kind::InvalidBuiltinArgShape, "intrinsic: input slot shape/width mismatch", fs, depth);
                }
            } else if (req.shape || req.width != 0) {
                has_unverified_arg = true;
            }
            abs_args[abs_count++] = &sit->second.value;
            if (const auto* cv = std::get_if<Value>(&sit->second.value.data)) seeds[seed_count++] = {req.sym, *cv};
            else all_const = false;
        }
        if (const auto* ro = std::get_if<RuntimeOp>(&spec);
            ro && (ro->op == RuntimeIntrinsicKind::CliArgCount || ro->op == RuntimeIntrinsicKind::CliArgAt)) {
            fs.mark_external_effect();
            return {sig.ret_shape ? AbstractValue::shaped(sig.ret_shape) : AbstractValue::top(), false};
        }
        if (!all_const) {
            if (const auto* cmp = std::get_if<CmpOp>(&spec);
                cmp && cmp->op == CmpKind::EqBytes && cmp->width == 8 && abs_args[0] && abs_args[1]) {
                const auto* aa = std::get_if<SymbolicAddr>(&abs_args[0]->data);
                const auto* ab = std::get_if<SymbolicAddr>(&abs_args[1]->data);
                if (aa && ab && aa->shape && ab->shape) {
                    ++stats.intrinsic_evals;
                    return {push_const<uint8_t>(pool, rt.shapes.raw1_shape, aa->shape == ab->shape ? 1 : 0), true};
                }
                auto z0 = read_const<uint64_t>(*abs_args[0], rt.shapes.raw8_shape);
                auto z1 = read_const<uint64_t>(*abs_args[1], rt.shapes.raw8_shape);
                if ((aa && z1 && *z1 == 0) || (ab && z0 && *z0 == 0)) {
                    ++stats.intrinsic_evals;
                    return {push_const<uint8_t>(pool, rt.shapes.raw1_shape, 0), true};
                }
            }
            if (has_unverified_arg || sig.may_oob || std::holds_alternative<IntBinOp>(spec)) fs.mark_external_effect();
            return {sig.ret_shape ? AbstractValue::shaped(sig.ret_shape) : AbstractValue::top(), false};
        }
        if (const auto* ib = std::get_if<IntBinOp>(&spec)) {
            if (auto ub = check_int_ub(*ib, seeds[0].second, seeds[1].second)) {
                return trap(site, *ub, "intrinsic: integer UB", fs, depth);
            }
        }
        try {
            BlockScope scope(rt);
            for (size_t i = 0; i < seed_count; ++i) scope.bind_seed(seeds[i].first, seeds[i].second, false);
            Value out = eval_intrinsic(rt, spec);
            ++stats.intrinsic_evals;
            return {persist_val(rt, pool, out), true};
        } catch (const std::runtime_error& ex) {
            return trap(site, sig.may_oob ? Diagnostic::Kind::IndexOutOfBounds : Diagnostic::Kind::InvalidBuiltinArgShape,
                        ex.what(), fs, depth);
        }
    }
};

} // namespace

ConstPropResult const_propagation(const Ast::ExprPtr& root, const ConstPropOptions& opts) {
    ConstPropResult res;
    res.root = root;
    if (!opts.enabled || !root) return res;

    constexpr size_t kMiniStack = 1024ULL * 1024ULL;
    res.rt = std::make_shared<RuntimeContext>(kMiniStack, kMiniStack);
    res.const_pool = std::make_shared<Utility::VirtualStack>(opts.const_pool_reserve_bytes);

    Analyzer analyzer(*res.rt, *res.const_pool, opts, res.stats, res.diagnostics);
    analyzer.run(root);

    if (opts.analyze_only) {
        res.exprs.reserve(analyzer.records.size());
        for (auto& [e, rec] : analyzer.records) {
            if (!rec.visited) continue;
            res.exprs.emplace(e, ExprInfo{std::move(rec.summary), rec.pure, std::nullopt, nullptr});
        }
        for (auto& [blk, fsum] : analyzer.frame_summaries) {
            fsum.frame_escaped = fsum.frame_escaped || analyzer.escape.is_frame_escaped(fsum.frame_id);
            res.exprs[blk].frame = std::move(fsum);
        }
        for (auto& [site, sl] : analyzer.intrinsic_frame_shapes) {
            if (sl) res.exprs[site].intrinsic_frame = sl;
        }
        return res;
    }

    // DAG consensus closure: if any slot-op AST node touches multiple slots across
    // different invocations/branches and cannot be eliminated (unknown target or at
    // least one target slot is live/escaped), it will survive in the rewritten AST
    // and execute on ALL its target slots — so all target slots of that node must
    // be kept alive too.
    {
        bool progress = true;
        while (progress) {
            progress = false;
            for (const auto& [e, rec] : analyzer.records) {
                if (!rec.visited || rec.target_slots.empty()) continue;
                bool keep_node = rec.target_slots_unknown || rec.may_trap_self;
                if (!keep_node) {
                    for (SlotKey k : rec.target_slots) {
                        if (!analyzer.escape.is_slot_dead(k)) { keep_node = true; break; }
                    }
                }
                if (keep_node) {
                    for (SlotKey k : rec.target_slots) {
                        if (analyzer.escape.is_slot_dead(k)) {
                            analyzer.escape.mark_slot_live(k);
                            progress = true;
                        }
                    }
                }
            }
        }
    }

    RewriteOutcome rw = rewrite_ast(*res.rt, analyzer.records, analyzer.escape, res.stats, root);
    res.root = std::move(rw.root);
    res.changed = rw.changed;
    res.exprs.reserve(rw.memo.size());
    for (const auto& [old_p, new_e] : rw.memo) {
        if (auto it = analyzer.records.find(old_p); it != analyzer.records.end() && it->second.visited && new_e) {
            auto [eit, ins] = res.exprs.emplace(
                new_e.get(), ExprInfo{it->second.summary, it->second.pure, std::nullopt, nullptr});
            if (!ins) {
                eit->second.value = join_values(res.rt->shapes, opts, eit->second.value, it->second.summary);
                eit->second.is_pure = eit->second.is_pure && it->second.pure;
            }
        }
    }
    for (auto& [old_blk, fsum] : analyzer.frame_summaries) {
        fsum.frame_escaped = fsum.frame_escaped || analyzer.escape.is_frame_escaped(fsum.frame_id);
        auto mit = rw.memo.find(old_blk);
        if (mit == rw.memo.end() || !mit->second) continue;
        if (const auto* b = std::get_if<Ast::BuiltinExpr>(&mit->second->node); b && b->kind == Ast::BuiltinKind::Block) {
            fsum.block_expr = mit->second.get();
            auto& ei = res.exprs[mit->second.get()];
            if (!ei.frame) ei.frame = std::move(fsum);
        }
    }
    for (auto& [old_site, sl] : analyzer.intrinsic_frame_shapes) {
        if (!sl) continue;
        if (auto mit = rw.memo.find(old_site); mit != rw.memo.end() && mit->second) {
            auto& ei = res.exprs[mit->second.get()];
            if (!ei.intrinsic_frame) ei.intrinsic_frame = sl;
            else if (ei.intrinsic_frame != sl) ei.intrinsic_frame = nullptr;
        }
    }
    return res;
}

} // namespace reverSilly::Lang::Opt
