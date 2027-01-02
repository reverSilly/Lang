#include "../analysis/StaticAnalysis.h"
#include "../ast/Ast.h"
#include "../ast/AstPrinter.h"
#include "../opt/AstConstProp.h"
#include "TestHelpers.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

using namespace reverSilly::Lang;

namespace {

using namespace TestHelpers;
using TestHelpers::make_bind;

Opt::ConstPropAnalysis run_cp(const Ast::ExprPtr& root) {
    Opt::ConstPropOptions opts;
    opts.trap_policy = Opt::TrapPolicy::PreserveRuntimeTrap;
    return Opt::analyze_ast(root, opts);
}

void test_fact_extractor_and_static_frame() {
    auto add_proto = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Proto,
        std::vector<Ast::ExprPtr>{Ast::make_expr<Ast::ValueExpr>(
            Ast::AstValue(Ast::IntrinsicVal{Ast::AstIntBinOp{Ast::IntBinKind::Add, 8, "a", "b"}}))});
    auto eval_add = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Evaluate, std::vector<Ast::ExprPtr>{add_proto});
    auto blk_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("a", make_raw8(10)),
        make_bind("b", make_raw8(32)),
        Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::Break, std::vector<Ast::ExprPtr>{eval_add}),
    });
    auto blk = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Block,
        std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(
                Ast::BuiltinKind::Proto,
                std::vector<Ast::ExprPtr>{Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{blk_body}))}),
            make_raw1(0),
        });

    // 1. FactExtractor with ConstPropResult always works (even when Souffle is disabled)
    auto cp = run_cp(blk);
    Analysis::ExtractedFacts facts = Analysis::extract_facts(blk, cp);
    assert(facts.total_block_sites == 1);
    assert(facts.total_eval_sites == 1);
    assert(facts.is_ast_proto.size() == 2); // root 0 + blk_body 1
    const int32_t blk_eid = *facts.index->expr_id(blk.get());
    const int32_t eval_eid = *facts.index->expr_id(eval_add.get());
    assert(std::find(facts.cp_frame_layout_ok.begin(), facts.cp_frame_layout_ok.end(), blk_eid) != facts.cp_frame_layout_ok.end());
    assert(facts.cp_block_target.size() == 1 && facts.cp_block_target[0].first == blk_eid);
    assert(facts.cp_eval_target.size() == 1 && facts.cp_eval_target[0].first == eval_eid);

    // 2. Full Souffle analysis
    Analysis::AnalysisResult res = Analysis::analyze_ast(blk, cp);
    assert(res.stats.total_block_sites == 1);
    assert(res.stats.total_eval_sites == 1);
    if (!Analysis::static_analysis_available()) {
        assert(!res.available && !res.is_static_frame(blk.get()));
        return;
    }

    assert(res.available);
    assert(res.is_static_frame(blk.get()));
    assert(res.is_static_frame_alloca_by_id(blk_eid));
    assert(res.frame_always_breaks_by_id(blk_eid));
    assert(res.monomorphic_block_proto(blk.get()).has_value());
    assert(res.monomorphic_eval_proto(eval_add.get()).has_value());

    Ast::AstPrintOptions opts;
    opts.annotate_expr = [&](const Ast::Expr* e) { return res.describe_expr(e); };
    std::string annotated = Ast::to_text(blk, opts);
    assert(annotated.find("StaticFrame") != std::string::npos);
    assert(annotated.find("MonoEval(") != std::string::npos);
}

void test_static_frame_requires_complete_this() {
    auto field = make_this_field("x");
    const auto* self = std::get<Ast::BuiltinExpr>(field->node).args[0].get();
    auto blk = make_block(Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("x", make_raw8(42)), make_break(make_deref(field)),
    }));
    auto cp = run_cp(blk);
    const auto fid = cp.frame(blk.get())->frame_id;
    const Opt::FrameExprKey key{fid, self};
    assert(Analysis::extract_facts(blk, cp).cp_complete_this.size() == 1);
    if (Analysis::static_analysis_available()) assert(Analysis::analyze_ast(blk, cp).is_static_frame(blk.get()));

    auto partial = std::make_shared<Opt::AbstractFrameShape>();
    partial->has_untracked_binds = true;
    cp.frame_exprs.at(key) = Opt::AbstractValue::sym_frame(fid, partial);
    auto facts = Analysis::extract_facts(blk, cp);
    assert(facts.cp_complete_this.empty() && !facts.cp_frame_ptr_frame.empty());
    assert(!Analysis::analyze_ast(blk, cp).is_static_frame(blk.get()));
    cp.frame_exprs.erase(key);
    assert(!Analysis::analyze_ast(blk, cp).is_static_frame(blk.get()));
}

void test_coro_suspend_propagation_and_cross_frame_drop_guard() {
    using K = Ast::BuiltinKind;

    // 1. #resume inside child #block disqualifies BOTH child and ancestor (frame_may_suspend).
    auto susp_inner_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(K::Resume, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(K::Caller, std::vector<Ast::ExprPtr>{}), make_raw8(0),
        }),
        make_break(make_raw8(0)),
    });
    auto susp_inner = make_block(susp_inner_body);
    auto susp_outer = make_block(Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("v", make_raw8(1)), susp_inner, make_break(make_raw8(0)),
    }));
    auto susp_res = Analysis::analyze_ast(susp_outer);

    // 2. Cross-frame #drop: child dropping parent slot disqualifies outer_drop_blk.
    auto drop_arg = Ast::make_expr<Ast::BuiltinExpr>(K::Field, std::vector<Ast::ExprPtr>{
        make_deref_field("__parent"), Ast::make_symbol_expr("v"),
    });
    auto inner_drop_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(K::Drop, std::vector<Ast::ExprPtr>{drop_arg}),
        make_break(make_raw8(0)),
    });
    auto inner_drop_blk = Ast::make_expr<Ast::BuiltinExpr>(K::Block, std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(K::Proto, std::vector<Ast::ExprPtr>{Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{inner_drop_body}))}),
        make_raw1(0), Ast::make_symbol_expr("__parent"), make_this(), make_raw1(0),
    });
    auto outer_drop_blk = make_block(Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("v", make_raw8(77)), inner_drop_blk, make_break(make_raw8(0)),
    }));
    auto drop_cp = run_cp(outer_drop_blk);
    auto drop_facts = Analysis::extract_facts(outer_drop_blk, drop_cp);
    const int32_t drop_arg_eid = *drop_facts.index->expr_id(drop_arg.get());
    const int32_t outer_eid = *drop_facts.index->expr_id(outer_drop_blk.get());
    const int32_t inner_eid = *drop_facts.index->expr_id(inner_drop_blk.get());
    assert(std::any_of(drop_facts.cp_frame_ptr_slot.begin(), drop_facts.cp_frame_ptr_slot.end(),
                     [&](const auto& r) { return std::get<0>(r) == inner_eid && std::get<1>(r) == drop_arg_eid && std::get<2>(r) == outer_eid; }));

    auto drop_res = Analysis::analyze_ast(outer_drop_blk, drop_cp);
    if (!Analysis::static_analysis_available()) return;

    assert(!susp_res.is_static_frame(susp_inner.get()));
    assert(!susp_res.is_static_frame(susp_outer.get()));
    assert(!drop_res.is_static_frame(outer_drop_blk.get()));
}

void test_shape_interner_unification_and_indirect_branch() {
    using K = Ast::BuiltinKind;
    Ast::AstShape unit{0, 1, {}}, raw1{1, 1, {}}, raw8{8, 8, {}};
    Ast::AstShape ptr_permuted{
        24, 8,
        {
            Ast::AstField{"__ptr_tag", 17, unit, 0},
            Ast::AstField{"mutability", 16, raw1, 0},
            Ast::AstField{"shape_ptr", 8, raw8, 0},
            Ast::AstField{"addr", 0, raw8, 0},
        },
    };
    Analysis::AstIndex idx;
    assert(idx.intern_shape(ptr_permuted) == Analysis::SH_POINTER);

    auto then_p = Ast::make_expr<Ast::BuiltinExpr>(K::Proto, std::vector<Ast::ExprPtr>{Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{make_raw8(1)}))});
    auto else_p = Ast::make_expr<Ast::BuiltinExpr>(K::Proto, std::vector<Ast::ExprPtr>{Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{make_raw8(2)}))});
    auto br_expr = Ast::make_expr<Ast::BuiltinExpr>(K::Branch, std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(K::Destroy, std::vector<Ast::ExprPtr>{Ast::make_expr<Ast::BuiltinExpr>(K::Caller, std::vector<Ast::ExprPtr>{})}),
        make_deref_field("then_fn"), make_deref_field("else_fn"),
    });
    auto br_blk = make_block(Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("then_fn", then_p), make_bind("else_fn", else_p), br_expr, make_break(make_raw8(0)),
    }));

    auto cp = run_cp(br_blk);
    auto facts = Analysis::extract_facts(br_blk, cp);
    const int32_t br_eid = *facts.index->expr_id(br_expr.get());
    assert(facts.cp_branch_target.size() == 2);
    assert(std::get<0>(facts.cp_branch_target[0]) == br_eid && std::get<0>(facts.cp_branch_target[1]) == br_eid);

    auto res = Analysis::analyze_ast(br_blk, cp);
    if (!res.available) return;
    assert(res.is_static_frame(br_blk.get()));
    auto br_t = res.monomorphic_branch_proto(br_expr.get(), 1);
    auto br_e = res.monomorphic_branch_proto(br_expr.get(), 2);
    assert(br_t.has_value() && br_e.has_value() && *br_t != *br_e);

    // Dead branch arm from constant raw1(1): dead else-arm is unknown/non-breaking,
    // yet cp_branch_dead keeps the enclosing block StaticFrame + frame_always_breaks.
    auto dead_br = Ast::make_expr<Ast::BuiltinExpr>(K::Branch, std::vector<Ast::ExprPtr>{
        make_raw1(1),
        Ast::make_expr<Ast::BuiltinExpr>(K::Proto, std::vector<Ast::ExprPtr>{Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{make_break(make_raw8(42))}))}),
        Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(K::In, std::vector<Ast::ExprPtr>{}),
        }),
    });
    auto dead_blk = make_block(dead_br);
    auto dead_cp = run_cp(dead_blk);
    auto dead_facts = Analysis::extract_facts(dead_blk, dead_cp);
    const int32_t dead_br_eid = *dead_facts.index->expr_id(dead_br.get());
    assert(std::any_of(dead_facts.cp_branch_dead.begin(), dead_facts.cp_branch_dead.end(),
                       [&](const auto& r) { return r.first == dead_br_eid && r.second == 2; }));
    auto dead_res = Analysis::analyze_ast(dead_blk, dead_cp);
    assert(dead_res.is_static_frame(dead_blk.get()));
    assert(dead_res.frame_always_breaks_by_id(*dead_facts.index->expr_id(dead_blk.get())));
}

} // namespace

int main() {
    test_fact_extractor_and_static_frame();
    test_static_frame_requires_complete_this();
    test_coro_suspend_propagation_and_cross_frame_drop_guard();
    test_shape_interner_unification_and_indirect_branch();
    std::cout << "All StaticAnalysis tests passed ("
              << (Analysis::static_analysis_available() ? "Souffle enabled" : "Souffle disabled")
              << " build)." << std::endl;
    return 0;
}
