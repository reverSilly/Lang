#include "AstConstPropAnalyzer.h"
#include "../runtime/AstValueBridge.h"
#include "../runtime/Profiler.h"

#include <cstdio>
#include <stdexcept>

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
}

namespace Detail {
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

ExprPtr Analyzer::specialize(const AstProtoVal& target, const ExprPtr& candidate, std::span<const EvalRes> block_args) {
    const bool block = !block_args.empty();
    if (!candidate || (block && candidate == target.ast)) return {};
    const size_t limit = candidate == target.ast ? 12 : 64;
    size_t remaining = limit;
    if (!fits_spine(candidate, remaining)) return {};
    const size_t cost = limit - remaining + (block ? 3 : 0);
    auto& count = copies[target.ast.get()];
    if (count >= pe->max_specializations_per_proto || cost > pe->max_residual_nodes - stats.cloned_nodes) {
        ++stats.budget_rejections;
        return {};
    }
    ++count;
    stats.cloned_nodes += cost;
    auto body = clone_spine(candidate);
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
                             "inlined=%zu blocks=%zu cloned=%zu rejected=%zu exhausted=%d\n",
                     (Runtime::Profiler::elapsed_sec() - start) * 1000, s.visited_exprs, s.folded_constants,
                     s.folded_branches, s.folded_proto_targets, s.inlined_calls, s.specialized_blocks,
                     s.cloned_nodes, s.budget_rejections, static_cast<int>(s.eval_budget_exhausted));
    }
    return result;
}
} // namespace reverSilly::Lang::Opt
