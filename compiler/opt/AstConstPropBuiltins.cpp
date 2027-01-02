#include "AstConstPropAnalyzer.h"

#include <cstring>
#include <stdexcept>
#include <vector>

namespace reverSilly::Lang::Opt::Detail {

using namespace Runtime;

namespace {

// Matches `#field(#this, sym(literal))` when the pointer fell back from SymbolicSlot.
// By Lang Core's unique-symbol-per-frame invariant, dropping it can only affect that single
// named slot in `cur` (plus marking layout untracked if `cur.has_untracked_binds` is set).
bool try_drop_direct_this_field(RuntimeContext& rt, const Ast::ExprPtr& ptr_arg, FrameStack& fs) {
    const auto* fb = ptr_arg ? std::get_if<Ast::BuiltinExpr>(&ptr_arg->node) : nullptr;
    if (!fb || fb->kind != Ast::BuiltinKind::Field || fb->args.size() != 2 || !fb->args[0] || !fb->args[1]) {
        return false;
    }
    const auto* tb = std::get_if<Ast::BuiltinExpr>(&fb->args[0]->node);
    if (!tb || tb->kind != Ast::BuiltinKind::This || !tb->args.empty()) {
        return false;
    }
    const auto* sv = std::get_if<Ast::ValueExpr>(&fb->args[1]->node);
    const auto* sym_v = sv ? std::get_if<Ast::SymbolVal>(&sv->value.data) : nullptr;
    if (!sym_v) return false;
    const SymbolId sym = rt.symbols.intern(sym_v->name);
    if (const FieldEntry* fe = fs.cur().dyn.field(sym)) {
        const uint64_t off = fe->offset();
        const uint64_t sh = fe->sub_shape_addr();
        fs.cur_mut().drop_slot(off, sh);
    }
    if (fs.cur().has_untracked_binds && !fs.cur().has_untracked_layout) {
        FrameEnv& cur = fs.cur_mut();
        cur.has_untracked_layout = true;
        cur.invalidate_shape_cache();
    }
    return true;
}

// Reconstructs a direct SymbolicSlot from a ShapedValue(PointerLayout) whose `addr`
// field is a frame-based SymbolicAddr with a live matching `alloc_id` and `shape_ptr`.
std::optional<SymbolicSlot> try_resolve_frame_addr_slot(const AbstractValue& ptr_av,
                                                        ShapeArena& shapes,
                                                        const ShapeLayout* ptr_sl,
                                                        const FrameStack& fs,
                                                        bool require_known_mut) {
    const auto* sv = std::get_if<ShapedValue>(&ptr_av.data);
    if (!sv || sv->layout != ptr_sl) return std::nullopt;
    const AbstractValue addr_av = field_at_idx(ptr_av, shapes, ptr_sl, 0);
    const auto* aa = std::get_if<SymbolicAddr>(&addr_av.data);
    if (!aa || !aa->has_frame || aa->alloc_id == 0) return std::nullopt;
    const FrameEnv* f = fs.find(aa->frame_id);
    if (!f) return std::nullopt;
    const FieldEntry* fe = f->dyn.find_direct_slot(aa->offset);
    if (!fe || f->slot_for(*fe).alloc_id != aa->alloc_id) return std::nullopt;
    const AbstractValue sp_av = field_at_idx(ptr_av, shapes, ptr_sl, 1);
    const auto* sp_sym = std::get_if<SymbolicAddr>(&sp_av.data);
    if (!sp_sym || !sp_sym->shape || addr_of(sp_sym->shape) != fe->sub_shape_addr()) return std::nullopt;
    const AbstractValue mut_av = field_at_idx(ptr_av, shapes, ptr_sl, 2);
    const auto m0 = read_const<uint8_t>(mut_av, shapes.raw1_shape);
    if (require_known_mut && !m0) return std::nullopt;
    const uint8_t eff_mut = (m0 && *m0 != 0 && fe->mutability()) ? 1 : 0;
    return SymbolicSlot{aa->frame_id, aa->offset, aa->alloc_id, {}, sp_sym->shape, eff_mut};
}

} // namespace

EvalRes Analyzer::eval_builtin(const Ast::Expr* expr, const Ast::BuiltinExpr& b, FrameStack& fs, size_t depth,
                               const Ast::ExprPtr* source) {
        if (loop) {
            if (loop->scc) {
                if (auto target_idx = match_scc_backedge(b, fs.cur())) {
                    if (loop->non_tail_depth != 0) loop->safe = false;
                    auto& scc = *loop->scc;
                    if (fs.cur().flow == FlowState::Normal) {
                        if (!scc.back_entries[*target_idx]) scc.back_entries[*target_idx] = fs;
                        else join_loop_stacks(rt.shapes, opts, *scc.back_entries[*target_idx], fs, false, &escape);
                    }
                    fs.mark_external_effect();
                    fs.weaken_all_mut(rt.shapes, &escape);
                    EvalRes r{scc.ret_in[*target_idx], false};
                    if (source) r.residual = *source;
                    return r;
                }
            } else if (is_backedge(b, fs.cur())) {
                if (loop->non_tail_depth != 0) loop->safe = false;
                auto r = eval_ast_proto_body(loop->target->ast.get(), fs, depth);
                if (source) r.residual = *source;
                return r;
            }
        }
        std::array<EvalRes, 4> args_inline;
        std::vector<EvalRes> args_heap;
        std::span<EvalRes> args;
        if (b.args.size() <= args_inline.size()) {
            args = {args_inline.data(), b.args.size()};
        } else {
            args_heap.resize(b.args.size());
            args = args_heap;
        }
        bool args_pure = true;
        for (size_t i = 0; i < b.args.size(); ++i) {
            if (loop) ++loop->non_tail_depth;
            EvalRes r = eval_expr(b.args[i].get(), fs, depth, source ? &b.args[i] : nullptr);
            if (loop) --loop->non_tail_depth;
            args_pure = args_pure && r.pure;
            if (fs.cur().flow != FlowState::Normal) return {AbstractValue::bottom(), false};
            args[i] = std::move(r);
        }

        const int arity = expected_arity(b.kind);
        if ((arity >= 0 && args.size() != static_cast<size_t>(arity)) ||
            (b.kind == Ast::BuiltinKind::Block && (args.size() < 2 || (args.size() - 2) % 3 != 0))) {
            return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "builtin arity mismatch", fs, depth);
        }

        if (source && (b.kind == Ast::BuiltinKind::Evaluate || b.kind == Ast::BuiltinKind::Block))
            normalize_target(args[0]);
        if (loop && b.kind == Ast::BuiltinKind::Field) {
            const auto sym = read_const<SymbolId>(args[1].val, rt.shapes.symbol_shape);
            for (auto* scope = loop; scope; scope = scope->parent)
                if (!sym || scope_mentions_sym(*scope, *sym)) scope->safe = false;
        }
        if (loop && (b.kind == Ast::BuiltinKind::New || b.kind == Ast::BuiltinKind::Resume ||
                     (b.kind == Ast::BuiltinKind::Deref && std::holds_alternative<SymbolicFrame>(args[0].val.data))))
            invalidate_loops();
        EvalRes result = apply_builtin(expr, b, args, args_pure, fs, depth, source != nullptr);
        const auto flow = fs.cur().flow;
        if (!source || (flow != FlowState::Normal &&
            !(flow == FlowState::Broke &&
              (b.kind == Ast::BuiltinKind::Break ||
               b.kind == Ast::BuiltinKind::Evaluate ||
               b.kind == Ast::BuiltinKind::Branch)))) return result;

        using K = Ast::BuiltinKind;
        const auto proto = sl_of(rt.shapes.prototype_shape);
        const bool valid_branch = b.kind == K::Branch && args[0].val.shape_layout(rt.shapes) == sl_of(rt.shapes.raw1_shape)
            && args[1].val.shape_layout(rt.shapes) == proto && args[2].val.shape_layout(rt.shapes) == proto;
        if (b.kind == K::Move && std::holds_alternative<SymbolicSlot>(result.val.data)) {
            const auto* block = std::get_if<Ast::BuiltinExpr>(&b.args[0]->node);
            const auto* alloc = std::get_if<Ast::BuiltinExpr>(&args[0].residual->node);
            if (block && block->kind == K::Block && alloc && alloc->kind == K::AllocateVal) {
                result.residual = alloc->args[0];
                return result;
            }
        }
        if (result.val.is_const() && (result.pure || b.kind == K::Deref || b.kind == K::Move)) {
            if (auto value = reify_constant(result.val)) {
                if (b.kind == K::Move || !result.pure) {
                    auto effect = args[0].residual;
                    if (b.kind == K::Move)
                        effect = Ast::make_expr<Ast::BuiltinExpr>(K::Drop, std::vector<Ast::ExprPtr>{effect});
                    value = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{effect, value});
                }
                result.residual = std::move(value);
                ++stats.folded_constants;
                return result;
            }
        }
        if (result.residual) return result;
        if (valid_branch) {
            const auto cond = read_const<uint8_t>(args[0].val, rt.shapes.raw1_shape);
            // A selected then-value must be captured before an effectful else argument.
            auto literal_proto = [](const EvalRes& arg) {
                const auto* p = std::get_if<Ast::BuiltinExpr>(&arg.residual->node);
                return arg.pure && p && p->kind == K::Proto && p->args.size() == 1 &&
                    std::holds_alternative<Ast::ValueExpr>(p->args.front()->node);
            };
            if (cond && (!*cond || literal_proto(args[2]))) {
                std::vector<Ast::ExprPtr> items;
                if (!std::holds_alternative<Ast::ValueExpr>(args[0].residual->node)) items.push_back(args[0].residual);
                if (!*cond && !literal_proto(args[1])) items.push_back(args[1].residual);
                auto call = Ast::make_expr<Ast::BuiltinExpr>(K::Evaluate,
                    std::vector<Ast::ExprPtr>{args[*cond ? 1 : 2].residual});
                if (items.empty()) result.residual = std::move(call);
                else {
                    items.push_back(std::move(call));
                    result.residual = Ast::make_expr<Ast::SequenceExpr>(std::move(items));
                }
                ++stats.folded_branches;
                return result;
            }
        }
        for (size_t i = 0; i < args.size(); ++i) {
            if (args[i].residual == b.args[i]) continue;
            auto updated = b.args;
            for (; i < args.size(); ++i) updated[i] = std::move(args[i].residual);
            result.residual = Ast::make_expr<Ast::BuiltinExpr>(b.kind, std::move(updated));
            break;
        }
        return result;
    }

EvalRes Analyzer::apply_builtin(const Ast::Expr* expr, const Ast::BuiltinExpr& b, std::span<EvalRes> args,
                                bool args_pure, FrameStack& fs, size_t depth, bool emit_residual) {
        const auto ptr_sl = sl_of(rt.shapes.pointer_shape);
        const auto raw1_sl = sl_of(rt.shapes.raw1_shape);
        const auto sym_sl = sl_of(rt.shapes.symbol_shape);

        using K = Ast::BuiltinKind;
        switch (b.kind) {
            case K::Touch:
            case K::Drop:
            case K::Move:
            case K::Deref:
                if (auto slot = try_resolve_frame_addr_slot(args[0].val, rt.shapes, ptr_sl, fs, false)) {
                    args[0].val = AbstractValue::sym_slot(std::move(*slot));
                }
                break;
            case K::Field:
            case K::Write:
                if (auto slot = try_resolve_frame_addr_slot(args[0].val, rt.shapes, ptr_sl, fs, true)) {
                    args[0].val = AbstractValue::sym_slot(std::move(*slot));
                }
                break;
            case K::Bind:
                if (auto slot = try_resolve_frame_addr_slot(args[1].val, rt.shapes, ptr_sl, fs, false)) {
                    args[1].val = AbstractValue::sym_slot(std::move(*slot));
                }
                break;
            default:
                break;
        }
        switch (b.kind) {
            case K::This:
                return {AbstractValue::sym_frame(fs.cur().frame_id, fs.cur().snapshot_shape()), args_pure};
            case K::Caller:        return {AbstractValue::shaped(sl_of(rt.shapes.handle_shape)), args_pure};
            case K::In:            return {AbstractValue::shaped(ptr_sl), args_pure};
            case K::New: {
                fs.mark_external_effect();
                escape.mark_value_escaped(args[0].val);
                if (const Ast::Expr* body = resolve_ast_proto_expr(args[0].val);
                    body && !find_outermost_active(body).first) {
                    FrameStack coro_fs;
                    FrameEnv cf;
                    cf.frame_id = next_block_frame_id_++;
                    const uint32_t cf_fid = cf.frame_id;
                    escape.mark_frame_escaped(cf_fid);
                    coro_fs.push_frame(std::move(cf));
                    active_protos_.push_back(ActiveProto{body, true, false, false, true, dynamic_branch_depth_, 0, cf_fid, coro_fs.frames.size(), std::nullopt, std::nullopt});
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
                    FrameEnv& cur = fs.cur_mut();
                    const uint64_t off = cur.alloc_slot(addr_of(sl), st, *mb != 0, std::move(init), aid);
                    const SlotKey k = make_slot_key(cur.frame_id, aid);
                    records[expr].record_slot_op(k, escape);
                    if (b.kind == K::AllocateVal) escape.record_store(k, args[0].val);
                    return {AbstractValue::sym_slot({cur.frame_id, off, aid, {}, sl, static_cast<uint8_t>(*mb != 0)}), false};
                }
                if (b.kind == K::AllocateVal && args[0].val.is_bottom() && mb && fs.cur().flow == FlowState::Normal) {
                    uint32_t aid = 0;
                    FrameEnv& cur = fs.cur_mut();
                    const uint64_t off = cur.alloc_slot(0, SlotState::Live, *mb != 0, AbstractValue::bottom(), aid);
                    return {AbstractValue::sym_slot({cur.frame_id, off, aid, {}, nullptr, static_cast<uint8_t>(*mb != 0)}), false};
                }
                mark_unknown_slot_op(expr, fs, b.kind == K::AllocateVal ? &args[0].val : nullptr);
                uint32_t aid = 0;
                const SlotState st = (b.kind == K::AllocateVal) ? SlotState::Live : SlotState::Uninitialized;
                const uint8_t mut_b = mb ? static_cast<uint8_t>(*mb != 0) : 1;
                FrameEnv& cur = fs.cur_mut();
                const uint64_t off = cur.alloc_slot(0, st, mut_b != 0, AbstractValue::top(), aid);
                cur.has_untracked_layout = true;
                cur.invalidate_shape_cache();
                escape.mark_frame_escaped(cur.frame_id);
                return {AbstractValue::sym_slot({cur.frame_id, off, aid, {}, nullptr, mut_b}), false};
            }

            case K::Touch: {
                if (const ShapeLayout* p_sl = args[0].val.shape_layout(rt.shapes); p_sl && p_sl != ptr_sl) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#touch arg not Pointer", fs, depth);
                }
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    auto r = resolve_slot_mut(expr, *ss, fs, depth, true, true);
                    if (r.trapped) return {AbstractValue::bottom(), false};
                    if (r.fe) {
                        if (r.fe->slot_state() == SlotState::Live)
                            return trap(expr, Diagnostic::Kind::DerefUninitOrDropped, "#touch on live slot", fs, depth);
                        r.frame->dyn.mark_slot_live(ss->offset);
                        r.frame->invalidate_shape_cache();
                        records[expr].record_slot_op(make_slot_key(ss->frame_id, ss->alloc_id), escape);
                    } else {
                        mark_unknown_slot_op(expr, fs, &args[0].val);
                    }
                } else {
                    mark_unknown_slot_op(expr, fs);
                    for (const FieldEntry& fe : fs.cur().dyn.entries)
                        if (fe.slot_state() == SlotState::Uninitialized) {
                            FrameEnv& cur = fs.cur_mut();
                            cur.has_untracked_layout = true;
                            cur.invalidate_shape_cache();
                            break;
                        }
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
                const FrameEnv& cur = fs.cur();
                if (sym && ss && ss->field_path.empty()) {
                    const AbstractSlot* sslot = cur.find_slot_val(ss->offset);
                    const bool match = ss->frame_id == cur.frame_id && sslot && sslot->alloc_id == ss->alloc_id;
                    const FieldEntry* fe = match ? cur.dyn.find_direct_slot(ss->offset) : nullptr;
                    if (const FieldEntry* existing = cur.dyn.field(*sym)) {
                        escape.mark_slot_live(make_slot_key(cur.frame_id, cur.slot_for(*existing).alloc_id));
                    }
                    if (!fe || fe->is_bound() || cur.dyn.field(*sym)) {
                        records[expr].record_slot_op_unknown(escape);
                        escape.mark_slot_live(make_slot_key(ss->frame_id, ss->alloc_id));
                        const bool def_false = cur.is_closed_world() || cur.dyn.field(*sym) || (fe && fe->is_bound()) || ss->frame_id != cur.frame_id;
                        return {def_false ? push_const<uint8_t>(pool, rt.shapes.raw1_shape, 0) : AbstractValue::shaped(raw1_sl), false};
                    }
                    if (cur.has_untracked_binds) {
                        records[expr].record_slot_op_unknown(escape);
                        escape.mark_value_escaped(args[1].val);
                        return {AbstractValue::shaped(raw1_sl), false};
                    }
                    FrameEnv& mcur = fs.cur_mut();
                    const bool ok = mcur.dyn.bind(*sym, ss->offset, addr_of(ss->target_shape));
                    if (ok) mcur.invalidate_shape_cache();
                    if (ok) records[expr].record_slot_op(make_slot_key(ss->frame_id, ss->alloc_id), escape);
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
                        escape.mark_slot_live(make_slot_key(cur.frame_id, cur.slot_for(*existing).alloc_id));
                        return {push_const<uint8_t>(pool, rt.shapes.raw1_shape, 0), false};
                    }
                }
                const uint32_t cur_fid = cur.frame_id;
                FrameEnv& mcur = fs.cur_mut();
                mcur.has_untracked_layout = mcur.has_untracked_binds = true;
                mcur.invalidate_shape_cache();
                fs.mark_external_effect();
                escape.mark_frame_escaped(cur_fid);
                return {AbstractValue::shaped(raw1_sl), false};
            }

            case K::Drop: {
                if (const ShapeLayout* p_sl = args[0].val.shape_layout(rt.shapes); p_sl && p_sl != ptr_sl) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#drop arg not Pointer", fs, depth);
                }
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    auto r = resolve_slot_mut(expr, *ss, fs, depth, false, true);
                    if (r.trapped) return {AbstractValue::bottom(), false};
                    if (r.fe) {
                        fs.mark_outer_mutation(ss->frame_id);
                        r.frame->drop_slot(ss->offset, addr_of(ss->target_shape));
                        records[expr].record_slot_op(make_slot_key(ss->frame_id, ss->alloc_id), escape);
                    } else {
                        mark_unknown_slot_op(expr, fs, &args[0].val);
                        if (r.frame) {
                            fs.mark_outer_mutation(ss->frame_id);
                            clobber_current_frame(*r.frame);
                        }
                    }
                } else {
                    mark_unknown_slot_op(expr, fs);
                    if (!try_drop_direct_this_field(rt, b.args[0], fs)) {
                        fs.clobber_escaped_frames(rt.shapes, &escape);
                    }
                }
                return {unit_val(), false};
            }

            case K::Move: {
                if (const ShapeLayout* p_sl = args[0].val.shape_layout(rt.shapes); p_sl && p_sl != ptr_sl) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#move arg not Pointer", fs, depth);
                }
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    auto r = resolve_slot_mut(expr, *ss, fs, depth, false, true);
                    if (r.trapped) return {AbstractValue::bottom(), false};
                    AbstractValue out = ss->target_shape ? AbstractValue::shaped(ss->target_shape) : AbstractValue::top();
                    escape.mark_slot_live(make_slot_key(ss->frame_id, ss->alloc_id));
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
                mark_unknown_slot_op(expr, fs);
                if (!try_drop_direct_this_field(rt, b.args[0], fs)) {
                    fs.clobber_escaped_frames(rt.shapes, &escape);
                }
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
                    const FrameEnv* f = fs.find(sf->frame_id);
                    if (!f || !sf->shape) {
                        escape.mark_frame_escaped(sf->frame_id);
                        return {AbstractValue::shaped(ptr_sl), pure};
                    }
                    const FieldEntry* fe = sf->shape->dyn.field(*sym);
                    if (!fe) {
                        if (!sf->shape->has_untracked_binds) {
                            return {push_const(pool, rt.shapes.pointer_shape, PointerLayout{}), pure};
                        }
                        escape.mark_frame_escaped(sf->frame_id);
                        return {AbstractValue::shaped(ptr_sl), pure};
                    }
                    const FieldEntry* live = f->dyn.find_direct_slot(fe->offset());
                    if (live && live->sub_shape_addr() == fe->sub_shape_addr() && live->mutability() == fe->mutability())
                        return {AbstractValue::sym_slot({sf->frame_id, fe->offset(), f->slot_for(*live).alloc_id, {}, sl_of(fe->sub_shape_addr()), fe->mutability()}), pure};
                    escape.mark_frame_escaped(sf->frame_id);
                    return {AbstractValue::shaped(ptr_sl), pure};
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
                MemAccessProof mp{};
                struct ProofGuard {
                    Analyzer& a; uint32_t fid; const Ast::Expr* e; MemAccessProof& p;
                    ~ProofGuard() { a.record_mem_proof(fid, e, p); }
                } pg{*this, fs.cur().frame_id, expr, mp};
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
                    escape.mark_slot_live(make_slot_key(ss->frame_id, ss->alloc_id));
                    auto r = resolve_slot_read(expr, *ss, fs, depth, false, false);
                    if (r.trapped) return {AbstractValue::bottom(), false};
                    if (!r.fe || !r.slot) {
                        records[expr].may_trap_self = true;
                        fs.mark_external_effect();
                        return {ss->target_shape ? AbstractValue::shaped(ss->target_shape) : AbstractValue::top(), false};
                    }
                    const bool hits_head = (subfield_byte_offset(sl_of(r.fe->sub_shape_addr()), ss->field_path) == 0);
                    if (!slot_deref_allowed(hits_head, r.fe->slot_state())) {
                        return trap(expr, Diagnostic::Kind::DerefUninitOrDropped, "#deref uninit slot", fs, depth);
                    }
                    AbstractValue out_val = read_field_at(r.slot->value, rt.shapes, ss->field_path, &escape);
                    if (ss->target_shape && !std::holds_alternative<SymbolicFrame>(out_val.data)) {
                        mp = MemAccessProof{MemSafetyKind::DerefDirect, ss->frame_id, ss->target_shape};
                    }
                    return {std::move(out_val), args_pure};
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
                MemAccessProof mp{};
                struct ProofGuard {
                    Analyzer& a; uint32_t fid; const Ast::Expr* e; MemAccessProof& p;
                    ~ProofGuard() { a.record_mem_proof(fid, e, p); }
                } pg{*this, fs.cur().frame_id, expr, mp};
                if (const ShapeLayout* p_sl = args[0].val.shape_layout(rt.shapes); p_sl && p_sl != ptr_sl) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#write target not Pointer", fs, depth);
                }
                const ShapeLayout* val_sl = args[1].val.shape_layout(rt.shapes);
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    if (ss->target_shape && val_sl && ss->target_shape != val_sl) {
                        return trap(expr, Diagnostic::Kind::WriteShapeMismatch, "#write shape mismatch", fs, depth);
                    }
                    auto r = resolve_slot_mut(expr, *ss, fs, depth, false, false);
                    if (r.trapped) return {AbstractValue::bottom(), false};
                    if (!r.fe || !r.slot) {
                        mark_unknown_slot_op(expr, fs, &args[0].val, &args[1].val);
                        fs.weaken_all_mut(rt.shapes, &escape);
                        return {unit_val(), false};
                    }
                    fs.mark_outer_mutation(ss->frame_id);
                    const SlotKey k = make_slot_key(ss->frame_id, ss->alloc_id);
                    records[expr].record_slot_op(k, escape);
                    if (escape.is_slot_escaped(k)) {
                        escape.mark_value_escaped(args[1].val);
                    } else {
                        escape.record_store(k, args[1].val);
                    }
                    const bool hits_head = (subfield_byte_offset(sl_of(r.fe->sub_shape_addr()), ss->field_path) == 0);
                    if (!slot_write_allowed(hits_head, r.fe->slot_state(), ss->mutability != 0, r.fe->mutability() != 0)) {
                        return trap(expr, Diagnostic::Kind::WriteToImmutable,
                                    ss->field_path.empty() ? "#write to immutable slot" : "#write immutable sub-field",
                                    fs, depth);
                    }
                    const bool was_live = (r.fe->slot_state() == SlotState::Live);
                    if (hits_head) {
                        r.frame->dyn.mark_slot_live(ss->offset);
                        r.frame->invalidate_shape_cache();
                    }
                    if (ss->field_path.empty()) {
                        r.slot->value = (args[1].val.is_top() && ss->target_shape) ? AbstractValue::shaped(ss->target_shape) : args[1].val;
                    } else {
                        r.slot->value = write_field_at(pool, opts, r.slot->value, rt.shapes, ss->field_path, args[1].val, 0, &escape);
                    }
                    if (ss->target_shape && val_sl && ss->target_shape == val_sl) {
                        mp = MemAccessProof{
                            was_live ? MemSafetyKind::WriteDirectLive : MemSafetyKind::WriteDirectAlloca,
                            ss->frame_id,
                            ss->target_shape,
                        };
                    }
                    return {unit_val(), false};
                }
                mark_unknown_slot_op(expr, fs, &args[0].val, &args[1].val);
                if (auto p = read_const<PointerLayout>(args[0].val, rt.shapes.pointer_shape)) {
                    if (p->is_null()) return trap(expr, Diagnostic::Kind::DerefNullPtr, "#write null pointer", fs, depth);
                    if (p->shape_ptr && val_sl && p->shape_ptr != addr_of(val_sl)) {
                        return trap(expr, Diagnostic::Kind::WriteShapeMismatch, "#write shape mismatch", fs, depth);
                    }
                    if (p->mutability == 0) return trap(expr, Diagnostic::Kind::WriteToImmutable, "#write immutable pointer", fs, depth);
                } else if (const auto* sv = std::get_if<ShapedValue>(&args[0].val.data); sv && sv->layout == ptr_sl) {
                    AbstractValue addr_av = field_at_idx(args[0].val, rt.shapes, ptr_sl, 0);
                    AbstractValue sp_av = field_at_idx(args[0].val, rt.shapes, ptr_sl, 1);
                    AbstractValue mut_av = field_at_idx(args[0].val, rt.shapes, ptr_sl, 2);
                    if (auto a0 = read_const<uint64_t>(addr_av, rt.shapes.raw8_shape); a0 && *a0 == 0) {
                        return trap(expr, Diagnostic::Kind::DerefNullPtr, "#write null pointer", fs, depth);
                    }
                    if (const auto* sp_sym = std::get_if<SymbolicAddr>(&sp_av.data);
                        sp_sym && sp_sym->shape && val_sl && sp_sym->shape != val_sl) {
                        return trap(expr, Diagnostic::Kind::WriteShapeMismatch, "#write shape mismatch", fs, depth);
                    }
                    if (auto m0 = read_const<uint8_t>(mut_av, rt.shapes.raw1_shape); m0 && *m0 == 0) {
                        return trap(expr, Diagnostic::Kind::WriteToImmutable, "#write immutable pointer", fs, depth);
                    }
                }
                fs.weaken_all_mut(rt.shapes, &escape);
                return {unit_val(), false};
            }

            case K::Break: {
                FrameEnv& cur = fs.cur_mut();
                cur.break_acc = join_values(rt.shapes, opts, cur.break_acc, args[0].val, 0, &escape);
                cur.flow = FlowState::Broke;
                return {AbstractValue::bottom(), false};
            }

            case K::Evaluate: {
                if (const ShapeLayout* s = args[0].val.shape_layout(rt.shapes);
                    s && s != sl_of(rt.shapes.prototype_shape)) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#evaluate arg not Prototype", fs, depth);
                }
                const auto* target = direct_target(args[0]);
                Ast::AstProtoVal active_target;
                if (!target && pe && emit_residual && args[0].pure) {
                    if (const auto* sp = std::get_if<SymbolicProto>(&args[0].val.data); sp && sp->desc) {
                        if (const auto* ap = std::get_if<AstProtoDesc>(&sp->desc->payload);
                            ap && ap->ast && find_outermost_active(ap->ast.get()).first) {
                            active_target.ast = ap->ast;
                            target = &active_target;
                        }
                    }
                }
                EvalRes r = target ? eval_ast_proto_body(target->ast.get(), fs, depth, target)
                                   : eval_proto(expr, args[0].val, fs, depth);
                r.pure = args_pure && r.pure;
                return r;
            }

            case K::Branch: return eval_branch(expr, args, args_pure, fs, depth);
            case K::Block:  return eval_block(expr, args, fs, depth, emit_residual);
        }
        return {AbstractValue::top(), false};
    }


} // namespace reverSilly::Lang::Opt::Detail
