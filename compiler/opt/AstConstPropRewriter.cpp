#include "AstConstPropInternal.h"

#include "../runtime/AstValueBridge.h"

#include <stdexcept>
#include <unordered_set>

namespace reverSilly::Lang::Opt::Detail {

namespace {

using namespace Runtime;

class Rewriter {
public:
    const RuntimeContext& rt;
    const std::unordered_map<const Ast::Expr*, ExprRecord>& records;
    ConstPropStats& stats;
    bool changed = false;
    std::unordered_map<const Ast::Expr*, Ast::ExprPtr> memo;
    std::unordered_set<const Ast::Expr*> ancestor_protos;

    Rewriter(const RuntimeContext& r, const std::unordered_map<const Ast::Expr*, ExprRecord>& recs, ConstPropStats& st)
        : rt(r), records(recs), stats(st) {}

    const ExprRecord* rec_of(const Ast::Expr* e) const noexcept {
        auto it = records.find(e);
        return (it != records.end() && it->second.visited) ? &it->second : nullptr;
    }

    bool is_pure(const Ast::Expr* e) const noexcept {
        const auto* r = rec_of(e);
        return r && r->pure;
    }

    Ast::AstValue rewrite_val(const Ast::AstValue& av, bool& vc) {
        if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av.data)) {
            if (ap->ast && !ancestor_protos.contains(ap->ast.get())) {
                ancestor_protos.insert(ap->ast.get());
                Ast::ExprPtr nb = rewrite(ap->ast);
                ancestor_protos.erase(ap->ast.get());
                if (nb.get() != ap->ast.get()) { vc = true; return Ast::AstValue(Ast::AstProtoVal{std::move(nb)}); }
            }
        } else if (const auto* sv = std::get_if<Ast::StructVal>(&av.data)) {
            Ast::StructVal out = *sv;
            bool any = false;
            for (auto& f : out.fields) {
                bool fc = false;
                Ast::AstValue nv = rewrite_val(f.value, fc);
                if (fc) { f.value = std::move(nv); any = true; }
            }
            if (any) { vc = true; return Ast::AstValue(std::move(out)); }
        }
        return av;
    }

    Ast::ExprPtr rewrite_proto_target(const Ast::ExprPtr& target) {
        if (target && !std::holds_alternative<Ast::ValueExpr>(target->node) && is_pure(target.get())) {
            const auto* r = rec_of(target.get());
            if (auto pid = r ? read_const<uint64_t>(r->summary, rt.shapes.prototype_shape) : std::nullopt) {
                if (const auto* obj = rt.prototypes.get(*pid)) {
                    if (const auto* ap = std::get_if<AstProto>(&obj->payload);
                        ap && ap->ast && !ancestor_protos.contains(ap->ast.get())) {
                        ancestor_protos.insert(ap->ast.get());
                        Ast::ExprPtr rw = rewrite(ap->ast);
                        ancestor_protos.erase(ap->ast.get());
                        changed = true;
                        ++stats.folded_proto_targets;
                        return Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{std::move(rw)}));
                    }
                }
            }
        }
        return rewrite(target);
    }

    Ast::ExprPtr rewrite(const Ast::ExprPtr& expr) {
        if (!expr) return expr;
        if (auto it = memo.find(expr.get()); it != memo.end()) return it->second;
        const ExprRecord* rec = rec_of(expr.get());

        // Rule 2: Pure constant folding via Runtime::reify_ast_value.
        if (rec && !std::holds_alternative<Ast::ValueExpr>(expr->node) && rec->pure && rec->summary.is_const()) {
            try {
                bool vc = false;
                Ast::AstValue av = rewrite_val(reify_ast_value(rt, std::get<Value>(rec->summary.data)), vc);
                Ast::ExprPtr folded = Ast::make_expr<Ast::ValueExpr>(std::move(av));
                changed = true;
                ++stats.folded_constants;
                return memo.emplace(expr.get(), std::move(folded)).first->second;
            } catch (const std::runtime_error&) {}
        }

        Ast::ExprPtr res = expr;
        if (const auto* ve = std::get_if<Ast::ValueExpr>(&expr->node)) {
            bool vc = false;
            Ast::AstValue nv = rewrite_val(ve->value, vc);
            if (vc) { changed = true; res = Ast::make_expr<Ast::ValueExpr>(std::move(nv)); }
        } else if (const auto* seq = std::get_if<Ast::SequenceExpr>(&expr->node)) {
            bool any = false;
            std::vector<Ast::ExprPtr> items;
            items.reserve(seq->items.size());
            for (const auto& i : seq->items) {
                Ast::ExprPtr ni = rewrite(i);
                any = any || (ni.get() != i.get());
                items.push_back(std::move(ni));
            }
            if (any) { changed = true; res = Ast::make_expr<Ast::SequenceExpr>(std::move(items)); }
        } else if (const auto* b = std::get_if<Ast::BuiltinExpr>(&expr->node)) {
            // Rule 1: Constant #branch pruning (evaluation & validation separated).
            if (b->kind == Ast::BuiltinKind::Branch && b->args.size() == 3 && rec && rec->cond_raw1 &&
                (rec->branch_dec == BranchDec::FoldToThen || rec->branch_dec == BranchDec::FoldToElse)) {
                const bool take_then = rec->branch_dec == BranchDec::FoldToThen;
                const bool dead_ok = take_then ? rec->else_proto : rec->then_proto;
                const auto &cond_e = b->args[0], &live_e = b->args[take_then ? 1 : 2], &dead_e = b->args[take_then ? 2 : 1];
                if (dead_ok && (is_pure(live_e.get()) || is_pure(dead_e.get()))) {
                    Ast::ExprPtr eval_n = Ast::make_expr<Ast::BuiltinExpr>(
                        Ast::BuiltinKind::Evaluate, std::vector<Ast::ExprPtr>{rewrite_proto_target(live_e)});
                    changed = true;
                    ++stats.folded_branches;
                    if (is_pure(cond_e.get()) && is_pure(dead_e.get())) {
                        res = std::move(eval_n);
                    } else {
                        std::vector<Ast::ExprPtr> seq;
                        if (!is_pure(cond_e.get())) seq.push_back(rewrite(cond_e));
                        if (!is_pure(dead_e.get())) seq.push_back(rewrite(dead_e));
                        seq.push_back(std::move(eval_n));
                        res = Ast::make_expr<Ast::SequenceExpr>(std::move(seq));
                    }
                    return memo.emplace(expr.get(), std::move(res)).first->second;
                }
            }
            bool any = false;
            std::vector<Ast::ExprPtr> nargs;
            nargs.reserve(b->args.size());
            for (size_t i = 0; i < b->args.size(); ++i) {
                Ast::ExprPtr na = (i == 0 && (b->kind == Ast::BuiltinKind::Evaluate || b->kind == Ast::BuiltinKind::Block))
                                      ? rewrite_proto_target(b->args[i]) : rewrite(b->args[i]);
                any = any || (na.get() != b->args[i].get());
                nargs.push_back(std::move(na));
            }
            if (any) { changed = true; res = Ast::make_expr<Ast::BuiltinExpr>(b->kind, std::move(nargs)); }
        }
        return memo.emplace(expr.get(), std::move(res)).first->second;
    }
};

} // namespace

RewriteOutcome rewrite_ast(const RuntimeContext& rt,
                           const std::unordered_map<const Ast::Expr*, ExprRecord>& records,
                           ConstPropStats& stats,
                           const Ast::ExprPtr& root) {
    Rewriter rw(rt, records, stats);
    Ast::ExprPtr out = rw.rewrite(root);
    return RewriteOutcome{std::move(out), rw.changed, std::move(rw.memo)};
}

} // namespace reverSilly::Lang::Opt::Detail
