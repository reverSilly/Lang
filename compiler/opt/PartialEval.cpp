#include "AstConstPropAnalyzer.h"
#include "../runtime/AstValueBridge.h"
#include "../runtime/Profiler.h"

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <string_view>

namespace reverSilly::Lang::Opt {
namespace {
using namespace Ast;

bool fits_spine(const ExprPtr& e, size_t& remaining) {
    if (std::holds_alternative<ValueExpr>(e->node)) return true;
    if (!remaining) return false;
    --remaining;
    const auto* b = std::get_if<BuiltinExpr>(&e->node);
    const auto& children = b ? b->args : std::get<SequenceExpr>(e->node).items;
    for (const auto& child : children) if (!fits_spine(child, remaining)) return false;
    return true;
}

ExprPtr clone_spine(const ExprPtr& e) {
    if (std::holds_alternative<ValueExpr>(e->node)) return e;
    const auto* b = std::get_if<BuiltinExpr>(&e->node);
    auto children = b ? b->args : std::get<SequenceExpr>(e->node).items;
    for (auto& child : children) child = clone_spine(child);
    if (b) return make_expr<BuiltinExpr>(b->kind, std::move(children));
    return make_expr<SequenceExpr>(std::move(children));
}

const BuiltinExpr* builtin(const ExprPtr& e, BuiltinKind k) {
    const auto* b = std::get_if<BuiltinExpr>(&e->node);
    return b && b->kind == k && b->args.size() == static_cast<size_t>(Detail::expected_arity(k)) ? b : nullptr;
}

const SymbolVal* symbol(const ExprPtr& e) {
    const auto* v = std::get_if<ValueExpr>(&e->node);
    return v ? std::get_if<SymbolVal>(&v->value.data) : nullptr;
}

const SymbolVal* local_field(const ExprPtr& e) {
    const auto* f = builtin(e, BuiltinKind::Field);
    return f && builtin(f->args[0], BuiltinKind::This) ? symbol(f->args[1]) : nullptr;
}

const SymbolVal* local_call(const BuiltinExpr& call) {
    if (call.kind != BuiltinKind::Evaluate || call.args.size() != 1) return nullptr;
    const auto* p = builtin(call.args[0], BuiltinKind::Proto);
    const auto* d = p ? builtin(p->args[0], BuiltinKind::Deref) : nullptr;
    return d ? local_field(d->args[0]) : nullptr;
}

const ExprPtr& tail_expr(const ExprPtr& e) {
    const auto* seq = std::get_if<SequenceExpr>(&e->node);
    return seq && !seq->items.empty() ? tail_expr(seq->items.back()) : e;
}

bool has_local_backedge(const ExprPtr& body, std::string_view name) {
    const auto* branch = builtin(tail_expr(body), BuiltinKind::Branch);
    if (!branch) return false;
    for (size_t i = 1; i <= 2; ++i) {
        const auto* p = builtin(branch->args[i], BuiltinKind::Proto);
        const auto* v = p ? std::get_if<ValueExpr>(&p->args[0]->node) : nullptr;
        const auto* arm = v ? std::get_if<AstProtoVal>(&v->value.data) : nullptr;
        if (!arm || !arm->ast) continue;
        const auto* ev = builtin(tail_expr(arm->ast), BuiltinKind::Evaluate);
        const auto* sym = ev ? local_call(*ev) : nullptr;
        if (sym && sym->name == name) return true;
    }
    return false;
}

void collect_local_tail_calls(const ExprPtr& expr, const std::vector<std::string_view>& names, std::vector<size_t>& out) {
    const ExprPtr& tail = tail_expr(expr);
    if (const auto* ev = builtin(tail, BuiltinKind::Evaluate)) {
        if (const auto* sym = local_call(*ev)) {
            for (size_t i = 0; i < names.size(); ++i) {
                if (names[i] == sym->name) {
                    if (std::find(out.begin(), out.end(), i) == out.end()) out.push_back(i);
                    return;
                }
            }
        }
        return;
    }
    if (const auto* branch = builtin(tail, BuiltinKind::Branch)) {
        for (size_t i = 1; i <= 2; ++i) {
            const auto* p = builtin(branch->args[i], BuiltinKind::Proto);
            const auto* v = p ? std::get_if<ValueExpr>(&p->args[0]->node) : nullptr;
            const auto* arm = v ? std::get_if<AstProtoVal>(&v->value.data) : nullptr;
            if (arm && arm->ast) collect_local_tail_calls(arm->ast, names, out);
        }
    }
}

void mark_reachable(const std::vector<std::vector<size_t>>& adj, size_t start, std::vector<bool>& seen) {
    std::vector<size_t> wl{start};
    seen[start] = true;
    while (!wl.empty()) {
        const size_t u = wl.back();
        wl.pop_back();
        for (size_t v : adj[u]) {
            if (!seen[v]) {
                seen[v] = true;
                wl.push_back(v);
            }
        }
    }
}
}

namespace Detail {
bool Analyzer::is_backedge(const BuiltinExpr& call, const FrameEnv& frame) const {
    if (frame.frame_id != loop->frame_id) return false;
    const auto* name = local_call(call);
    if (!name || name->name != rt.symbols.name(loop->sym)) return false;
    const auto* fe = frame.dyn.field(loop->sym);
    if (!fe || fe->slot_state() != Runtime::SlotState::Live) return false;
    const auto& slot = frame.slot_for(*fe);
    auto addr = read_const<uint64_t>(slot.value, rt.shapes.proto_desc_shape);
    return slot.alloc_id == loop->alloc_id && addr && *addr == loop->desc;
}

std::optional<size_t> Analyzer::match_scc_backedge(const BuiltinExpr& call, const FrameEnv& frame) const {
    if (!loop || !loop->scc || frame.frame_id != loop->frame_id) return std::nullopt;
    const auto* name = local_call(call);
    if (!name) return std::nullopt;
    const auto& members = loop->scc->members;
    for (size_t i = 0; i < members.size(); ++i) {
        const auto& m = members[i];
        if (name->name != rt.symbols.name(m.sym)) continue;
        const auto* fe = frame.dyn.field(m.sym);
        if (!fe || fe->slot_state() != Runtime::SlotState::Live) return std::nullopt;
        const auto& slot = frame.slot_for(*fe);
        auto addr = read_const<uint64_t>(slot.value, rt.shapes.proto_desc_shape);
        if (slot.alloc_id == m.alloc_id && addr && *addr == m.desc) return i;
        return std::nullopt;
    }
    return std::nullopt;
}

bool Analyzer::scope_mentions_sym(const LoopBinding& scope, Runtime::SymbolId sym) const noexcept {
    if (!scope.scc) return sym == scope.sym;
    for (const auto& m : scope.scc->members) {
        if (m.sym == sym) return true;
    }
    return false;
}

bool Analyzer::eval_bound_loop(const ExprPtr& bind, const ExprPtr& call, const ExprPtr& drop,
                               FrameStack& fs, size_t depth, ExprPtr& residual_bind) {
    using K = BuiltinKind;
    const auto* b = builtin(bind, K::Bind);
    const auto* ev = builtin(call, K::Evaluate);
    const auto* end = builtin(drop, K::Drop);
    if (!b || !ev || !end) return false;
    const auto* name = symbol(b->args[0]);
    const auto* entry = local_call(*ev);
    const auto* exit = local_field(end->args[0]);
    if (!name || !entry || !exit || entry->name != name->name || exit->name != name->name) return false;
    const auto* alloc = builtin(b->args[1], K::AllocateVal);
    if (!alloc) return false;
    auto result = eval_local_call(rt.symbols.intern(name->name), alloc->args[0], fs, depth);
    if (!result) return false;
    if (result->residual) {
        auto init = make_expr<BuiltinExpr>(K::AllocateVal, std::vector<ExprPtr>{result->residual, alloc->args[1]});
        residual_bind = make_expr<BuiltinExpr>(K::Bind, std::vector<ExprPtr>{b->args[0], std::move(init)});
    }
    return true;
}

bool Analyzer::eval_mutual_scc(const SequenceExpr& seq, size_t eval_idx, FrameStack& fs, size_t depth,
                               std::optional<std::vector<ExprPtr>>& items,
                               std::vector<std::optional<size_t>>& orig_to_res, EvalRes& out_res) {
    using K = BuiltinKind;
    if (fs.cur().has_untracked_binds) return false;
    const auto* ev = builtin(seq.items[eval_idx], K::Evaluate);
    const auto* entry_sym = ev ? local_call(*ev) : nullptr;
    if (!entry_sym) return false;

    // Collect contiguous local immutable AstProtoVal binds immediately preceding `eval_idx`.
    struct Cand {
        std::string_view name;
        Runtime::SymbolId sym;
        uint32_t alloc_id;
        uint64_t desc;
        const AstProtoVal* target;
        size_t bind_idx;
        const BuiltinExpr* bind_expr;
        const BuiltinExpr* alloc_expr;
    };
    std::vector<Cand> cands;
    size_t scan = eval_idx;
    while (scan > 0) {
        const auto* b = builtin(seq.items[scan - 1], K::Bind);
        const auto* nm = b ? symbol(b->args[0]) : nullptr;
        const auto* al = b ? builtin(b->args[1], K::AllocateVal) : nullptr;
        const auto* v = al ? std::get_if<ValueExpr>(&al->args[0]->node) : nullptr;
        const auto* ap = v ? std::get_if<AstProtoVal>(&v->value.data) : nullptr;
        if (!nm || !ap || !ap->ast) break;
        const Runtime::SymbolId sid = rt.symbols.intern(nm->name);
        const auto* fe = fs.cur().dyn.field(sid);
        if (!fe || fe->mutability() || fe->slot_state() != Runtime::SlotState::Live) break;
        const auto& slot = fs.cur().slot_for(*fe);
        auto addr = read_const<uint64_t>(slot.value, rt.shapes.proto_desc_shape);
        const auto* desc = addr ? rt.proto_descs.get(*addr) : nullptr;
        const auto* d_ast = desc ? std::get_if<Runtime::AstProtoDesc>(&desc->payload) : nullptr;
        if (!d_ast || d_ast->ast != ap->ast) break;
        cands.push_back({nm->name, sid, slot.alloc_id, *addr, ap, scan - 1, b, al});
        --scan;
    }
    if (cands.size() < 2) return false;
    std::reverse(cands.begin(), cands.end());

    // Locate entry candidate and verify names are distinct and not already active.
    std::optional<size_t> entry_cand;
    std::vector<std::string_view> names;
    names.reserve(cands.size());
    for (size_t i = 0; i < cands.size(); ++i) {
        if (std::find(names.begin(), names.end(), cands[i].name) != names.end()) return false;
        if (find_outermost_active(cands[i].target->ast.get()).first) return false;
        names.push_back(cands[i].name);
        if (cands[i].name == entry_sym->name) entry_cand = i;
    }
    if (!entry_cand) return false;

    // Require matching Drops immediately after `eval_idx` for all candidates so descriptors stay local.
    std::vector<bool> dropped(cands.size(), false);
    for (size_t di = eval_idx + 1; di < seq.items.size() && di <= eval_idx + cands.size(); ++di) {
        const auto* dr = builtin(seq.items[di], K::Drop);
        const auto* fsym = dr ? local_field(dr->args[0]) : nullptr;
        if (!fsym) break;
        for (size_t i = 0; i < cands.size(); ++i) {
            if (cands[i].name == fsym->name) dropped[i] = true;
        }
    }

    // Build tail-call graph and extract the mutual-recursion SCC containing `entry_cand`.
    std::vector<std::vector<size_t>> adj(cands.size()), rev(cands.size());
    for (size_t i = 0; i < cands.size(); ++i) {
        collect_local_tail_calls(cands[i].target->ast, names, adj[i]);
        for (size_t t : adj[i]) rev[t].push_back(i);
    }
    std::vector<bool> fwd_ok(cands.size(), false), rev_ok(cands.size(), false);
    mark_reachable(adj, *entry_cand, fwd_ok);
    mark_reachable(rev, *entry_cand, rev_ok);

    SccState state;
    std::vector<const Cand*> scc_cands;
    std::optional<size_t> entry_pos;
    for (size_t i = 0; i < cands.size(); ++i) {
        if (!fwd_ok[i] || !rev_ok[i]) continue;
        if (!dropped[i]) return false;
        if (i == *entry_cand) entry_pos = state.members.size();
        state.members.push_back({cands[i].sym, cands[i].alloc_id, cands[i].desc, cands[i].target, cands[i].bind_idx});
        scc_cands.push_back(&cands[i]);
    }
    if (!entry_pos || state.members.size() < 2) return false;

    const size_t m_count = state.members.size();
    std::vector<size_t> target_idxs(m_count);
    for (size_t i = 0; i < m_count; ++i) {
        const size_t orig = scc_cands[i]->bind_idx;
        if (!items) {
            if (orig >= eval_idx) return false;
            target_idxs[i] = orig;
        } else {
            if (orig >= orig_to_res.size() || !orig_to_res[orig]) return false;
            const size_t res_idx = *orig_to_res[orig];
            if (res_idx >= items->size() || !builtin((*items)[res_idx], K::Bind)) return false;
            target_idxs[i] = res_idx;
        }
    }

    state.entries.resize(m_count);
    state.ret_in.assign(m_count, AbstractValue::bottom());
    state.back_entries.resize(m_count);
    state.entries[*entry_pos] = fs;

    LoopBinding scope{0, fs.cur().frame_id, 0, 0, nullptr, loop, true, false, 0, &state};
    loop = &scope;
    auto restore_loop = [&]() { loop = scope.parent; };

    // 1. Bounded fixpoint over per-member entry FrameStacks and return values.
    const int max_scc_iters = static_cast<int>(std::min<size_t>(16, 4 + m_count));
    bool converged = false;
    for (int iter = 0; iter < max_scc_iters; ++iter) {
        ++stats.fixpoint_iterations;
        for (auto& b : state.back_entries) b.reset();
        std::vector<AbstractValue> next_ret = state.ret_in;
        std::vector<std::optional<FrameStack>> next_entries = state.entries;

        for (size_t i = 0; i < m_count; ++i) {
            if (!state.entries[i]) continue;
            FrameStack probe = *state.entries[i];
            EvalRes r = eval_expr(state.members[i].target->ast.get(), probe, depth);
            if (!scope.safe || !same_complete_frame_shape(probe.cur(), state.entries[i]->cur())) {
                restore_loop();
                return false;
            }
            next_ret[i] = join_values(rt.shapes, opts, next_ret[i], r.val, 0, &escape);
            if (iter >= 1 && !abstract_values_equal(rt.shapes, state.ret_in[i], next_ret[i])) {
                escape.mark_value_escaped(next_ret[i]);
                next_ret[i] = weaken_to_shape(next_ret[i].shape_layout(rt.shapes));
            }
        }
        for (size_t j = 0; j < m_count; ++j) {
            if (!state.back_entries[j]) continue;
            if (!next_entries[j]) next_entries[j] = *state.back_entries[j];
            else join_loop_stacks(rt.shapes, opts, *next_entries[j], *state.back_entries[j], iter >= 1, &escape);
        }

        bool same = true;
        for (size_t i = 0; i < m_count; ++i) {
            if (state.entries[i].has_value() != next_entries[i].has_value() ||
                (state.entries[i] && !frame_stacks_equal(rt.shapes, *state.entries[i], *next_entries[i])) ||
                !abstract_values_equal(rt.shapes, state.ret_in[i], next_ret[i])) {
                same = false;
                break;
            }
        }
        state.entries = std::move(next_entries);
        state.ret_in = std::move(next_ret);
        if (same) {
            converged = true;
            break;
        }
    }
    if (!converged || !scope.safe) {
        restore_loop();
        return false;
    }
    for (const auto& ent : state.entries) {
        if (!ent) {
            restore_loop();
            return false;
        }
    }

    // 2. Emit phase: specialize every SCC member and verify Entry(spec) covers all backedges.
    //    Snapshot clone counters here so arm clones inside emit also roll back atomically.
    const size_t saved_cloned = stats.cloned_nodes;
    const auto saved_copies = copies;
    auto rollback_clones = [&]() {
        stats.cloned_nodes = saved_cloned;
        copies = saved_copies;
        return false;
    };
    for (auto& b : state.back_entries) b.reset();
    scope.emitting = true;
    std::vector<ExprPtr> raw_bodies(m_count);
    bool any_normal = false;
    bool any_broke = false;
    AbstractValue merged_break = AbstractValue::bottom();
    for (size_t i = 0; i < m_count; ++i) {
        FrameStack probe = *state.entries[i];
        EvalRes cand = eval_expr(state.members[i].target->ast.get(), probe, depth, &state.members[i].target->ast);
        if (!scope.safe || !cand.residual || !same_complete_frame_shape(probe.cur(), state.entries[i]->cur())) {
            restore_loop();
            return rollback_clones();
        }
        const auto flow = probe.cur().flow;
        if (flow == FlowState::Normal) any_normal = true;
        else if (flow == FlowState::Broke) {
            any_broke = true;
            merged_break = join_values(rt.shapes, opts, merged_break, probe.cur().break_acc, 0, &escape);
        }
        AbstractValue joined_ret = join_values(rt.shapes, opts, state.ret_in[i], cand.val, 0, &escape);
        if (!abstract_values_equal(rt.shapes, state.ret_in[i], joined_ret)) {
            restore_loop();
            return rollback_clones();
        }
        raw_bodies[i] = std::move(cand.residual);
    }
    restore_loop();

    for (size_t j = 0; j < m_count; ++j) {
        if (!state.back_entries[j]) continue;
        FrameStack covered = *state.entries[j];
        join_loop_stacks(rt.shapes, opts, covered, *state.back_entries[j], false, &escape);
        if (!frame_stacks_equal(rt.shapes, *state.entries[j], covered)) return rollback_clones();
    }

    // 3. Atomic clone under PE budgets.
    std::vector<ExprPtr> versions(m_count);
    for (size_t i = 0; i < m_count; ++i) {
        versions[i] = clone_version(*state.members[i].target, raw_bodies[i], 3);
        if (!versions[i]) return rollback_clones();
    }

    if (!items) {
        items.emplace(seq.items.begin(), seq.items.begin() + static_cast<std::ptrdiff_t>(eval_idx));
        orig_to_res.reserve(seq.items.size());
        for (size_t k = 0; k < eval_idx; ++k) orig_to_res.push_back(k);
    }
    for (size_t i = 0; i < m_count; ++i) {
        const auto& c = *scc_cands[i];
        auto desc = make_expr<ValueExpr>(AstValue(AstProtoVal{std::move(versions[i]), c.target->origin_id}));
        auto init = make_expr<BuiltinExpr>(K::AllocateVal, std::vector<ExprPtr>{std::move(desc), c.alloc_expr->args[1]});
        (*items)[target_idxs[i]] = make_expr<BuiltinExpr>(K::Bind, std::vector<ExprPtr>{c.bind_expr->args[0], std::move(init)});
    }
    stats.recursive_versions += m_count;

    fs = *state.entries[*entry_pos];
    fs.mark_external_effect();
    fs.weaken_all_mut(rt.shapes, &escape);
    if (!any_normal && any_broke) {
        fs.cur_mut().flow = FlowState::Broke;
        fs.cur_mut().break_acc = join_values(rt.shapes, opts, fs.cur().break_acc, merged_break, 0, &escape);
    } else if (any_broke) {
        fs.cur_mut().break_acc = join_values(rt.shapes, opts, fs.cur().break_acc, merged_break, 0, &escape);
    }
    out_res = EvalRes{state.ret_in[*entry_pos], false, seq.items[eval_idx]};
    return true;
}

bool Analyzer::eval_seed_loop(const ExprPtr& body, std::span<EvalRes> args, FrameStack& fs, size_t depth) {
    const auto* brk = builtin(body, BuiltinKind::Break);
    const auto* call = brk ? builtin(brk->args[0], BuiltinKind::Evaluate) : nullptr;
    const auto* name = call ? local_call(*call) : nullptr;
    if (!name || fs.cur().has_untracked_binds) return false;
    const auto sym = rt.symbols.intern(name->name);
    for (size_t i = 2; i < args.size(); i += 3) {
        if (read_const<Runtime::SymbolId>(args[i].val, rt.shapes.symbol_shape) != sym) continue;
        auto result = eval_local_call(sym, args[i + 1].residual, fs, depth);
        if (!result) return false;
        if (result->residual) args[i + 1].residual = std::move(result->residual);
        if (fs.cur().flow == FlowState::Normal)
            apply_builtin(body.get(), *brk, std::span<EvalRes>(&*result, 1), result->pure, fs, depth);
        return true;
    }
    return false;
}

std::optional<EvalRes> Analyzer::eval_local_call(Runtime::SymbolId sym, const ExprPtr& code, FrameStack& fs, size_t depth) {
    const auto* v = std::get_if<ValueExpr>(&code->node);
    const auto* ap = v ? std::get_if<AstProtoVal>(&v->value.data) : nullptr;
    if (!ap || !ap->ast || find_outermost_active(ap->ast.get()).first ||
        !has_local_backedge(ap->ast, rt.symbols.name(sym))) return std::nullopt;
    const auto* fe = fs.cur().dyn.field(sym);
    if (!fe || fe->mutability() || fe->slot_state() != Runtime::SlotState::Live) return std::nullopt;
    const auto& slot = fs.cur().slot_for(*fe);
    auto addr = read_const<uint64_t>(slot.value, rt.shapes.proto_desc_shape);
    const auto* desc = addr ? rt.proto_descs.get(*addr) : nullptr;
    const auto* ast = desc ? std::get_if<Runtime::AstProtoDesc>(&desc->payload) : nullptr;
    if (!ast || ast->ast != ap->ast) return std::nullopt;

    LoopBinding scope{sym, fs.cur().frame_id, slot.alloc_id, *addr, ap, loop};
    loop = &scope;
    auto result = eval_ast_proto_body(ap->ast.get(), fs, depth, ap, &scope);
    loop = scope.parent;
    if (scope.safe && result.residual && fs.cur().flow == FlowState::Normal && fs.cur().break_acc.is_bottom()) {
        result.residual = make_expr<ValueExpr>(AstValue(AstProtoVal{std::move(result.residual), ap->origin_id}));
        ++stats.recursive_versions;
    } else result.residual.reset();
    return result;
}

EvalRes Analyzer::eval_arm(const Expr* site, EvalRes& arg, FrameStack& fs, size_t depth) {
    const auto* ap = loop && loop->emitting ? direct_target(arg) : nullptr;
    if (!ap) return eval_proto(site, arg.val, fs, depth, /*branch_arm=*/true);
    auto arm = eval_ast_proto_body(ap->ast.get(), fs, depth, ap, nullptr, true);
    if (arm.residual && arm.residual != ap->ast) {
        if (auto body = clone_version(*ap, arm.residual, 2)) {
            auto code = make_expr<ValueExpr>(AstValue(AstProtoVal{std::move(body), ap->origin_id}));
            arg.residual = make_expr<BuiltinExpr>(BuiltinKind::Proto, std::vector<ExprPtr>{std::move(code)});
        }
    }
    return arm;
}

ExprPtr Analyzer::reify_constant(const AbstractValue& value) const {
    const auto* v = std::get_if<Runtime::Value>(&value.data);
    if (!v) return {};
    try {
        return make_expr<ValueExpr>(Runtime::reify_ast_value(rt, *v));
    } catch (const std::runtime_error&) {
        return {};
    }
}

void Analyzer::normalize_target(EvalRes& target) {
    if (!target.pure || !target.residual) return;
    const auto* b = std::get_if<BuiltinExpr>(&target.residual->node);
    if (b && b->kind == BuiltinKind::Proto && b->args.size() == 1 &&
        std::holds_alternative<ValueExpr>(b->args[0]->node)) return;
    const auto* sp = std::get_if<SymbolicProto>(&target.val.data);
    if (!sp || !sp->desc) return;
    const auto& desc = sp->desc->payload;
    if (const auto* ap = std::get_if<Runtime::AstProtoDesc>(&desc)) {
        if (!ap->ast || find_outermost_active(ap->ast.get()).first) return;
    } else if (!std::holds_alternative<Runtime::IntrinsicDesc>(desc) &&
               !std::holds_alternative<Runtime::FfiBindPtrDesc>(desc)) return;
    auto addr = reinterpret_cast<uint64_t>(sp->desc);
    auto val = reify_constant(AbstractValue::constant({rt.shapes.proto_desc_shape, reinterpret_cast<uint8_t*>(&addr)}));
    if (!val) return;
    target.residual = make_expr<BuiltinExpr>(BuiltinKind::Proto, std::vector<ExprPtr>{std::move(val)});
    ++stats.folded_proto_targets;
}

ExprPtr Analyzer::fold_block(std::span<const EvalRes> args, const AbstractValue& value, const FrameStack& fs) {
    for (size_t i = 2; i < args.size(); i += 3) {
        if (!read_const<Runtime::SymbolId>(args[i].val, rt.shapes.symbol_shape) ||
            !read_const<uint8_t>(args[i + 2].val, rt.shapes.raw1_shape)) return {};
    }
    const FrameEnv& parent = fs.cur();
    auto out = reify_constant(value);
    if (const auto* slot = std::get_if<SymbolicSlot>(&value.data);
        slot && slot->field_path.empty()) {
        const FrameEnv* target = (slot->frame_id == parent.frame_id) ? &parent : fs.find(slot->frame_id);
        if (!target) return {};
        const auto* fe = target->dyn.find_direct_slot(slot->offset);
        if (!fe || !fe->is_bound() || fe->slot_state() != Runtime::SlotState::Live ||
            fe->mutability() != slot->mutability || target->slot_for(*fe).alloc_id != slot->alloc_id) return {};

        ExprPtr base = make_expr<BuiltinExpr>(BuiltinKind::This, std::vector<ExprPtr>{});
        if (slot->frame_id != parent.frame_id) {
            // Derive a verified __parent / __fn_env hop chain inside `fs` (RFC-015 Slice B).
            struct Hop { uint32_t prev_fid; Runtime::SymbolId sym; };
            std::unordered_map<uint32_t, Hop> prev;
            std::vector<uint32_t> queue;
            const Runtime::SymbolId link_syms[2] = {
                rt.symbols.intern("__parent"),
                rt.symbols.intern("__fn_env"),
            };
            queue.push_back(parent.frame_id);
            prev.emplace(parent.frame_id, Hop{0, 0});
            bool found = false;
            for (size_t qi = 0; qi < queue.size() && !found; ++qi) {
                const uint32_t fid = queue[qi];
                const FrameEnv* cur = fs.find(fid);
                if (!cur) continue;
                for (Runtime::SymbolId lsym : link_syms) {
                    const Runtime::FieldEntry* lfe = cur->dyn.field(lsym);
                    if (!lfe || !lfe->is_bound() || lfe->slot_state() != Runtime::SlotState::Live) continue;
                    const auto* next_sf = std::get_if<SymbolicFrame>(&cur->slot_for(*lfe).value.data);
                    if (!next_sf || !fs.find(next_sf->frame_id)) continue;
                    if (prev.emplace(next_sf->frame_id, Hop{fid, lsym}).second) {
                        if (next_sf->frame_id == slot->frame_id) {
                            found = true;
                            break;
                        }
                        queue.push_back(next_sf->frame_id);
                    }
                }
            }
            if (!found) return {};
            std::vector<Runtime::SymbolId> hops;
            for (uint32_t fid = slot->frame_id; fid != parent.frame_id; ) {
                const Hop h = prev[fid];
                hops.push_back(h.sym);
                fid = h.prev_fid;
            }
            std::reverse(hops.begin(), hops.end());
            const size_t chain_nodes = 1 + hops.size() * 3 + 2;
            if (pe && (stats.cloned_nodes >= pe->max_residual_nodes ||
                       chain_nodes > pe->max_residual_nodes - stats.cloned_nodes)) {
                return {};
            }
            for (Runtime::SymbolId lsym : hops) {
                base = make_expr<BuiltinExpr>(BuiltinKind::Field, std::vector<ExprPtr>{
                    std::move(base), make_symbol_expr(std::string(rt.symbols.name(lsym)))});
                base = make_expr<BuiltinExpr>(BuiltinKind::Deref, std::vector<ExprPtr>{std::move(base)});
            }
        }
        out = make_expr<BuiltinExpr>(BuiltinKind::Field, std::vector<ExprPtr>{
            std::move(base), make_symbol_expr(std::string(rt.symbols.name(fe->sym)))});
    }
    if (!out) return {};
    std::vector<ExprPtr> effects;
    for (const auto& arg : args) {
        if (!arg.pure) {
            if (!arg.residual) return {};
            effects.push_back(arg.residual);
        }
    }
    auto alloc = make_expr<BuiltinExpr>(BuiltinKind::AllocateVal,
        std::vector<ExprPtr>{std::move(out), reify_constant(args[1].val)});
    ++stats.folded_constants;
    if (effects.empty()) return alloc;
    effects.push_back(std::move(alloc));
    return make_expr<SequenceExpr>(std::move(effects));
}

const AstProtoVal* Analyzer::direct_target(const EvalRes& target) const {
    if (!target.residual || !target.pure) return nullptr;
    const auto* p = std::get_if<BuiltinExpr>(&target.residual->node);
    if (!p || p->kind != BuiltinKind::Proto || p->args.size() != 1) return nullptr;
    const auto* v = std::get_if<ValueExpr>(&p->args[0]->node);
    const auto* ap = v ? std::get_if<AstProtoVal>(&v->value.data) : nullptr;
    return ap && ap->ast && ap->ast.get() == resolve_ast_proto_expr(target.val) ? ap : nullptr;
}

ExprPtr Analyzer::clone_version(const AstProtoVal& target, const ExprPtr& candidate, size_t overhead) {
    size_t remaining = pe->max_residual_nodes - stats.cloned_nodes;
    auto& count = copies[target.ast.get()];
    if (count >= pe->max_specializations_per_proto || !fits_spine(candidate, remaining) || remaining < overhead) {
        ++stats.budget_rejections;
        return {};
    }
    ++count;
    stats.cloned_nodes = pe->max_residual_nodes - remaining + overhead;
    return clone_spine(candidate);
}

ExprPtr Analyzer::specialize(const AstProtoVal& target, const ExprPtr& candidate, std::span<const EvalRes> block_args, bool contains_loop) {
    const bool block = !block_args.empty();
    if (!candidate || (block && candidate == target.ast)) return {};
    size_t limit = candidate == target.ast ? 12 : 4096;
    if (!contains_loop && !fits_spine(candidate, limit)) return {};
    auto body = clone_version(target, candidate, block ? 3 : 0);
    if (!body) return {};
    if (!block) {
        ++stats.inlined_calls;
        return body;
    }
    ++stats.specialized_blocks;
    auto desc = make_expr<ValueExpr>(AstValue(AstProtoVal{std::move(body), target.origin_id}));
    std::vector<ExprPtr> args{make_expr<BuiltinExpr>(BuiltinKind::Proto, std::vector<ExprPtr>{std::move(desc)})};
    for (const auto& arg : block_args.subspan(1)) args.push_back(arg.residual);
    return make_expr<BuiltinExpr>(BuiltinKind::Block, std::move(args));
}
} // namespace Detail

namespace {
// Copy-on-write unsharing of DAG-shared non-ValueExpr nodes within the same frame.
// Direct `#proto(AstProtoVal)` arms of `#evaluate`/`#branch` share the enclosing frame's
// `seen` set because they execute in the same `frame_id`; other `AstProtoVal`s start a
// fresh frame-local `seen` set and are memoized so shared helper prototypes are not duplicated.
ExprPtr unshare_node(
    const ExprPtr& e,
    std::unordered_set<const Expr*>& seen,
    std::unordered_map<const Expr*, ExprPtr>& proto_memo,
    size_t& remaining);

ExprPtr unshare_proto_arg(
    const ExprPtr& arg,
    std::unordered_set<const Expr*>& seen,
    std::unordered_map<const Expr*, ExprPtr>& proto_memo,
    size_t& remaining) {
    const auto* p = builtin(arg, BuiltinKind::Proto);
    if (!p) return unshare_node(arg, seen, proto_memo, remaining);
    const auto* v = std::get_if<ValueExpr>(&p->args[0]->node);
    const auto* ap = v ? std::get_if<AstProtoVal>(&v->value.data) : nullptr;
    if (!ap || !ap->ast) return unshare_node(arg, seen, proto_memo, remaining);
    ExprPtr next_body = unshare_node(ap->ast, seen, proto_memo, remaining);
    const bool dup_proto = !seen.insert(arg.get()).second;
    if ((!dup_proto && next_body == ap->ast) || remaining == 0) return arg;
    --remaining;
    ExprPtr next_val = (next_body == ap->ast)
        ? p->args[0]
        : make_expr<ValueExpr>(AstValue(AstProtoVal{std::move(next_body), ap->origin_id}));
    return make_expr<BuiltinExpr>(BuiltinKind::Proto, std::vector<ExprPtr>{std::move(next_val)});
}

ExprPtr unshare_node(
    const ExprPtr& e,
    std::unordered_set<const Expr*>& seen,
    std::unordered_map<const Expr*, ExprPtr>& proto_memo,
    size_t& remaining) {
    if (!e || remaining == 0) return e;
    if (const auto* v = std::get_if<ValueExpr>(&e->node)) {
        const auto* ap = std::get_if<AstProtoVal>(&v->value.data);
        if (!ap || !ap->ast) return e;
        if (auto it = proto_memo.find(ap->ast.get()); it != proto_memo.end()) return it->second;
        std::unordered_set<const Expr*> child_seen;
        ExprPtr next_body = unshare_node(ap->ast, child_seen, proto_memo, remaining);
        ExprPtr out = (next_body == ap->ast)
            ? e
            : make_expr<ValueExpr>(AstValue(AstProtoVal{std::move(next_body), ap->origin_id}));
        proto_memo.emplace(ap->ast.get(), out);
        return out;
    }
    const bool dup = !seen.insert(e.get()).second;
    if (const auto* b = std::get_if<BuiltinExpr>(&e->node)) {
        bool changed = dup;
        std::vector<ExprPtr> args;
        args.reserve(b->args.size());
        for (size_t i = 0; i < b->args.size(); ++i) {
            ExprPtr next = (b->kind == BuiltinKind::Evaluate && i == 0) ||
                           (b->kind == BuiltinKind::Branch && (i == 1 || i == 2))
                ? unshare_proto_arg(b->args[i], seen, proto_memo, remaining)
                : unshare_node(b->args[i], seen, proto_memo, remaining);
            if (next != b->args[i]) changed = true;
            args.push_back(std::move(next));
        }
        if (!changed || remaining == 0) return e;
        --remaining;
        return make_expr<BuiltinExpr>(b->kind, std::move(args));
    }
    const auto& seq = std::get<SequenceExpr>(e->node);
    bool changed = dup;
    std::vector<ExprPtr> items;
    items.reserve(seq.items.size());
    for (const auto& item : seq.items) {
        ExprPtr next = unshare_node(item, seen, proto_memo, remaining);
        if (next != item) changed = true;
        items.push_back(std::move(next));
    }
    if (!changed || remaining == 0) return e;
    --remaining;
    return make_expr<SequenceExpr>(std::move(items));
}
} // namespace

RewriteResult partial_eval(const Ast::ExprPtr& root, const ConstPropOptions& opts, const PeOptions& pe) {
    RewriteResult result;
    result.root = root;
    if (!opts.enabled || !root) return result;
    constexpr size_t kMiniStack = 1024ULL * 1024ULL;
    Runtime::RuntimeContext rt(kMiniStack, kMiniStack);
    Utility::VirtualStack pool(opts.const_pool_reserve_bytes);
    std::vector<Diagnostic> diagnostics;
    const bool profile = Runtime::Profiler::enabled();
    const double start = profile ? Runtime::Profiler::elapsed_sec() : 0;
    Detail::Analyzer analyzer(rt, pool, opts, result.stats, diagnostics);
    analyzer.pe = &pe;
    try {
        result.root = analyzer.run(root);
        if (result.stats.cloned_nodes < pe.max_residual_nodes) {
            size_t remaining = pe.max_residual_nodes - result.stats.cloned_nodes;
            std::unordered_set<const Ast::Expr*> seen;
            std::unordered_map<const Ast::Expr*, Ast::ExprPtr> proto_memo;
            result.root = unshare_node(result.root, seen, proto_memo, remaining);
        }
        result.changed = result.root != root;
    } catch (const Detail::Analyzer::EvalBudgetExhausted&) {
        result.stats.visited_exprs = pe.max_eval_steps;
        result.stats.eval_budget_exhausted = true;
    }
    if (profile) {
        const auto& s = result.stats;
        std::fprintf(stderr, "[profile] opt.pe: %.3f ms visits=%zu constants=%zu branches=%zu targets=%zu "
                             "inlined=%zu blocks=%zu recursive=%zu cloned=%zu rejected=%zu exhausted=%d\n",
                     (Runtime::Profiler::elapsed_sec() - start) * 1000, s.visited_exprs, s.folded_constants,
                     s.folded_branches, s.folded_proto_targets, s.inlined_calls, s.specialized_blocks,
                     s.recursive_versions, s.cloned_nodes, s.budget_rejections, static_cast<int>(s.eval_budget_exhausted));
    }
    return result;
}
} // namespace reverSilly::Lang::Opt
