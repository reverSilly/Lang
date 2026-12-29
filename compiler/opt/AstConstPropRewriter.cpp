#include "AstConstPropInternal.h"
#include <unordered_set>

#include "../runtime/AstValueBridge.h"

#include <optional>
#include <stdexcept>
#include <unordered_set>

namespace reverSilly::Lang::Opt::Detail {

namespace {

using namespace Runtime;

class Rewriter {
public:
    const RuntimeContext& rt;
    const std::unordered_map<const Ast::Expr*, ExprRecord>& records;
    const EscapeSink& escape;
    ConstPropStats& stats;
    bool changed = false;
    std::unordered_map<const Ast::Expr*, Ast::ExprPtr> memo;
    std::unordered_map<const Ast::Expr*, Ast::ExprPtr> effect_memo;
    std::unordered_set<const Ast::Expr*> ancestor_protos;

    Rewriter(const RuntimeContext& r, const std::unordered_map<const Ast::Expr*, ExprRecord>& recs,
             const EscapeSink& esc, ConstPropStats& st)
        : rt(r), records(recs), escape(esc), stats(st) {}

    const ExprRecord* rec_of(const Ast::Expr* e) const noexcept {
        auto it = records.find(e);
        return (it != records.end() && it->second.visited) ? &it->second : nullptr;
    }

    bool is_pure(const Ast::Expr* e) const noexcept {
        const auto* r = rec_of(e);
        return r && r->pure;
    }

    static bool is_slot_op_kind(Ast::BuiltinKind k) noexcept {
        using K = Ast::BuiltinKind;
        return k == K::Allocate || k == K::AllocateVal || k == K::Bind ||
               k == K::Write || k == K::Touch || k == K::Drop;
    }

    bool all_dead(const ExprRecord::SlotTargetSet& ts) const noexcept {
        if (ts.unknown || ts.slots.empty()) return false;
        for (SlotKey key : ts.slots) {
            if (!escape.is_slot_dead(key)) return false;
        }
        return true;
    }

    bool is_dead_seed(const ExprRecord* r, size_t seed_idx) const noexcept {
        return r && !r->may_trap_self && seed_idx < r->seed_sites.size() && all_dead(r->seed_sites[seed_idx]);
    }

    bool is_dead_slot_op(const Ast::Expr* e, Ast::BuiltinKind k) const noexcept {
        if (!is_slot_op_kind(k)) return false;
        const ExprRecord* r = rec_of(e);
        return r && !r->may_trap_self && r->slot_access == SlotAccessKind::Op && all_dead(r->targets);
    }

    void bump_dead_stat(Ast::BuiltinKind k) noexcept {
        using K = Ast::BuiltinKind;
        if (k == K::Bind) ++stats.eliminated_dead_binds;
        else if (k == K::Write) ++stats.eliminated_dead_writes;
        else ++stats.eliminated_dead_slots;
    }

    Ast::ExprPtr make_unit_expr() const {
        return Ast::make_expr<Ast::ValueExpr>(reify_ast_value(rt, Value{rt.shapes.unit_shape, nullptr}));
    }

    Ast::ExprPtr combine_effects(std::vector<Ast::ExprPtr> effects) {
        if (effects.empty()) return nullptr;
        if (effects.size() == 1) return std::move(effects[0]);
        return Ast::make_expr<Ast::SequenceExpr>(std::move(effects));
    }

    Ast::ExprPtr rewrite_for_effect(const Ast::ExprPtr& expr) {
        if (!expr) return nullptr;
        if (auto it = effect_memo.find(expr.get()); it != effect_memo.end()) return it->second;

        if (std::holds_alternative<Ast::ValueExpr>(expr->node) || is_pure(expr.get())) {
            return effect_memo.emplace(expr.get(), nullptr).first->second;
        }

        if (const auto* seq = std::get_if<Ast::SequenceExpr>(&expr->node)) {
            std::vector<Ast::ExprPtr> kept;
            kept.reserve(seq->items.size());
            bool same = true;
            for (const auto& item : seq->items) {
                Ast::ExprPtr eff = rewrite_for_effect(item);
                if (!eff) {
                    same = false;
                } else {
                    if (eff.get() != item.get()) same = false;
                    kept.push_back(std::move(eff));
                }
            }
            if (same && kept.size() == seq->items.size()) {
                return effect_memo.emplace(expr.get(), expr).first->second;
            }
            return effect_memo.emplace(expr.get(), combine_effects(std::move(kept))).first->second;
        }

        if (const auto* b = std::get_if<Ast::BuiltinExpr>(&expr->node)) {
            if (is_dead_slot_op(expr.get(), b->kind)) {
                bump_dead_stat(b->kind);
                changed = true;
                std::vector<Ast::ExprPtr> kept;
                kept.reserve(b->args.size());
                for (const auto& arg : b->args) {
                    if (Ast::ExprPtr eff = rewrite_for_effect(arg)) kept.push_back(std::move(eff));
                }
                return effect_memo.emplace(expr.get(), combine_effects(std::move(kept))).first->second;
            }
            const ExprRecord* rec = rec_of(expr.get());
            if (rec && !rec->may_trap_self && b->args.size() == 1) {
                if (b->kind == Ast::BuiltinKind::Deref) {
                    changed = true;
                    return effect_memo.emplace(expr.get(), rewrite_for_effect(b->args[0])).first->second;
                }
                if (b->kind == Ast::BuiltinKind::Move) {
                    changed = true;
                    Ast::ExprPtr drop_n = Ast::make_expr<Ast::BuiltinExpr>(
                        Ast::BuiltinKind::Drop, std::vector<Ast::ExprPtr>{rewrite(b->args[0])});
                    return effect_memo.emplace(expr.get(), std::move(drop_n)).first->second;
                }
            }
        }

        Ast::ExprPtr res = rewrite(expr);
        return effect_memo.emplace(expr.get(), std::move(res)).first->second;
    }

    Ast::AstValue rewrite_val(const Ast::AstValue& av, bool& vc) {
        if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av.data)) {
            if (ap->ast && !ancestor_protos.contains(ap->ast.get())) {
                ancestor_protos.insert(ap->ast.get());
                Ast::ExprPtr nb = rewrite(ap->ast);
                ancestor_protos.erase(ap->ast.get());
                if (nb.get() != ap->ast.get()) { vc = true; return Ast::AstValue(Ast::AstProtoVal{std::move(nb), ap->origin_id}); }
            }
        } else if (const auto* sv = std::get_if<Ast::StructVal>(&av.data)) {
            std::optional<Ast::StructVal> out;
            for (size_t i = 0; i < sv->fields.size(); ++i) {
                bool fc = false;
                Ast::AstValue nv = rewrite_val(sv->fields[i].value, fc);
                if (fc) {
                    if (!out) out.emplace(*sv);
                    out->fields[i].value = std::move(nv);
                }
            }
            if (out) { vc = true; return Ast::AstValue(std::move(*out)); }
        }
        return av;
    }

    Ast::ExprPtr rewrite(const Ast::ExprPtr& expr) {
        if (!expr) return expr;
        if (auto it = memo.find(expr.get()); it != memo.end()) return it->second;
        const ExprRecord* rec = rec_of(expr.get());

        Ast::ExprPtr res = expr;
        if (const auto* ve = std::get_if<Ast::ValueExpr>(&expr->node)) {
            bool vc = false;
            Ast::AstValue nv = rewrite_val(ve->value, vc);
            if (vc) { changed = true; res = Ast::make_expr<Ast::ValueExpr>(std::move(nv)); }
        } else if (const auto* seq = std::get_if<Ast::SequenceExpr>(&expr->node)) {
            bool any = false;
            std::vector<Ast::ExprPtr> items;
            items.reserve(seq->items.size());
            const size_t n = seq->items.size();
            for (size_t idx = 0; idx < n; ++idx) {
                const auto& orig = seq->items[idx];
                if (idx + 1 < n) {
                    Ast::ExprPtr eff = rewrite_for_effect(orig);
                    if (!eff) {
                        any = true;
                    } else {
                        any = any || (eff.get() != orig.get());
                        items.push_back(std::move(eff));
                    }
                } else {
                    Ast::ExprPtr ni = rewrite(orig);
                    any = any || (ni.get() != orig.get());
                    items.push_back(std::move(ni));
                }
            }
            if (items.size() == 1 && n > 1) {
                changed = true;
                res = std::move(items[0]);
            } else if (any) {
                changed = true;
                res = items.empty() ? make_unit_expr() : Ast::make_expr<Ast::SequenceExpr>(std::move(items));
            }
        } else if (const auto* b = std::get_if<Ast::BuiltinExpr>(&expr->node)) {
            // Rule 3: Dead non-escaping slot operation elimination (Value Context).
            if (is_dead_slot_op(expr.get(), b->kind)) {
                using K = Ast::BuiltinKind;
                Ast::ExprPtr val_out;
                if (b->kind == K::Write || b->kind == K::Touch || b->kind == K::Drop) {
                    val_out = make_unit_expr();
                } else if (b->kind == K::Bind && rec && read_const<uint8_t>(rec->summary, rt.shapes.raw1_shape).has_value()) {
                    try {
                        val_out = Ast::make_expr<Ast::ValueExpr>(reify_ast_value(rt, std::get<Value>(rec->summary.data)));
                    } catch (const std::runtime_error&) {}
                }
                if (val_out) {
                    bump_dead_stat(b->kind);
                    changed = true;
                    std::vector<Ast::ExprPtr> out_seq;
                    out_seq.reserve(b->args.size() + 1);
                    for (const auto& arg : b->args) {
                        if (Ast::ExprPtr eff = rewrite_for_effect(arg)) out_seq.push_back(std::move(eff));
                    }
                    out_seq.push_back(std::move(val_out));
                    res = (out_seq.size() == 1) ? std::move(out_seq[0]) : Ast::make_expr<Ast::SequenceExpr>(std::move(out_seq));
                    return memo.emplace(expr.get(), std::move(res)).first->second;
                }
            }

            if (b->kind == Ast::BuiltinKind::Block && b->args.size() >= 2 && (b->args.size() - 2) % 3 == 0) {
                bool any = false;
                std::vector<Ast::ExprPtr> pre_effects;
                std::vector<Ast::ExprPtr> nargs;
                nargs.reserve(b->args.size());
                Ast::ExprPtr na0 = rewrite(b->args[0]);
                Ast::ExprPtr na1 = rewrite(b->args[1]);
                any = any || (na0.get() != b->args[0].get()) || (na1.get() != b->args[1].get());
                nargs.push_back(std::move(na0));
                nargs.push_back(std::move(na1));
                for (size_t i = 2; i < b->args.size(); i += 3) {
                    const size_t seed_idx = (i - 2) / 3;
                    if (is_dead_seed(rec, seed_idx)) {
                        any = true;
                        ++stats.eliminated_dead_slots;
                        if (Ast::ExprPtr eff = rewrite_for_effect(b->args[i + 1])) {
                            pre_effects.push_back(std::move(eff));
                        }
                        continue;
                    }
                    for (size_t j = 0; j < 3; ++j) {
                        Ast::ExprPtr na = rewrite(b->args[i + j]);
                        any = any || (na.get() != b->args[i + j].get());
                        nargs.push_back(std::move(na));
                    }
                }
                if (any) {
                    changed = true;
                    Ast::ExprPtr blk_n = Ast::make_expr<Ast::BuiltinExpr>(b->kind, std::move(nargs));
                    if (!pre_effects.empty()) {
                        pre_effects.push_back(std::move(blk_n));
                        res = Ast::make_expr<Ast::SequenceExpr>(std::move(pre_effects));
                    } else {
                        res = std::move(blk_n);
                    }
                }
            } else {
                bool any = false;
                std::vector<Ast::ExprPtr> nargs;
                nargs.reserve(b->args.size());
                for (size_t i = 0; i < b->args.size(); ++i) {
                    Ast::ExprPtr na = rewrite(b->args[i]);
                    any = any || (na.get() != b->args[i].get());
                    nargs.push_back(std::move(na));
                }
                if (any) { changed = true; res = Ast::make_expr<Ast::BuiltinExpr>(b->kind, std::move(nargs)); }
            }
        }
        return memo.emplace(expr.get(), std::move(res)).first->second;
    }
};

} // namespace

RewriteOutcome rewrite_ast(const RuntimeContext& rt,
                           const std::unordered_map<const Ast::Expr*, ExprRecord>& records,
                           const EscapeSink& escape,
                           ConstPropStats& stats,
                           const Ast::ExprPtr& root) {
    Rewriter rw(rt, records, escape, stats);
    Ast::ExprPtr out = rw.rewrite(root);
    return RewriteOutcome{std::move(out), rw.changed, std::move(rw.memo)};
}

} // namespace reverSilly::Lang::Opt::Detail
