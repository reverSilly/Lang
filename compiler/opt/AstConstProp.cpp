#include "AstConstPropAnalyzer.h"

#include "../runtime/AstValueBridge.h"
#include "../runtime/PureOps.h"
#include "../runtime/Profiler.h"
#include "../utility/Overloaded.h"

#include <algorithm>
#include <cstdio>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <optional>
#include <stdexcept>

namespace reverSilly::Lang::Opt {

using namespace Runtime;
using namespace Detail;

namespace {

bool value_references_frame(const AbstractValue& v, uint32_t fid) noexcept {
    if (const auto* sf = std::get_if<SymbolicFrame>(&v.data)) return sf->frame_id == fid;
    if (const auto* ss = std::get_if<SymbolicSlot>(&v.data)) return ss->frame_id == fid;
    if (const auto* sa = std::get_if<SymbolicAddr>(&v.data)) return sa->has_frame && sa->frame_id == fid;
    if (const auto* sv = std::get_if<ShapedValue>(&v.data)) {
        for (uint64_t k : sv->lost_origins) {
            if (slot_key_frame(k) == fid) return true;
        }
        for (const auto& [_, fv] : sv->known_fields) {
            if (value_references_frame(fv, fid)) return true;
        }
    }
    return false;
}

AbstractValue ret_shape_of(const ShapeArena& shapes, const AbstractValue& v) {
    if (v.is_bottom()) return AbstractValue::bottom();
    const ShapeLayout* sl = v.shape_layout(shapes);
    if (!sl) return AbstractValue::top();
    if (sl->size == 0) return AbstractValue::constant(Value{addr_of(sl), nullptr});
    return AbstractValue::shaped(sl);
}

AbstractValue join_ret_shape(const ShapeArena& shapes, const AbstractValue& a, const AbstractValue& b) {
    if (a.is_bottom()) return b;
    if (b.is_bottom()) return a;
    if (a.is_top() || b.is_top()) return AbstractValue::top();
    const ShapeLayout* sla = a.shape_layout(shapes);
    const ShapeLayout* slb = b.shape_layout(shapes);
    if (!sla || sla != slb) return AbstractValue::top();
    return a;
}

bool all_bound_typed(const FrameEnv& f) noexcept {
    for (const FieldEntry& fe : f.dyn.entries) {
        if (fe.is_bound() && fe.slot_state() == SlotState::Live && fe.sub_shape_addr() == 0) {
            return false;
        }
    }
    return true;
}

} // namespace

namespace Detail {

Ast::ExprPtr Analyzer::run(const Ast::ExprPtr& root) {
        const bool emit = pe != nullptr;
        if (!root) return {};
        {
            FrameStack fs;
            FrameEnv root_env;
            if (opts.open_root) { root_env.has_untracked_layout = true; root_env.has_untracked_binds = true; }
            for (const auto& rs : opts.root_seeds) {
                const SymbolId sid = rt.symbols.intern(rs.sym);
                if (root_env.dyn.field(sid) != nullptr) continue;
                uint32_t aid = 0;
                if (rs.value.has_value()) {
                    const Value rv = Runtime::intern_ast_value(rt, *rs.value);
                    const ShapeLayout* sl = rv.shape();
                    const uint64_t sa = addr_of(sl);
                    const uint64_t off = root_env.alloc_slot(sa, SlotState::Live, rs.is_mut, AbstractValue::constant(rv), aid);
                    (void)root_env.dyn.bind(sid, off, sa);
                    escape.record_store(make_slot_key(root_env.frame_id, aid), AbstractValue::constant(rv));
                } else {
                    const uint64_t off = root_env.alloc_slot(0, SlotState::Live, rs.is_mut, AbstractValue::top(), aid);
                    (void)root_env.dyn.bind(sid, off, 0);
                    root_env.has_untracked_layout = true;
                    escape.mark_slot_escaped(make_slot_key(root_env.frame_id, aid));
                }
                root_env.invalidate_shape_cache();
            }
            if (opts.open_root || root_env.has_untracked_binds) escape.mark_frame_escaped(root_env.frame_id);
            fs.push_frame(std::move(root_env));
            EvalRes root_res = eval_expr(root.get(), fs, 0, emit ? &root : nullptr);
            if (emit) return root_res.residual;
            escape.mark_value_escaped(root_res.val);
            if (!fs.frames.empty() &&
                (opts.open_root || fs.frame(0).has_untracked_binds || fs.frame(0).flow == FlowState::Unreachable)) {
                escape.mark_frame_escaped(fs.frame(0).frame_id);
            }
        }
        // Only re-analyze dataflow-escaped protos if reachable execution from root hit an unknown call;
        // iterate as a worklist because analyzing an escaped proto may escape additional protos.
        if (has_unknown_call_) {
            in_escaped_pass_ = true;
            for (size_t wi = 0; wi < escape.escaped_proto_queue.size(); ++wi) {
                const Ast::Expr* body = escape.escaped_proto_queue[wi];
                if (!body) continue;
                FrameStack fs;
                FrameEnv env;
                env.frame_id = next_block_frame_id_++;
                env.has_untracked_layout = true;
                env.has_untracked_binds = true;
                escape.mark_frame_escaped(env.frame_id);
                fs.push_frame(std::move(env));
                eval_expr(body, fs, 1);
            }
            in_escaped_pass_ = false;
        }
        return {};
    }


EvalRes Analyzer::trap(const Ast::Expr* e, Diagnostic::Kind kind, std::string msg, FrameStack& fs, size_t depth) {
        if (e) records[e].may_trap_self = true;
        fs.mark_external_effect();
        fs.cur_mut().flow = FlowState::Unreachable;
        if (opts.trap_policy != TrapPolicy::PreserveRuntimeTrap) {
            const bool hi = (kind == Diagnostic::Kind::DivByZero ||
                             kind == Diagnostic::Kind::WriteToImmutable ||
                             kind == Diagnostic::Kind::WriteShapeMismatch);
            if (depth == 0 || hi) {
                auto sev = (depth == 0 && opts.trap_policy == TrapPolicy::RejectUnconditional)
                               ? Diagnostic::Severity::Error : Diagnostic::Severity::Warning;
                const DiagKey dk{e, kind};
                if (auto dit = diag_index_.find(dk); dit != diag_index_.end()) {
                    if (sev == Diagnostic::Severity::Error) {
                        diagnostics[dit->second].severity = Diagnostic::Severity::Error;
                    }
                } else {
                    diag_index_.emplace(dk, diagnostics.size());
                    diagnostics.push_back({sev, kind, e, std::move(msg)});
                }
            }
        }
        return {AbstractValue::bottom(), false};
    }


Analyzer::ConstResolvedSlot Analyzer::resolve_slot_read(const Ast::Expr* e, const SymbolicSlot& ss, FrameStack& fs,
                                                        size_t depth, bool require_cur_frame, bool require_direct) {
        assert(ss.alloc_id != 0 && "SymbolicSlot must never carry alloc_id == 0");
        if ((require_cur_frame && ss.frame_id != fs.cur().frame_id) ||
            (require_direct && !ss.field_path.empty())) {
            trap(e, Diagnostic::Kind::DerefUninitOrDropped, "invalid slot target", fs, depth);
            return {nullptr, nullptr, nullptr, true};
        }
        const FrameEnv* f = fs.find(ss.frame_id);
        if (!f) {
            trap(e, Diagnostic::Kind::DerefUninitOrDropped, "access to dead frame slot", fs, depth);
            return {nullptr, nullptr, nullptr, true};
        }
        if (const FieldEntry* fe = f->dyn.find_direct_slot(ss.offset)) {
            const AbstractSlot& slot = f->slot_for(*fe);
            if (slot.alloc_id == ss.alloc_id) return {f, fe, &slot, false};
        }
        if (f->is_closed_world()) {
            trap(e, Diagnostic::Kind::DerefUninitOrDropped, "access to dropped slot", fs, depth);
            return {f, nullptr, nullptr, true};
        }
        return {f, nullptr, nullptr, false};
    }


Analyzer::ResolvedSlot Analyzer::resolve_slot_mut(const Ast::Expr* e, const SymbolicSlot& ss, FrameStack& fs,
                                                  size_t depth, bool require_cur_frame, bool require_direct) {
        assert(ss.alloc_id != 0 && "SymbolicSlot must never carry alloc_id == 0");
        if ((require_cur_frame && ss.frame_id != fs.cur().frame_id) ||
            (require_direct && !ss.field_path.empty())) {
            trap(e, Diagnostic::Kind::DerefUninitOrDropped, "invalid slot target", fs, depth);
            return {nullptr, nullptr, nullptr, true};
        }
        if (!fs.find(ss.frame_id)) {
            trap(e, Diagnostic::Kind::DerefUninitOrDropped, "access to dead frame slot", fs, depth);
            return {nullptr, nullptr, nullptr, true};
        }
        FrameEnv* f = fs.find_mut(ss.frame_id);
        if (FieldEntry* fe = f->dyn.find_direct_slot(ss.offset)) {
            AbstractSlot& slot = f->slot_for(*fe);
            if (slot.alloc_id == ss.alloc_id) return {f, fe, &slot, false};
        }
        if (f->is_closed_world()) {
            trap(e, Diagnostic::Kind::DerefUninitOrDropped, "access to dropped slot", fs, depth);
            return {f, nullptr, nullptr, true};
        }
        return {f, nullptr, nullptr, false};
    }


EvalRes Analyzer::eval_expr(const Ast::Expr* expr, FrameStack& fs, size_t depth, const Ast::ExprPtr* source) {
        if (!expr) return {AbstractValue::top(), false};
        if (pe && stats.visited_exprs >= pe->max_eval_steps) throw EvalBudgetExhausted{};
        ++stats.visited_exprs;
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
                std::optional<std::vector<Ast::ExprPtr>> items;
                std::vector<std::optional<size_t>> orig_to_res;
                auto ensure_items = [&](auto cur_it) {
                    if (!items) {
                        const size_t n = static_cast<size_t>(cur_it - seq.items.begin());
                        items.emplace(seq.items.begin(), cur_it);
                        orig_to_res.reserve(seq.items.size());
                        for (size_t k = 0; k < n; ++k) orig_to_res.push_back(k);
                    }
                };
                for (auto it = seq.items.begin(); it != seq.items.end(); ++it) {
                    const size_t idx = static_cast<size_t>(it - seq.items.begin());
                    const bool non_tail = loop && it + 1 != seq.items.end();
                    EvalRes r;
                    if (source && !loop && fs.cur().flow == FlowState::Normal &&
                        eval_mutual_scc(seq, idx, fs, depth, items, orig_to_res, r)) {
                        if (fs.cur().flow != FlowState::Normal && fs.cur().flow != FlowState::Broke) {
                            return {AbstractValue::bottom(), false};
                        }
                        pure = pure && r.pure;
                        last = std::move(r.val);
                        if (fs.cur().flow == FlowState::Broke && it + 1 != seq.items.end()) {
                            ensure_items(it);
                            orig_to_res.push_back(items->size());
                            items->push_back(std::move(r.residual));
                            break;
                        }
                        if (items) {
                            orig_to_res.push_back(items->size());
                            items->push_back(std::move(r.residual));
                        }
                        continue;
                    }
                    if (non_tail) ++loop->non_tail_depth;
                    r = eval_expr(it->get(), fs, depth, source ? &*it : nullptr);
                    if (non_tail) --loop->non_tail_depth;
                    if (source && seq.items.end() - it >= 3 && fs.cur().flow == FlowState::Normal &&
                        read_const<uint8_t>(r.val, rt.shapes.raw1_shape) == 1 &&
                        eval_bound_loop(*it, it[1], it[2], fs, depth, r.residual)) {
                        if (fs.cur().flow != FlowState::Normal) return {AbstractValue::bottom(), false};
                        if (!items && r.residual != *it) ensure_items(it);
                        if (items) {
                            orig_to_res.push_back(items->size());
                            items->push_back(std::move(r.residual));
                            orig_to_res.push_back(items->size());
                            items->push_back(it[1]);
                        }
                        pure = false;
                        ++it;
                        continue;
                    }
                    pure = pure && r.pure;
                    if (fs.cur().flow != FlowState::Normal) {
                        if (!source || fs.cur().flow != FlowState::Broke)
                            return {AbstractValue::bottom(), false};
                        if (it + 1 != seq.items.end()) {
                            last = std::move(r.val);
                            ensure_items(it);
                            orig_to_res.push_back(items->size());
                            items->push_back(std::move(r.residual));
                            break;
                        }
                    }
                    last = std::move(r.val);
                    if (!source) continue;
                    const bool discard = it + 1 != seq.items.end() && r.residual &&
                        std::holds_alternative<Ast::ValueExpr>(r.residual->node);
                    if (!items && (discard || r.residual != *it)) ensure_items(it);
                    if (items) {
                        if (discard) orig_to_res.push_back(std::nullopt);
                        else {
                            orig_to_res.push_back(items->size());
                            items->push_back(std::move(r.residual));
                        }
                    }
                }
                if (items && items->size() > 1)
                    return {std::move(last), pure, Ast::make_expr<Ast::SequenceExpr>(std::move(*items))};
                if (items || (source && seq.items.size() == 1)) return {std::move(last), pure, items ? items->front() : seq.items.front()};
                return {std::move(last), pure};
            },
            [&](const Ast::BuiltinExpr& b) -> EvalRes { return eval_builtin(expr, b, fs, depth, source); },
        }, expr->node);
        if (source && !res.residual) res.residual = *source;
        if (!pe) record_expr(fs.cur().frame_id, expr, res.val, res.pure);
        return res;
    }


EvalRes Analyzer::eval_branch(const Ast::Expr* expr, std::span<EvalRes> args,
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
        if (!c_ok || !t_ok || !e_ok) fs.mark_external_effect();
        if (auto cond = read_const<uint8_t>(args[0].val, rt.shapes.raw1_shape)) {
            EvalRes arm = eval_arm(expr, args[*cond != 0 ? 1 : 2], fs, depth);
            return {std::move(arm.val), args_pure && c_ok && t_ok && e_ok && arm.pure};
        }
        ++dynamic_branch_depth_;
        FrameStack t_fs = fs, e_fs = fs;
        EvalRes t_res = eval_arm(expr, args[1], t_fs, depth + 1);
        EvalRes e_res = eval_arm(expr, args[2], e_fs, depth + 1);
        --dynamic_branch_depth_;
        AbstractValue merged = merge_branch_stacks(rt.shapes, opts, fs, t_fs, e_fs, t_res.val, e_res.val, &escape);
        return {std::move(merged), args_pure && c_ok && t_ok && e_ok && t_res.pure && e_res.pure && fs.cur().flow == FlowState::Normal};
    }


EvalRes Analyzer::eval_block(const Ast::Expr* block_expr, std::span<EvalRes> args, FrameStack& fs, size_t depth,
                             bool emit_residual) {
        const auto ptr_sl = sl_of(rt.shapes.pointer_shape);
        const auto proto_sl = sl_of(rt.shapes.prototype_shape);
        const auto raw1_sl = sl_of(rt.shapes.raw1_shape);
        const auto sym_sl = sl_of(rt.shapes.symbol_shape);
        if (const ShapeLayout* p_sl = args[0].val.shape_layout(rt.shapes); p_sl && p_sl != proto_sl) {
            return trap(block_expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#block arg 0 not Prototype", fs, depth);
        }
        if (const ShapeLayout* m_sl = args[1].val.shape_layout(rt.shapes); m_sl && m_sl != raw1_sl) {
            return trap(block_expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#block arg 1 not Raw1", fs, depth);
        }
        for (size_t i = 2; i < args.size(); i += 3) {
            if (const ShapeLayout* s_sl = args[i].val.shape_layout(rt.shapes); s_sl && s_sl != sym_sl) {
                return trap(block_expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#block seed name not Symbol", fs, depth);
            }
            if (const ShapeLayout* sm_sl = args[i + 2].val.shape_layout(rt.shapes); sm_sl && sm_sl != raw1_sl) {
                return trap(block_expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#block seed mut not Raw1", fs, depth);
            }
        }
        const Ast::Expr* body = resolve_ast_proto_expr(args[0].val);
        auto is_mut = read_const<uint8_t>(args[1].val, rt.shapes.raw1_shape);
        const uint32_t child_fid = frame_id_for_block(block_expr, fs);
        const size_t num_seeds = (args.size() - 2) / 3;
        if (records[block_expr].seed_sites.size() < num_seeds) {
            records[block_expr].seed_sites.resize(num_seeds);
        }
        auto mark_all_seeds_unknown = [&]() {
            auto& ss = records[block_expr].seed_sites;
            for (size_t si = 0; si < num_seeds; ++si) ss[si].record_unknown(escape);
        };
        auto ffi_abi = [](const AbstractValue& pval) -> std::optional<std::pair<uint64_t, uint64_t>> {
            if (const auto* sp = std::get_if<SymbolicProto>(&pval.data); sp && sp->desc) {
                if (const auto* fe = std::get_if<FfiExternDesc>(&sp->desc->payload)) {
                    return std::pair{fe->binding.args_shape_addr, fe->binding.ret_shape_addr};
                }
            }
            if (const auto* sbf = std::get_if<SymbolicBoundFfi>(&pval.data)) {
                return std::pair{sbf->args_shape_addr, sbf->ret_shape_addr};
            }
            return std::nullopt;
        };
        const auto ffi = !body ? ffi_abi(args[0].val) : std::nullopt;
        if (!body && !ffi) {
            invalidate_loops();
            has_unknown_call_ = true;
            mark_all_seeds_unknown();
            for (size_t i = 2; i < args.size(); i += 3) escape.mark_value_escaped(args[i + 1].val);
            escape.mark_frame_escaped(child_fid);
            fs.clobber_escaped_frames(rt.shapes, &escape);
            fs.cur_mut().alloc_unknown_placeholder();
            record_frame_summary(block_expr, FrameSummary{child_fid, false, 0, 1, nullptr, {}, {}, {}, nullptr, true});
            return {AbstractValue::shaped(ptr_sl), false};
        }

        std::vector<uint64_t> seed_offsets;
        std::vector<const ShapeLayout*> seed_shapes;
        auto make_child = [&](bool widen_seeds, const FrameEnv* rec_frame) {
            FrameEnv c;
            c.frame_id = child_fid;
            seed_offsets.clear();
            seed_shapes.clear();
            const auto& original = std::get<Ast::BuiltinExpr>(block_expr->node).args;
            auto literal = [&](size_t i) { return std::holds_alternative<Ast::ValueExpr>(original[i]->node); };
            const auto* proto = std::get_if<Ast::BuiltinExpr>(&original[0]->node);
            bool stable_prefix = args[0].pure && proto && proto->kind == Ast::BuiltinKind::Proto &&
                proto->args.size() == 1 && std::holds_alternative<Ast::ValueExpr>(proto->args[0]->node) && literal(1);
            auto& seed_sites = records[block_expr].seed_sites;
            for (size_t i = 2; i < args.size(); i += 3) {
                const size_t seed_idx = (i - 2) / 3;
                const bool order_safe_to_strip =
                    args[i].pure && args[i + 2].pure && (args[i + 1].pure || stable_prefix);
                stable_prefix = stable_prefix && literal(i) && literal(i + 1) && literal(i + 2);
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
                            if (rec_frame && rec_frame->is_complete()) {
                                if (const FieldEntry* rfe = rec_frame->dyn.field(*sym)) {
                                    if (rfe->slot_state() == SlotState::Live &&
                                        abstract_values_equal(rt.shapes, sval, rec_frame->slot_for(*rfe).value)) {
                                        invariant = true;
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
                        const SlotKey sk = make_slot_key(c.frame_id, aid);
                        if (order_safe_to_strip) {
                            seed_sites[seed_idx].record_slot(sk, escape);
                        } else {
                            seed_sites[seed_idx].record_unknown(escape);
                            escape.mark_slot_live(sk);
                        }
                        if (!widened) escape.record_store(sk, args[i + 1].val);
                        (void)c.dyn.bind(*sym, off, addr_of(seed_sl));
                        c.invalidate_shape_cache();
                        seed_offsets.push_back(off);
                        seed_shapes.push_back(seed_sl);
                    } else {
                        escape.mark_value_escaped(args[i + 1].val);
                        uint32_t aid = 0;
                        const uint64_t off = c.alloc_slot(0, SlotState::Live, *sm != 0, AbstractValue::top(), aid);
                        const SlotKey sk = make_slot_key(c.frame_id, aid);
                        seed_sites[seed_idx].record_unknown(escape);
                        escape.mark_slot_live(sk);
                        (void)c.dyn.bind(*sym, off, 0);
                        c.has_untracked_layout = true;
                        c.invalidate_shape_cache();
                    }
                } else {
                    escape.mark_value_escaped(args[i + 1].val);
                    seed_sites[seed_idx].record_unknown(escape);
                    c.has_untracked_layout = true;
                    c.has_untracked_binds = true;
                    c.has_external_effect = true;
                    c.alloc_unknown_placeholder();
                }
            }
            return c;
        };

        if (ffi) {
            invalidate_loops();
            fs.push_frame(make_child(false, nullptr));
            EvalRes ffi_res = apply_ffi_call_effects(ffi->first, ffi->second, fs);
            FrameEnv done = fs.pop_frame();
            if (!done.is_closed_world()) escape.mark_frame_escaped(done.frame_id);
            const bool blk_escaped = !done.is_closed_world() || escape.is_frame_escaped(done.frame_id);
            record_frame_summary(block_expr, FrameSummary{
                done.frame_id, done.is_closed_world(), done.dyn.peak_size,
                done.dyn.open_shape.align ? done.dyn.open_shape.align : 1, nullptr, {},
                done.is_closed_world() ? std::move(seed_offsets) : std::vector<uint64_t>{},
                done.is_closed_world() ? std::move(seed_shapes) : std::vector<const ShapeLayout*>{},
                ffi_res.val.shape_layout(rt.shapes), blk_escaped});
            fs.mark_external_effect();
            if (const ShapeLayout* res_sl = ffi_res.val.shape_layout(rt.shapes); res_sl && is_mut) {
                uint32_t aid = 0;
                FrameEnv& cur = fs.cur_mut();
                const uint64_t off = cur.alloc_slot(addr_of(res_sl), SlotState::Live, *is_mut != 0, ffi_res.val, aid);
                return {AbstractValue::sym_slot({cur.frame_id, off, aid, {}, res_sl, static_cast<uint8_t>(*is_mut != 0)}), false};
            }
            uint32_t aid = 0;
            const uint8_t mut_b = is_mut ? static_cast<uint8_t>(*is_mut != 0) : 1;
            FrameEnv& cur = fs.cur_mut();
            const uint64_t off = cur.alloc_slot(0, SlotState::Live, mut_b != 0, AbstractValue::top(), aid);
            cur.has_untracked_layout = true;
            escape.mark_frame_escaped(cur.frame_id);
            return {AbstractValue::sym_slot({cur.frame_id, off, aid, {}, nullptr, mut_b}), false};
        }

        auto [outer_act, rec_count] = find_outermost_active(body);
        const bool is_outermost = (outer_act == nullptr);
        if (!is_outermost) {
            if (!can_unroll_rec(*outer_act, rec_count, depth)) {
                mark_all_seeds_unknown();
                for (size_t i = 2; i < args.size(); i += 3) escape.mark_value_escaped(args[i + 1].val);
                outer_act->hit_rec = true;
                FrameEnv rec_child = make_child(false, nullptr);
                if (!outer_act->rec_call_frame) {
                    outer_act->rec_call_frame = std::move(rec_child);
                } else {
                    widen_frame_slots_for_recursion(*outer_act->rec_call_frame, &rec_child);
                }
                fs.mark_external_effect();
                fs.weaken_all_mut(&escape);
                if (outer_act->in_fixpoint && is_mut) {
                    if (const ShapeLayout* ret_sl = outer_act->ret_val.shape_layout(rt.shapes)) {
                        uint32_t aid = 0;
                        FrameEnv& cur = fs.cur_mut();
                        const AbstractValue rval = ret_sl->size == 0
                            ? AbstractValue::constant(Value{addr_of(ret_sl), nullptr})
                            : AbstractValue::shaped(ret_sl);
                        const uint64_t off = cur.alloc_slot(addr_of(ret_sl), SlotState::Live, *is_mut != 0, rval, aid);
                        return {AbstractValue::sym_slot({cur.frame_id, off, aid, {}, ret_sl, static_cast<uint8_t>(*is_mut != 0)}), false};
                    }
                    if (outer_act->ret_val.is_bottom()) {
                        uint32_t aid = 0;
                        FrameEnv& cur = fs.cur_mut();
                        const uint64_t off = cur.alloc_slot(0, SlotState::Live, *is_mut != 0, AbstractValue::bottom(), aid);
                        return {AbstractValue::sym_slot({cur.frame_id, off, aid, {}, nullptr, static_cast<uint8_t>(*is_mut != 0)}), false};
                    }
                }
                uint32_t aid = 0;
                const uint8_t mut_b = is_mut ? static_cast<uint8_t>(*is_mut != 0) : 1;
                FrameEnv& cur = fs.cur_mut();
                const uint64_t off = cur.alloc_slot(0, SlotState::Live, mut_b != 0, AbstractValue::top(), aid);
                cur.has_untracked_layout = true;
                escape.mark_frame_escaped(cur.frame_id);
                return {AbstractValue::sym_slot({cur.frame_id, off, aid, {}, nullptr, mut_b}), false};
            }
        }

        FrameStack saved_fs;
        if (is_outermost) saved_fs = fs;
        fs.push_frame(make_child(false, nullptr));
        active_protos_.push_back(ActiveProto{body, true, false, false, false, dynamic_branch_depth_, 0,
                                             fs.cur().frame_id, fs.frames.size(), std::nullopt, std::nullopt});
        const auto* target = is_outermost ? direct_target(args[0]) : nullptr;
        const size_t versions_before = stats.recursive_versions;
        Ast::ExprPtr candidate;
        if (!target || !eval_seed_loop(target->ast, args, fs, depth))
            candidate = eval_expr(body, fs, is_outermost ? depth : depth + 1, target ? &target->ast : nullptr).residual;
        ActiveProto blk_act = std::move(active_protos_.back());
        active_protos_.pop_back();
        FrameEnv done = fs.pop_frame();

        if (is_outermost && blk_act.hit_rec) {
            constexpr int kMaxRetShapeIters = 4;
            auto run_block_iter = [&](const AbstractValue& guess, const FrameEnv* rec_frame,
                                      FrameStack& out_fs, FrameEnv& out_done, ActiveProto& out_act) {
                out_fs = saved_fs;
                out_fs.weaken_all_mut(&escape);
                out_fs.push_frame(make_child(true, rec_frame));
                active_protos_.push_back(ActiveProto{body, true, false, false, true, dynamic_branch_depth_, 0,
                                                     out_fs.cur().frame_id, out_fs.frames.size(),
                                                     std::nullopt, std::nullopt, guess});
                eval_expr(body, out_fs, depth);
                out_act = std::move(active_protos_.back());
                active_protos_.pop_back();
                out_done = out_fs.pop_frame();
                out_done.has_external_effect = true;
            };

            AbstractValue ret_shape = AbstractValue::bottom();
            bool converged = false;
            for (int iter = 0; iter < kMaxRetShapeIters; ++iter) {
                FrameStack iter_fs;
                FrameEnv iter_done;
                ActiveProto iter_act;
                run_block_iter(ret_shape, blk_act.rec_call_frame ? &*blk_act.rec_call_frame : nullptr,
                               iter_fs, iter_done, iter_act);

                bool seed_widened = false;
                if (iter_act.rec_call_frame) {
                    if (!blk_act.rec_call_frame) {
                        blk_act.rec_call_frame = std::move(iter_act.rec_call_frame);
                        seed_widened = true;
                    } else {
                        const FrameEnv before_rec = *blk_act.rec_call_frame;
                        widen_frame_slots_for_recursion(*blk_act.rec_call_frame, &*iter_act.rec_call_frame);
                        const FrameEnv& after_rec = *blk_act.rec_call_frame;
                        if (before_rec.has_untracked_layout != after_rec.has_untracked_layout ||
                            before_rec.has_untracked_binds != after_rec.has_untracked_binds ||
                            before_rec.dyn.open_shape.size != after_rec.dyn.open_shape.size ||
                            before_rec.dyn.open_shape.align != after_rec.dyn.open_shape.align ||
                            before_rec.dyn.entries.size() != after_rec.dyn.entries.size()) {
                            seed_widened = true;
                        } else {
                            for (size_t i = 0; i < before_rec.slot_vals.size(); ++i) {
                                if (!abstract_values_equal(rt.shapes, before_rec.slot_vals[i].value,
                                                           after_rec.slot_vals[i].value)) {
                                    seed_widened = true;
                                    break;
                                }
                            }
                        }
                    }
                }

                AbstractValue next_ret = ret_shape_of(rt.shapes, iter_done.break_acc);
                if (iter_done.flow == FlowState::Normal) {
                    if (iter_done.is_closed_world() && all_bound_typed(iter_done)) {
                        CloseOutcome cl_out = close_static_frame(rt, pool, opts, iter_done);
                        next_ret = join_ret_shape(rt.shapes, next_ret, ret_shape_of(rt.shapes, cl_out.value));
                    } else {
                        next_ret = AbstractValue::top();
                    }
                }

                if (!seed_widened && abstract_values_equal(rt.shapes, next_ret, ret_shape)) {
                    if (!ret_shape.is_bottom()) {
                        fs = std::move(iter_fs);
                        done = std::move(iter_done);
                        converged = true;
                    }
                    break;
                }
                ret_shape = std::move(next_ret);
            }
            if (!converged) {
                ActiveProto fallback_act;
                run_block_iter(AbstractValue::top(), nullptr, fs, done, fallback_act);
            }
        }

        if (!done.is_closed_world() || done.flow == FlowState::Unreachable) {
            escape.mark_frame_escaped(done.frame_id);
        }
        const bool blk_escaped = !done.is_closed_world() || escape.is_frame_escaped(done.frame_id);
        FrameSummary fsum{done.frame_id, done.is_closed_world(), done.dyn.peak_size,
                          done.dyn.open_shape.align ? done.dyn.open_shape.align : 1, nullptr, {},
                          done.is_closed_world() ? std::move(seed_offsets) : std::vector<uint64_t>{},
                          done.is_closed_world() ? std::move(seed_shapes) : std::vector<const ShapeLayout*>{},
                          done.break_acc.shape_layout(rt.shapes), blk_escaped,
                          !done.is_closed_world() || !done.break_acc.is_bottom()};

        if (done.flow == FlowState::Unreachable && done.break_acc.is_bottom()) {
            escape.mark_frame_escaped(done.frame_id);
            escape.mark_frame_escaped(fs.cur().frame_id);
            fsum.is_static_layout = false;
            fsum.frame_escaped = true;
            record_frame_summary(block_expr, std::move(fsum));
            fs.mark_external_effect();
            fs.cur_mut().flow = FlowState::Unreachable;
            return {AbstractValue::bottom(), false};
        }

        AbstractValue bval = done.break_acc;
        if (done.flow == FlowState::Normal) {
            for (size_t i = 0; i < done.dyn.entries.size(); ++i) {
                const FieldEntry& fe = done.dyn.entries[i];
                if (fe.is_bound() && fe.slot_state() == SlotState::Live) {
                    escape.mark_slot_live(make_slot_key(done.frame_id, done.slot_vals[i].alloc_id));
                }
            }
            if (all_bound_typed(done)) {
                CloseOutcome closed = close_static_frame(rt, pool, opts, done);
                if (fsum.is_static_layout && closed.closed.shape) {
                    fsum.closed_shape = closed.closed.shape;
                    fsum.closed_src_offsets = std::move(closed.closed.src_offsets);
                }
                bval = join_values(rt.shapes, opts, done.break_acc, closed.value, 0, &escape);
            } else {
                bval = AbstractValue::top();
            }
        }
        if (value_references_frame(bval, done.frame_id)) {
            escape.mark_frame_escaped(done.frame_id);
            fsum.frame_escaped = true;
        }
        record_frame_summary(block_expr, std::move(fsum));

        const uint32_t cur_idx = static_cast<uint32_t>(fs.frames.size() - 1);
        const bool mut_local = done.min_mutated_depth != UINT32_MAX;
        const bool mut_outside_parent = mut_local && done.min_mutated_depth < cur_idx;
        const bool hard_ext = done.has_external_effect || !is_mut.has_value() || done.flow == FlowState::Unreachable;
        const bool block_ext = hard_ext || mut_local;
        if (hard_ext) {
            fs.mark_external_effect();
        } else if (mut_outside_parent && fs.cur().min_mutated_depth > done.min_mutated_depth) {
            fs.cur_mut().min_mutated_depth = done.min_mutated_depth;
        }
        Ast::ExprPtr residual;
        if (pe && emit_residual && !blk_act.hit_rec && !block_ext) {
            residual = fold_block(args, bval, fs);
        }
        if (!residual && target && !blk_act.hit_rec) {
            residual = specialize(*target, candidate, args, versions_before != stats.recursive_versions);
        }
        if (const ShapeLayout* res_sl = bval.shape_layout(rt.shapes); res_sl && is_mut) {
            uint32_t aid = 0;
            FrameEnv& cur = fs.cur_mut();
            const uint64_t off = cur.alloc_slot(addr_of(res_sl), SlotState::Live, *is_mut != 0, bval, aid);
            escape.record_store(make_slot_key(cur.frame_id, aid), bval);
            return {AbstractValue::sym_slot({cur.frame_id, off, aid, {}, res_sl, static_cast<uint8_t>(*is_mut != 0)}), false, std::move(residual)};
        }
        fs.mark_external_effect();
        escape.mark_value_escaped(bval);
        uint32_t aid = 0;
        const uint8_t mut_b = is_mut ? static_cast<uint8_t>(*is_mut != 0) : 1;
        FrameEnv& cur = fs.cur_mut();
        const uint64_t off = cur.alloc_slot(0, SlotState::Live, mut_b != 0, AbstractValue::top(), aid);
        cur.has_untracked_layout = true;
        escape.mark_frame_escaped(cur.frame_id);
        return {AbstractValue::sym_slot({cur.frame_id, off, aid, {}, nullptr, mut_b}), false, std::move(residual)};
    }


const Ast::Expr* Analyzer::resolve_ast_proto_expr(const AbstractValue& pval) const noexcept {
        if (const auto* sp = std::get_if<SymbolicProto>(&pval.data); sp && sp->desc) {
            if (const auto* ap = std::get_if<AstProtoDesc>(&sp->desc->payload)) return ap->ast.get();
        }
        return nullptr;
    }


void Analyzer::widen_frame_slots_for_recursion(FrameEnv& dst, const FrameEnv* rec_frame) {
        auto widen_slot = [&](AbstractValue& val) {
            const ShapeLayout* sl = val.shape_layout(rt.shapes);
            if (sl && sl->size > 0) {
                escape.mark_value_escaped(val);
                val = AbstractValue::shaped(sl);
            } else if (!sl) {
                escape.mark_value_escaped(val);
                val = AbstractValue::top();
            }
        };
        if (!rec_frame) {
            for (auto& slot : dst.slot_vals) widen_slot(slot.value);
            return;
        }
        bool layout_mismatch = rec_frame->has_untracked_layout || rec_frame->has_untracked_binds ||
                               dst.dyn.entries.size() != rec_frame->dyn.entries.size() ||
                               dst.dyn.open_shape.size != rec_frame->dyn.open_shape.size ||
                               dst.dyn.open_shape.align != rec_frame->dyn.open_shape.align;
        for (size_t i = 0; i < dst.dyn.entries.size(); ++i) {
            const FieldEntry& fe = dst.dyn.entries[i];
            AbstractSlot& slot = dst.slot_vals[i];
            bool matched = false;
            if (fe.is_bound()) {
                if (const FieldEntry* rfe = rec_frame->dyn.field(fe.sym)) {
                    if (rfe->offset() != fe.offset() || rfe->state != fe.state ||
                        rfe->sub_shape_addr() != fe.sub_shape_addr() || rfe->mutability() != fe.mutability()) {
                        layout_mismatch = true;
                    } else {
                        const AbstractSlot& rslot = rec_frame->slot_for(*rfe);
                        AbstractValue joined = join_values(rt.shapes, opts, slot.value, rslot.value, 0, &escape);
                        if (!abstract_values_equal(rt.shapes, slot.value, joined)) {
                            escape.mark_value_escaped(slot.value);
                            escape.mark_value_escaped(rslot.value);
                            slot.value = weaken_to_shape(joined.shape_layout(rt.shapes));
                        }
                        matched = true;
                    }
                } else {
                    layout_mismatch = true;
                }
            }
            if (!matched) widen_slot(slot.value);
        }
        if (layout_mismatch) {
            dst.has_untracked_layout = true;
            dst.has_untracked_binds = true;
            dst.invalidate_shape_cache();
        }
    }


void Analyzer::clobber_current_frame(FrameEnv& f) {
        escape.mark_frame_escaped(f.frame_id);
        for (auto& slot : f.slot_vals) {
            escape.mark_value_escaped(slot.value);
            slot.value = weaken_to_shape(slot.value.shape_layout(rt.shapes));
        }
        f.has_untracked_layout = true;
        f.has_untracked_binds = true;
        f.has_external_effect = true;
        f.alloc_unknown_placeholder();
    }


EvalRes Analyzer::eval_ast_proto_body(const Ast::Expr* body, FrameStack& fs, size_t depth,
                                      const Ast::AstProtoVal* target, LoopBinding* binding, bool branch_arm) {
        auto finish_specialize = [&](EvalRes& res, const FrameStack& out_fs, size_t versions_before, bool blocked) {
            res.pure = res.pure && out_fs.cur().flow == FlowState::Normal;
            if (!target || binding || blocked) {
                res.residual.reset();
            } else if (!branch_arm) {
                const auto flow = out_fs.cur().flow;
                const bool can_specialize = flow == FlowState::Broke ||
                    (flow == FlowState::Normal && !(res.pure && res.val.is_const()));
                if (can_specialize) {
                    res.residual = specialize(*target, res.residual, {}, versions_before != stats.recursive_versions);
                } else {
                    res.residual.reset();
                }
            }
        };
        auto [outer_act, rec_count] = find_outermost_active(body);
        if (outer_act) {
            const bool same_frame = !outer_act->is_block &&
                                    fs.cur().frame_id == outer_act->entry_frame_id &&
                                    fs.frames.size() == outer_act->entry_stack_depth;
            if (!can_unroll_rec(*outer_act, rec_count, depth)) {
                if (same_frame && branch_arm && can_bypass_branch_arm(body, fs)) {
                    active_protos_.push_back(ActiveProto{body, false, false, false, false, dynamic_branch_depth_, 0,
                                                         fs.cur().frame_id, fs.frames.size(), std::nullopt, std::nullopt,
                                                         AbstractValue::bottom(), /*is_branch_arm=*/true, /*is_unroll=*/true});
                    EvalRes r = eval_expr(body, fs, depth + 1);
                    active_protos_.pop_back();
                    return {std::move(r.val), r.pure && fs.cur().flow == FlowState::Normal};
                }
                if (same_frame) {
                    outer_act->hit_rec = true;
                    if (fs.cur().flow == FlowState::Normal) {
                        if (!outer_act->back_acc) outer_act->back_acc = fs;
                        else join_loop_stacks(rt.shapes, opts, *outer_act->back_acc, fs, false, &escape);
                    }
                    fs.mark_external_effect();
                    fs.weaken_all_mut(&escape);
                    return {outer_act->ret_val, false};
                }
                if (outer_act->is_block) {
                    outer_act->hit_rec = true;
                    fs.mark_external_effect();
                    fs.weaken_all_mut(&escape);
                    clobber_current_frame(fs.cur_mut());
                    fs.cur_mut().break_acc = AbstractValue::top();
                    return {AbstractValue::top(), false};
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
                fs.weaken_all_mut(&escape);
                clobber_current_frame(fs.cur_mut());
                fs.cur_mut().break_acc = AbstractValue::top();
                return {AbstractValue::top(), false};
            }
            active_protos_.push_back(ActiveProto{body, false, false, false, false, dynamic_branch_depth_, 0,
                                                 fs.cur().frame_id, fs.frames.size(), std::nullopt, std::nullopt,
                                                 AbstractValue::bottom(), branch_arm, /*is_unroll=*/true});
            const size_t versions_before = stats.recursive_versions;
            EvalRes r = eval_expr(body, fs, depth + 1, target && !binding ? &target->ast : nullptr);
            active_protos_.pop_back();
            finish_specialize(r, fs, versions_before, outer_act->hit_rec || outer_act->hit_cross_frame_rec);
            return r;
        }

        constexpr int kMaxFixpointIters = 4;
        FrameStack iter_in = fs;
        FrameStack cur_fs = iter_in;
        active_protos_.push_back(ActiveProto{body, false, false, false, false, dynamic_branch_depth_, 0,
                                             cur_fs.cur().frame_id, cur_fs.frames.size(), std::nullopt, std::nullopt,
                                             AbstractValue::bottom(), branch_arm, /*is_unroll=*/false});
        const size_t versions_before = stats.recursive_versions;
        active_protos_.back().in_fixpoint = binding != nullptr;
        EvalRes r = eval_expr(body, cur_fs, depth, target && !binding ? &target->ast : nullptr);
        ActiveProto act = std::move(active_protos_.back());
        active_protos_.pop_back();
        if (!act.hit_rec) {
            if (act.hit_cross_frame_rec) {
                FrameStack widened_fs = iter_in;
                widened_fs.weaken_all_mut(&escape);
                widen_frame_slots_for_recursion(widened_fs.cur_mut(), act.rec_call_frame ? &*act.rec_call_frame : nullptr);
                active_protos_.push_back(ActiveProto{body, false, false, false, true, dynamic_branch_depth_, 0,
                                                     widened_fs.cur().frame_id, widened_fs.frames.size(), std::nullopt, std::nullopt,
                                                     AbstractValue::top()});
                EvalRes rw = eval_expr(body, widened_fs, depth);
                active_protos_.pop_back();
                cur_fs.weaken_all_mut(&escape);
                const FrameEnv& wf = widened_fs.cur();
                FrameEnv& ccf = cur_fs.cur_mut();
                ccf.break_acc = join_values(rt.shapes, opts, ccf.break_acc, wf.break_acc, 0, &escape);
                if (wf.has_untracked_layout) ccf.has_untracked_layout = true;
                if (wf.has_untracked_binds) ccf.has_untracked_binds = true;
                if (wf.has_external_effect) ccf.has_external_effect = true;
                r.val = join_values(rt.shapes, opts, r.val, rw.val, 0, &escape);
                fs = std::move(cur_fs);
                fs.mark_external_effect();
                return {std::move(r.val), false};
            }
            fs = std::move(cur_fs);
            finish_specialize(r, fs, versions_before, false);
            return r;
        }

        AbstractValue ret_in = AbstractValue::bottom();
        bool converged = false;
        const bool skip_fp_iters = in_escaped_pass_ || iter_in.cur().has_untracked_binds;
        if (!skip_fp_iters) for (int iter = 0; iter < kMaxFixpointIters; ++iter) {
            ++stats.fixpoint_iterations;
            FrameStack next_in = iter_in;
            if (act.back_acc) {
                join_loop_stacks(rt.shapes, opts, next_in, *act.back_acc, iter >= 1, &escape);
            }
            AbstractValue next_ret = join_values(rt.shapes, opts, ret_in, r.val, 0, &escape);
            if (iter >= 1 && !abstract_values_equal(rt.shapes, ret_in, next_ret)) {
                escape.mark_value_escaped(next_ret);
                const ShapeLayout* sl = next_ret.shape_layout(rt.shapes);
                if (!sl) next_ret = AbstractValue::top();
                else if (sl->size > 0) next_ret = AbstractValue::shaped(sl);
            }
            if (frame_stacks_equal(rt.shapes, iter_in, next_in) &&
                abstract_values_equal(rt.shapes, ret_in, next_ret)) {
                converged = true;
                break;
            }
            iter_in = std::move(next_in);
            ret_in = std::move(next_ret);
            cur_fs = iter_in;
            active_protos_.push_back(ActiveProto{body, false, false, false, true, dynamic_branch_depth_, 0,
                                                 cur_fs.cur().frame_id, cur_fs.frames.size(), std::nullopt, std::nullopt, ret_in});
            r = eval_expr(body, cur_fs, depth);
            act = std::move(active_protos_.back());
            active_protos_.pop_back();
        }
        if (!converged) {
            iter_in.weaken_all_mut(&escape);
            clobber_current_frame(iter_in.cur_mut());
            cur_fs = iter_in;
            active_protos_.push_back(ActiveProto{body, false, false, false, true, dynamic_branch_depth_, 0,
                                                 cur_fs.cur().frame_id, cur_fs.frames.size(), std::nullopt, std::nullopt, AbstractValue::top()});
            r = eval_expr(body, cur_fs, depth);
            active_protos_.pop_back();
        }
        Ast::ExprPtr residual;
        if (binding && binding->safe && converged && act.back_acc && !act.hit_cross_frame_rec &&
            cur_fs.cur().flow == FlowState::Normal && cur_fs.cur().break_acc.is_bottom() &&
            !iter_in.cur().has_untracked_binds && !ret_in.is_bottom()) {
            auto covered = iter_in;
            join_loop_stacks(rt.shapes, opts, covered, fs, false, &escape);
            if (frame_stacks_equal(rt.shapes, iter_in, covered))
                residual = recursive_version(*binding, iter_in, ret_in, depth);
        }
        if (!same_complete_frame_shape(cur_fs.cur(), iter_in.cur())) {
            FrameEnv& ccf = cur_fs.cur_mut();
            ccf.has_untracked_layout = true;
            if (!same_bound_frame_shape(ccf, iter_in.cur())) {
                ccf.has_untracked_binds = true;
            }
            ccf.invalidate_shape_cache();
        }
        fs = std::move(cur_fs);
        fs.mark_external_effect();
        return {std::move(r.val), false, std::move(residual)};
    }

Ast::ExprPtr Analyzer::recursive_version(LoopBinding& binding, const FrameStack& entry,
                                         const AbstractValue& ret, size_t depth) {
    const auto* body = binding.target->ast.get();
    auto& versions = loop_versions[body];
    for (const auto& v : versions) {
        if (v.sym == binding.sym && frame_stacks_equal(rt.shapes, entry, v.entry) &&
            abstract_values_equal(rt.shapes, ret, v.result)) return v.body;
    }
    const size_t saved_cloned = stats.cloned_nodes;
    const auto saved_copies = copies;
    FrameStack probe = entry;
    active_protos_.push_back(ActiveProto{body, false, false, false, true, dynamic_branch_depth_, 0,
                                         probe.cur().frame_id, probe.frames.size(), std::nullopt, std::nullopt, ret});
    binding.emitting = true;
    auto candidate = eval_expr(body, probe, depth, &binding.target->ast);
    binding.emitting = false;
    auto emitted = std::move(active_protos_.back());
    active_protos_.pop_back();
    auto rollback = [&]() -> Ast::ExprPtr {
        stats.cloned_nodes = saved_cloned;
        copies = saved_copies;
        return {};
    };
    if (!binding.safe || !emitted.back_acc || emitted.hit_cross_frame_rec || candidate.residual.get() == body ||
        probe.cur().flow != FlowState::Normal || !probe.cur().break_acc.is_bottom()) return rollback();

    // The emitted backedges must be covered without widening; probe effects never reach the caller.
    auto covered = entry;
    join_loop_stacks(rt.shapes, opts, covered, *emitted.back_acc, false, &escape);
    auto joined = join_values(rt.shapes, opts, ret, candidate.val, 0, &escape);
    if (!frame_stacks_equal(rt.shapes, entry, covered) || !abstract_values_equal(rt.shapes, ret, joined)) return rollback();
    auto version = clone_version(*binding.target, candidate.residual, 3);
    if (!version) return rollback();
    versions.push_back({binding.sym, entry, ret, version});
    return version;
}


EvalRes Analyzer::apply_ffi_call_effects(uint64_t args_shape_addr, uint64_t ret_shape_addr, FrameStack& fs) {
        fs.mark_external_effect();
        const FrameEnv& cur = fs.cur();
        bool exact_args = false;
        if (cur.is_closed_world() && args_shape_addr != 0) {
            const ShapeLayout* args_sl = sl_of(args_shape_addr);
            if (args_sl && (args_sl->size == 0 || !args_sl->is_leaf())) {
                std::vector<SlotKey> arg_keys;
                std::vector<const AbstractValue*> arg_vals;
                bool all_matched = true;
                if (!args_sl->is_leaf()) {
                    const FieldEntry* arr = args_sl->fields.entries_begin();
                    for (uint32_t i = 0; i < args_sl->fields.count; ++i) {
                        const ShapeLayout* sub = sl_of(arr[i].sub_shape_addr());
                        if (!sub || sub->size == 0) continue;
                        const FieldEntry* fe = cur.dyn.field(arr[i].sym);
                        if (!fe || fe->slot_state() != SlotState::Live ||
                            fe->sub_shape_addr() != arr[i].sub_shape_addr()) {
                            all_matched = false;
                            break;
                        }
                        const AbstractSlot& slot = cur.slot_for(*fe);
                        arg_keys.push_back(make_slot_key(cur.frame_id, slot.alloc_id));
                        arg_vals.push_back(&slot.value);
                    }
                }
                if (all_matched) {
                    exact_args = true;
                    for (size_t i = 0; i < arg_keys.size(); ++i) {
                        escape.mark_slot_live(arg_keys[i]);
                        escape.mark_value_escaped(*arg_vals[i]);
                    }
                }
            }
        }
        if (!exact_args) {
            escape.mark_frame_escaped(cur.frame_id);
            for (const auto& slot : cur.slot_vals) escape.mark_value_escaped(slot.value);
        }
        // C FFI lacks LangRtCtx* (cannot mutate frame layout/binds), but can still
        // mutate Lang memory through passed or externally reachable pointers.
        fs.weaken_all_mut(&escape);
        for (;;) {
            const size_t before_esc = escape.escaped.size();
            bool weakened_any = false;
            for (size_t fi = 0; fi < fs.frames.size(); ++fi) {
                const FrameEnv& cf = *fs.frames[fi];
                bool need_detach = false;
                for (size_t si = 0; si < cf.dyn.entries.size(); ++si) {
                    const FieldEntry& fe = cf.dyn.entries[si];
                    if (fe.mutability() || fe.slot_state() != SlotState::Live) continue;
                    if (!escape.is_slot_escaped(make_slot_key(cf.frame_id, cf.slot_vals[si].alloc_id))) continue;
                    if (!is_plain_shaped(cf.slot_vals[si].value, sl_of(fe.sub_shape_addr()))) {
                        need_detach = true;
                        break;
                    }
                }
                if (!need_detach) continue;
                FrameEnv& f = fs.detach(fi);
                for (size_t si = 0; si < f.dyn.entries.size(); ++si) {
                    const FieldEntry& fe = f.dyn.entries[si];
                    if (fe.mutability() || fe.slot_state() != SlotState::Live) continue;
                    if (!escape.is_slot_escaped(make_slot_key(f.frame_id, f.slot_vals[si].alloc_id))) continue;
                    const ShapeLayout* sl = sl_of(fe.sub_shape_addr());
                    if (is_plain_shaped(f.slot_vals[si].value, sl)) continue;
                    escape.mark_value_escaped(f.slot_vals[si].value);
                    f.slot_vals[si].value = weaken_to_shape(sl);
                    weakened_any = true;
                }
            }
            if (!weakened_any && escape.escaped.size() == before_esc) break;
        }
        return {ret_shape_addr ? AbstractValue::shaped(sl_of(ret_shape_addr)) : AbstractValue::top(), false};
    }


EvalRes Analyzer::eval_proto(const Ast::Expr* site, const AbstractValue& pval, FrameStack& fs, size_t depth,
                              bool branch_arm) {
        if (const auto* sp = std::get_if<SymbolicProto>(&pval.data); sp && sp->desc) {
            if (!std::holds_alternative<IntrinsicDesc>(sp->desc->payload) &&
                !std::holds_alternative<AstProtoDesc>(sp->desc->payload)) invalidate_loops();
            return std::visit(Utility::Overloaded{
                [&](const IntrinsicDesc& id) -> EvalRes { return eval_intrinsic_abs(site, id.spec, fs, depth); },
                [&](const AstProtoDesc& ap) -> EvalRes {
                    if (!ap.ast) return {AbstractValue::top(), false};
                    return eval_ast_proto_body(ap.ast.get(), fs, depth, nullptr, nullptr, branch_arm);
                },
                [&](const FfiBindPtrDesc& fb) -> EvalRes {
                    fs.mark_external_effect();
                    const FrameEnv& cur = fs.cur();
                    const FieldEntry* fe = (!cur.has_untracked_binds && !cur.has_untracked_layout)
                        ? cur.dyn.field(fb.spec.fn_slot)
                        : nullptr;
                    if (fe && fe->is_bound()) {
                        escape.mark_slot_live(make_slot_key(cur.frame_id, cur.slot_for(*fe).alloc_id));
                    } else {
                        escape.mark_frame_escaped(cur.frame_id);
                    }
                    return {AbstractValue::sym_bound_ffi(fb.spec.args_shape_addr, fb.spec.ret_shape_addr), false};
                },
                [&](const FfiExternDesc& fe) -> EvalRes {
                    return apply_ffi_call_effects(fe.binding.args_shape_addr, fe.binding.ret_shape_addr, fs);
                },
                [&](const AotFnDesc&) -> EvalRes {
                    has_unknown_call_ = true;
                    fs.clobber_all_frames(&escape);
                    return {AbstractValue::top(), false};
                },
            }, sp->desc->payload);
        }
        if (const auto* sbf = std::get_if<SymbolicBoundFfi>(&pval.data)) {
            invalidate_loops();
            return apply_ffi_call_effects(sbf->args_shape_addr, sbf->ret_shape_addr, fs);
        }
        invalidate_loops();
        has_unknown_call_ = true;
        fs.clobber_all_frames(&escape);
        return {AbstractValue::top(), false};
    }

    // ========================================================================
    // 3. All 6 Core Intrinsic Classes (SSOT via Runtime::intrinsic_signature)
    // ========================================================================


std::optional<Diagnostic::Kind> Analyzer::check_int_ub(const IntBinOp& op, Value av, Value bv) const noexcept {
        switch (check_int_binop_ub(op, av.ptr, bv.ptr)) {
            case ScalarUbKind::None: return std::nullopt;
            case ScalarUbKind::DivByZero:
            case ScalarUbKind::SignedOverflow: return Diagnostic::Kind::DivByZero;
            case ScalarUbKind::ShiftOutOfRange: return Diagnostic::Kind::ShiftOutOfRange;
        }
        return std::nullopt;
    }


EvalRes Analyzer::eval_intrinsic_abs(const Ast::Expr* site, const IntrinsicSpec& spec, FrameStack& fs, size_t depth) {
        const auto& cur = fs.cur();
        if (!pe && site && cur.is_closed_world()) {
            const ShapeLayout* sl = sl_of(cur.dyn.intern_open_shape(rt.shapes));
            auto [it, ins] = intrinsic_frame_shapes.emplace(FrameExprKey{cur.frame_id, site}, sl);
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
            const AbstractSlot* slot = fe ? &cur.slot_for(*fe) : nullptr;
            if (slot) {
                escape.mark_slot_live(make_slot_key(cur.frame_id, slot->alloc_id));
            }
            if (!fe || !slot || fe->slot_state() != SlotState::Live) {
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
            if (const ShapeLayout* sl = slot->value.shape_layout(rt.shapes)) {
                if ((req.shape && sl != req.shape) || (req.width != 0 && sl->size != req.width)) {
                    return trap(site, Diagnostic::Kind::InvalidBuiltinArgShape, "intrinsic: input slot shape/width mismatch", fs, depth);
                }
            } else if (req.shape || req.width != 0) {
                has_unverified_arg = true;
            }
            abs_args[abs_count++] = &slot->value;
            if (const auto* cv = std::get_if<Value>(&slot->value.data)) seeds[seed_count++] = {req.sym, *cv};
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
                if (aa && ab) {
                    if (aa->shape && ab->shape) {
                        ++stats.intrinsic_evals;
                        return {push_const<uint8_t>(pool, rt.shapes.raw1_shape, aa->shape == ab->shape ? 1 : 0), true};
                    }
                    if ((aa->shape && ab->has_frame) || (aa->has_frame && ab->shape)) {
                        ++stats.intrinsic_evals;
                        return {push_const<uint8_t>(pool, rt.shapes.raw1_shape, 0), true};
                    }
                }
                auto z0 = read_const<uint64_t>(*abs_args[0], rt.shapes.raw8_shape);
                auto z1 = read_const<uint64_t>(*abs_args[1], rt.shapes.raw8_shape);
                const bool aa_nonnull = aa && (!aa->has_frame || aa->alloc_id != 0 || aa->offset < (1ULL << 32));
                const bool ab_nonnull = ab && (!ab->has_frame || ab->alloc_id != 0 || ab->offset < (1ULL << 32));
                if ((aa_nonnull && z1 && *z1 == 0) || (ab_nonnull && z0 && *z0 == 0)) {
                    ++stats.intrinsic_evals;
                    return {push_const<uint8_t>(pool, rt.shapes.raw1_shape, 0), true};
                }
            }
            if (const auto* ib = std::get_if<IntBinOp>(&spec);
                ib && ib->width == 8 && (ib->op == IntBinKind::Add || ib->op == IntBinKind::Sub) &&
                abs_args[0] && abs_args[1]) {
                auto fold_frame_offset = [&](const SymbolicAddr& base, uint64_t delta, bool is_sub) -> std::optional<AbstractValue> {
                    if (!base.has_frame || delta >= (1ULL << 32)) return std::nullopt;
                    if (is_sub && delta > base.offset) return std::nullopt;
                    const uint64_t new_off = is_sub ? (base.offset - delta) : (base.offset + delta);
                    if (new_off >= (1ULL << 32)) return std::nullopt;
                    uint32_t new_aid = base.alloc_id;
                    if (delta != 0) {
                        new_aid = 0;
                        if (base.offset == 0 && base.alloc_id == 0) {
                            if (const FrameEnv* tf = fs.find(base.frame_id)) {
                                if (const FieldEntry* fe = tf->dyn.find_direct_slot(new_off)) {
                                    new_aid = tf->slot_for(*fe).alloc_id;
                                }
                            }
                        }
                    }
                    ++stats.intrinsic_evals;
                    return AbstractValue::sym_frame_addr(base.frame_id, new_off, new_aid);
                };
                const auto* aa = std::get_if<SymbolicAddr>(&abs_args[0]->data);
                const auto* ab = std::get_if<SymbolicAddr>(&abs_args[1]->data);
                auto ca = read_const<uint64_t>(*abs_args[0], rt.shapes.raw8_shape);
                auto cb = read_const<uint64_t>(*abs_args[1], rt.shapes.raw8_shape);
                if (aa && cb) {
                    if (auto r = fold_frame_offset(*aa, *cb, ib->op == IntBinKind::Sub)) return {*r, true};
                } else if (ib->op == IntBinKind::Add && ab && ca) {
                    if (auto r = fold_frame_offset(*ab, *ca, false)) return {*r, true};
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

} // namespace Detail


ConstPropAnalysis analyze_ast(const Ast::ExprPtr& root, const ConstPropOptions& opts) {
    ConstPropAnalysis res;
    res.analyzed_root = root.get();
    if (!opts.enabled || !root) return res;

    const bool profile = Profiler::enabled();
    const double start = profile ? Profiler::elapsed_sec() : 0;
    constexpr size_t kMiniStack = 1024ULL * 1024ULL;
    res.rt = std::make_shared<RuntimeContext>(kMiniStack, kMiniStack);
    res.const_pool = std::make_shared<Utility::VirtualStack>(opts.const_pool_reserve_bytes);

    Analyzer analyzer(*res.rt, *res.const_pool, opts, res.stats, res.diagnostics);
    analyzer.run(root);

    // DAG consensus closure: if any slot-op or #block seed site touches multiple slots
    // across different invocations/branches and cannot be eliminated (unknown target or
    // at least one target slot is live/escaped), it will survive in the rewritten AST
    // and execute on ALL its target slots — so all target slots of that site must be
    // kept alive too.
    {
        struct SiteRef {
            const ExprRecord::SlotTargetSet* ts = nullptr;
            bool may_trap = false;
        };
        std::vector<SiteRef> sites;
        sites.reserve(analyzer.records.size());
        for (const auto& [e, rec] : analyzer.records) {
            if (!rec.visited) continue;
            if (!rec.targets.slots.empty()) sites.push_back({&rec.targets, rec.may_trap_self});
            for (const auto& ss : rec.seed_sites) {
                if (!ss.slots.empty()) sites.push_back({&ss, rec.may_trap_self});
            }
        }
        std::unordered_map<SlotKey, std::vector<size_t>> slot_to_sites;
        std::vector<uint8_t> site_kept(sites.size(), 0);
        std::vector<SlotKey> wl;
        auto keep_site = [&](size_t si) {
            if (site_kept[si]) return;
            site_kept[si] = 1;
            for (SlotKey k : sites[si].ts->slots) {
                if (analyzer.escape.is_slot_dead(k)) {
                    analyzer.escape.mark_slot_live(k);
                    wl.push_back(k);
                }
            }
        };
        for (size_t si = 0; si < sites.size(); ++si) {
            const SiteRef& s = sites[si];
            bool keep = s.ts->unknown || s.may_trap;
            if (!keep) {
                for (SlotKey k : s.ts->slots) {
                    if (!analyzer.escape.is_slot_dead(k)) { keep = true; break; }
                }
            }
            if (keep) {
                keep_site(si);
            } else {
                for (SlotKey k : s.ts->slots) slot_to_sites[k].push_back(si);
            }
        }
        while (!wl.empty()) {
            const SlotKey k = wl.back();
            wl.pop_back();
            if (auto it = slot_to_sites.find(k); it != slot_to_sites.end()) {
                for (size_t si : it->second) keep_site(si);
            }
        }
    }

    res.exprs.reserve(analyzer.records.size());
    for (const auto& [e, rec] : analyzer.records) {
        if (!rec.visited) continue;
        res.exprs.emplace(e, ExprInfo{rec.summary, rec.pure, std::nullopt});
    }
    for (auto& [blk, fsum] : analyzer.frame_summaries) {
        fsum.frame_escaped = fsum.frame_escaped || analyzer.escape.is_frame_escaped(fsum.frame_id);
        res.exprs[blk].frame = std::move(fsum);
    }
    res.frame_exprs = std::move(analyzer.frame_expr_vals);
    for (auto& [key, sl] : analyzer.intrinsic_frame_shapes) {
        if (sl) res.intrinsic_frames.emplace(key, sl);
    }
    res.mem_proofs = std::move(analyzer.mem_proofs);

    auto plan = std::make_shared<RewritePlan>();
    plan->records = std::move(analyzer.records);
    plan->escape = std::move(analyzer.escape);
    res.rewrite_plan = std::move(plan);
    if (profile) {
        std::fprintf(stderr, "[profile] opt.analyze: %.3f ms visits=%zu recorded_exprs=%zu iterations=%zu unrolls=%zu\n",
                     (Profiler::elapsed_sec() - start) * 1000, res.stats.visited_exprs, res.exprs.size(),
                     res.stats.fixpoint_iterations, res.stats.recursive_unrolls);
    }
    return res;
}

RewriteResult rewrite_ast(const Ast::ExprPtr& root, const ConstPropAnalysis& analysis) {
    RewriteResult res;
    res.root = root;
    if (!root) return res;
    if (analysis.analyzed_root != root.get()) {
        throw std::runtime_error(
            "Opt::rewrite_ast: ConstPropAnalysis does not match AST root");
    }
    if (!analysis.rt || !analysis.rewrite_plan) return res;

    const bool profile = Profiler::enabled();
    const double start = profile ? Profiler::elapsed_sec() : 0;
    RewriteOutcome rw = Detail::rewrite_ast(
        *analysis.rt, analysis.rewrite_plan->records, analysis.rewrite_plan->escape, res.stats, root);
    if (profile) {
        const auto& s = res.stats;
        std::fprintf(stderr, "[profile] opt.rewrite: %.3f ms changed=%d dead_slots=%zu dead_binds=%zu dead_writes=%zu\n",
                     (Profiler::elapsed_sec() - start) * 1000, static_cast<int>(rw.changed),
                     s.eliminated_dead_slots, s.eliminated_dead_binds, s.eliminated_dead_writes);
    }
    res.root = std::move(rw.root);
    res.changed = rw.changed;
    return res;
}

ConstPropResult const_propagation(const Ast::ExprPtr& root, const ConstPropOptions& opts) {
    ConstPropResult res;
    res.root = root;
    if (!opts.enabled || !root) return res;

    RewriteResult pe = partial_eval(root, opts);
    ConstPropAnalysis an = analyze_ast(pe.root, opts);
    RewriteResult rw = rewrite_ast(pe.root, an);
    res.root = std::move(rw.root);
    res.changed = pe.changed || rw.changed;
    res.stats = pe.stats;
    res.stats.visited_exprs += an.stats.visited_exprs;
    res.stats.fixpoint_iterations += an.stats.fixpoint_iterations;
    res.stats.recursive_unrolls += an.stats.recursive_unrolls;
    res.stats.intrinsic_evals += an.stats.intrinsic_evals;
    res.stats.eliminated_dead_slots += rw.stats.eliminated_dead_slots;
    res.stats.eliminated_dead_binds += rw.stats.eliminated_dead_binds;
    res.stats.eliminated_dead_writes += rw.stats.eliminated_dead_writes;
    res.diagnostics = std::move(an.diagnostics);
    if (!res.diagnostics.empty()) res.diagnostic_root = std::move(pe.root);
    return res;
}

} // namespace reverSilly::Lang::Opt
