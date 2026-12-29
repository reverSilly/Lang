#include "AstConstPropAnalyzer.h"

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
    return result;
}
} // namespace reverSilly::Lang::Opt
