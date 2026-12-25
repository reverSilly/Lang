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
            if (b->kind == Ast::BuiltinKind::Block && rec &&
                ((rec->block_fold_dec == BlockFoldDec::FoldToAllocVal && rec->block_fold_val.is_const()) ||
                 (rec->block_fold_dec == BlockFoldDec::FoldToThisField && rec->block_fold_sym != 0))) {
                changed = true;
                ++stats.folded_constants;
                std::vector<Ast::ExprPtr> kept;
                kept.reserve(b->args.size());
                for (const auto& arg : b->args) {
                    if (Ast::ExprPtr eff = rewrite_for_effect(arg)) kept.push_back(std::move(eff));
                }
                return effect_memo.emplace(expr.get(), combine_effects(std::move(kept))).first->second;
            }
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

    bool contains_ancestor_proto(const Ast::AstValue& av) const noexcept {
        if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av.data)) {
            return ap->ast && ancestor_protos.contains(ap->ast.get());
        }
        if (const auto* sv = std::get_if<Ast::StructVal>(&av.data)) {
            for (const auto& f : sv->fields) {
                if (contains_ancestor_proto(f.value)) return true;
            }
        }
        return false;
    }

    // Single exit for reifying compile-time Values into AST constants.
    // Never materialize an AstProtoVal whose AST is currently in ancestor_protos,
    // since the rewritten version does not exist yet and embedding the old pointer
    // splits the proto into mixed old/new versions.
    std::optional<Ast::AstValue> try_reify_const_value(const Value& v) {
        try {
            Ast::AstValue av = reify_ast_value(rt, v);
            if (contains_ancestor_proto(av)) return std::nullopt;
            bool vc = false;
            return rewrite_val(av, vc);
        } catch (const std::runtime_error&) {
            return std::nullopt;
        }
    }

    static bool is_canonical_proto_target(const Ast::ExprPtr& target) noexcept {
        const auto* b = target ? std::get_if<Ast::BuiltinExpr>(&target->node) : nullptr;
        return b && b->kind == Ast::BuiltinKind::Proto && b->args.size() == 1 && b->args[0] &&
               std::holds_alternative<Ast::ValueExpr>(b->args[0]->node);
    }

    Ast::ExprPtr rewrite_proto_target(const Ast::ExprPtr& target) {
        if (target && !is_canonical_proto_target(target) && is_pure(target.get())) {
            const auto* r = rec_of(target.get());
            if (r) {
                if (const auto* sp = std::get_if<SymbolicProto>(&r->summary.data); sp && sp->desc) {
                    if (const auto* ap = std::get_if<AstProtoDesc>(&sp->desc->payload);
                        ap && ap->ast && !ancestor_protos.contains(ap->ast.get())) {
                        ancestor_protos.insert(ap->ast.get());
                        Ast::ExprPtr rw = rewrite(ap->ast);
                        ancestor_protos.erase(ap->ast.get());
                        changed = true;
                        ++stats.folded_proto_targets;
                        auto desc_val = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{std::move(rw), ap->origin_id ? ap->origin_id : Ast::alloc_proto_origin_id()}));
                        return Ast::make_expr<Ast::BuiltinExpr>(
                            Ast::BuiltinKind::Proto, std::vector<Ast::ExprPtr>{std::move(desc_val)});
                    }
                    if (std::holds_alternative<IntrinsicDesc>(sp->desc->payload) ||
                        std::holds_alternative<FfiBindPtrDesc>(sp->desc->payload)) {
                        try {
                            uint64_t desc_addr = reinterpret_cast<uint64_t>(sp->desc);
                            Ast::AstValue av = reify_ast_value(rt, Value{rt.shapes.proto_desc_shape, reinterpret_cast<uint8_t*>(&desc_addr)});
                            changed = true;
                            ++stats.folded_proto_targets;
                            auto desc_val = Ast::make_expr<Ast::ValueExpr>(std::move(av));
                            return Ast::make_expr<Ast::BuiltinExpr>(
                                Ast::BuiltinKind::Proto, std::vector<Ast::ExprPtr>{std::move(desc_val)});
                        } catch (const std::runtime_error&) {}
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
            if (auto av = try_reify_const_value(std::get<Value>(rec->summary.data))) {
                Ast::ExprPtr folded = Ast::make_expr<Ast::ValueExpr>(std::move(*av));
                changed = true;
                ++stats.folded_constants;
                return memo.emplace(expr.get(), std::move(folded)).first->second;
            }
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

            auto make_this_field = [&](Runtime::SymbolId sym_id) -> Ast::ExprPtr {
                std::string_view nm = rt.symbols.name(sym_id);
                if (nm.empty()) return nullptr;
                auto th = Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::This, std::vector<Ast::ExprPtr>{});
                auto sym_e = Ast::make_symbol_expr(std::string(nm));
                return Ast::make_expr<Ast::BuiltinExpr>(
                    Ast::BuiltinKind::Field, std::vector<Ast::ExprPtr>{std::move(th), std::move(sym_e)});
            };

            // Effect-free #block returning a known constant -> #allocate_val(C, is_mut),
            // or returning a live named slot of #this -> #allocate_val(#field(#this, sym), is_mut).
            if (b->kind == Ast::BuiltinKind::Block && rec &&
                ((rec->block_fold_dec == BlockFoldDec::FoldToAllocVal && rec->block_fold_val.is_const()) ||
                 (rec->block_fold_dec == BlockFoldDec::FoldToThisField && rec->block_fold_sym != 0))) {
                try {
                    Ast::ExprPtr val_e;
                    if (rec->block_fold_dec == BlockFoldDec::FoldToAllocVal) {
                        if (auto av = try_reify_const_value(std::get<Value>(rec->block_fold_val.data))) {
                            val_e = Ast::make_expr<Ast::ValueExpr>(std::move(*av));
                        }
                    } else {
                        val_e = make_this_field(rec->block_fold_sym);
                    }
                    if (val_e) {
                        uint8_t mut_b = rec->block_fold_mut;
                        Ast::ExprPtr mut_e = Ast::make_expr<Ast::ValueExpr>(reify_ast_value(rt, Value{rt.shapes.raw1_shape, &mut_b}));
                        Ast::ExprPtr alloc_e = Ast::make_expr<Ast::BuiltinExpr>(
                            Ast::BuiltinKind::AllocateVal, std::vector<Ast::ExprPtr>{std::move(val_e), std::move(mut_e)});
                        std::vector<Ast::ExprPtr> out_seq;
                        for (const auto& arg : b->args) {
                            if (Ast::ExprPtr eff = rewrite_for_effect(arg)) out_seq.push_back(std::move(eff));
                        }
                        out_seq.push_back(std::move(alloc_e));
                        changed = true;
                        ++stats.folded_constants;
                        res = (out_seq.size() == 1) ? std::move(out_seq[0]) : Ast::make_expr<Ast::SequenceExpr>(std::move(out_seq));
                        return memo.emplace(expr.get(), std::move(res)).first->second;
                    }
                } catch (const std::runtime_error&) {}
            }

            // #move(#block(...)) where #block is FoldToThisField -> (arg_effects... ; #field(#this, sym)).
            if (b->kind == Ast::BuiltinKind::Move && b->args.size() == 1 && rec && !rec->may_trap_self) {
                if (const auto* blk = std::get_if<Ast::BuiltinExpr>(&b->args[0]->node);
                    blk && blk->kind == Ast::BuiltinKind::Block) {
                    const ExprRecord* brec = rec_of(b->args[0].get());
                    if (brec && brec->block_fold_dec == BlockFoldDec::FoldToThisField && brec->block_fold_sym != 0) {
                        if (Ast::ExprPtr fld_e = make_this_field(brec->block_fold_sym)) {
                            std::vector<Ast::ExprPtr> out_seq;
                            for (const auto& arg : blk->args) {
                                if (Ast::ExprPtr eff = rewrite_for_effect(arg)) out_seq.push_back(std::move(eff));
                            }
                            out_seq.push_back(std::move(fld_e));
                            changed = true;
                            ++stats.folded_constants;
                            res = (out_seq.size() == 1) ? std::move(out_seq[0]) : Ast::make_expr<Ast::SequenceExpr>(std::move(out_seq));
                            return memo.emplace(expr.get(), std::move(res)).first->second;
                        }
                    }
                }
            }

            // Constant #deref(p) -> (p_eff ; C) and constant #move(p) -> (#drop(p) ; C).
            if ((b->kind == Ast::BuiltinKind::Deref || b->kind == Ast::BuiltinKind::Move) &&
                b->args.size() == 1 && rec && !rec->may_trap_self && rec->summary.is_const()) {
                if (auto av = try_reify_const_value(std::get<Value>(rec->summary.data))) {
                    Ast::ExprPtr c_e = Ast::make_expr<Ast::ValueExpr>(std::move(*av));
                    changed = true;
                    ++stats.folded_constants;
                    if (b->kind == Ast::BuiltinKind::Deref) {
                        if (Ast::ExprPtr p_eff = rewrite_for_effect(b->args[0])) {
                            res = Ast::make_expr<Ast::SequenceExpr>(
                                std::vector<Ast::ExprPtr>{std::move(p_eff), std::move(c_e)});
                        } else {
                            res = std::move(c_e);
                        }
                    } else {
                        Ast::ExprPtr drop_n = Ast::make_expr<Ast::BuiltinExpr>(
                            Ast::BuiltinKind::Drop, std::vector<Ast::ExprPtr>{rewrite(b->args[0])});
                        res = Ast::make_expr<Ast::SequenceExpr>(
                            std::vector<Ast::ExprPtr>{std::move(drop_n), std::move(c_e)});
                    }
                    return memo.emplace(expr.get(), std::move(res)).first->second;
                }
            }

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
                    std::vector<Ast::ExprPtr> seq;
                    if (Ast::ExprPtr ce = rewrite_for_effect(cond_e)) seq.push_back(std::move(ce));
                    if (Ast::ExprPtr de = rewrite_for_effect(dead_e)) seq.push_back(std::move(de));
                    seq.push_back(std::move(eval_n));
                    res = (seq.size() == 1) ? std::move(seq[0]) : Ast::make_expr<Ast::SequenceExpr>(std::move(seq));
                    return memo.emplace(expr.get(), std::move(res)).first->second;
                }
            }
            if (b->kind == Ast::BuiltinKind::Block && b->args.size() >= 2 && (b->args.size() - 2) % 3 == 0) {
                bool any = false;
                std::vector<Ast::ExprPtr> pre_effects;
                std::vector<Ast::ExprPtr> nargs;
                nargs.reserve(b->args.size());
                Ast::ExprPtr na0 = rewrite_proto_target(b->args[0]);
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
                    Ast::ExprPtr na = (i == 0 && b->kind == Ast::BuiltinKind::Evaluate)
                                          ? rewrite_proto_target(b->args[i]) : rewrite(b->args[i]);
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
