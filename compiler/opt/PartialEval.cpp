#include "AstConstPropAnalyzer.h"
#include "../runtime/AstValueBridge.h"
#include "../runtime/Profiler.h"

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
    if (!ap) return eval_proto(site, arg.val, fs, depth);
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

ExprPtr Analyzer::fold_block(std::span<const EvalRes> args, const AbstractValue& value, const FrameEnv& parent) {
    for (size_t i = 2; i < args.size(); i += 3) {
        if (!read_const<Runtime::SymbolId>(args[i].val, rt.shapes.symbol_shape) ||
            !read_const<uint8_t>(args[i + 2].val, rt.shapes.raw1_shape)) return {};
    }
    auto out = reify_constant(value);
    if (const auto* slot = std::get_if<SymbolicSlot>(&value.data);
        slot && slot->field_path.empty() && slot->frame_id == parent.frame_id) {
        const auto* fe = parent.dyn.find_direct_slot(slot->offset);
        if (!fe || !fe->is_bound() || fe->slot_state() != Runtime::SlotState::Live ||
            fe->mutability() != slot->mutability || parent.slot_for(*fe).alloc_id != slot->alloc_id) return {};
        auto self = make_expr<BuiltinExpr>(BuiltinKind::This, std::vector<ExprPtr>{});
        out = make_expr<BuiltinExpr>(BuiltinKind::Field, std::vector<ExprPtr>{
            std::move(self), make_symbol_expr(std::string(rt.symbols.name(fe->sym)))});
    }
    if (!out) return {};
    std::vector<ExprPtr> effects;
    for (const auto& arg : args) if (!arg.pure) effects.push_back(arg.residual);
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
    size_t limit = candidate == target.ast ? 12 : 64;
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
}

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
        result.changed = result.root != root;
    } catch (const Detail::Analyzer::EvalBudgetExhausted&) {
        result.stats = {};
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
