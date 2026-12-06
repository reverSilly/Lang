#include "../ast/Ast.h"
#include "../analysis/AstIndex.h"
#include "../eval/Evaluator.h"
#include "../opt/AstInline.h"
#include "../runtime/Runtime.h"
#include "TestHelpers.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

using namespace reverSilly::Lang;
using namespace reverSilly::Lang::Ast;

namespace {

using TestHelpers::make_raw1;
using TestHelpers::make_raw8;

ExprPtr make_builtin(BuiltinKind k, std::vector<ExprPtr> args = {}) {
    return make_expr<BuiltinExpr>(k, std::move(args));
}

ExprPtr make_proto_val(ExprPtr body) {
    return make_expr<ValueExpr>(AstValue(AstProtoVal{std::move(body)}));
}

void test_inline_shared_eval_and_distinct_ids() {
    // Shared small wrapper: #deref(#block(proto { #break(raw8(42)) }, raw1(0)))
    ExprPtr inner_body = make_builtin(BuiltinKind::Break, {make_raw8(42)});
    ExprPtr inner_blk = make_builtin(BuiltinKind::Block, {make_proto_val(inner_body), make_raw1(0)});
    ExprPtr wrapper = make_builtin(BuiltinKind::Deref, {inner_blk});

    // Two call sites sharing `wrapper` via `#evaluate(AstProtoVal(wrapper))`
    ExprPtr untouched = make_raw8(99);
    ExprPtr root = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        untouched,
        make_builtin(BuiltinKind::Evaluate, {make_proto_val(wrapper)}),
        make_builtin(BuiltinKind::Evaluate, {make_proto_val(wrapper)}),
    });

    auto res = Opt::inline_small_protos(root);
    assert(res.root && res.root.get() != root.get());
    assert(res.stats.inlined_eval_sites == 2);
    assert(res.stats.skipped_by_size == 0);
    assert(res.stats.skipped_by_budget == 0);
    assert(res.stats.skipped_by_depth_or_cycle == 0);

    const auto* seq = std::get_if<SequenceExpr>(&res.root->node);
    assert(seq && seq->items.size() == 3);
    // Untouched child keeps exact pointer identity (CoW).
    assert(seq->items[0].get() == untouched.get());
    // Both inlined sites are distinct Expr* (and their inner #block protos have distinct ProtoIds).
    assert(seq->items[1].get() != seq->items[2].get());

    auto idx = Analysis::AstIndex::build(res.root);
    auto id1 = idx->expr_id(seq->items[1].get());
    auto id2 = idx->expr_id(seq->items[2].get());
    assert(id1 && id2 && *id1 != *id2);

    const auto* d1 = std::get_if<BuiltinExpr>(&seq->items[1]->node);
    const auto* d2 = std::get_if<BuiltinExpr>(&seq->items[2]->node);
    assert(d1 && d1->kind == BuiltinKind::Deref);
    assert(d2 && d2->kind == BuiltinKind::Deref);
    const auto* b1 = std::get_if<BuiltinExpr>(&d1->args[0]->node);
    const auto* b2 = std::get_if<BuiltinExpr>(&d2->args[0]->node);
    assert(b1 && b1->kind == BuiltinKind::Block);
    assert(b2 && b2->kind == BuiltinKind::Block);
    const auto* p1 = std::get_if<AstProtoVal>(&std::get<ValueExpr>(b1->args[0]->node).value.data);
    const auto* p2 = std::get_if<AstProtoVal>(&std::get<ValueExpr>(b2->args[0]->node).value.data);
    assert(p1 && p2 && p1->ast.get() != p2->ast.get());
    auto pid1 = idx->ast_proto_id(p1->ast.get());
    auto pid2 = idx->ast_proto_id(p2->ast.get());
    assert(pid1 && pid2 && *pid1 != *pid2);

    // Disabled pass returns exact root pointer.
    Opt::InlineOptions off;
    off.enabled = false;
    auto no_res = Opt::inline_small_protos(root, off);
    assert(no_res.root.get() == root.get());
    assert(no_res.stats.inlined_eval_sites == 0);
}

void test_size_budget_depth_and_struct_env_sharing() {
    // Build a large proto (~20 nodes) to test size guard & StructVal sharing.
    std::vector<ExprPtr> many;
    for (uint64_t i = 0; i < 20; ++i) {
        many.push_back(make_raw8(i));
    }
    ExprPtr big_body = make_expr<SequenceExpr>(std::move(many));

    // Small proto that embeds `big_body` inside a read-only StructVal environment.
    StructVal env;
    env.size = 8;
    env.align = 8;
    env.fields.push_back(AstStructField{"big", 0, AstValue(AstProtoVal{big_body}), 0});
    ExprPtr env_expr = make_expr<ValueExpr>(AstValue(env));
    ExprPtr small_with_env = make_expr<SequenceExpr>(std::vector<ExprPtr>{env_expr, make_raw8(7)});

    ExprPtr root = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_builtin(BuiltinKind::Evaluate, {make_proto_val(small_with_env)}),
        make_builtin(BuiltinKind::Evaluate, {make_proto_val(small_with_env)}),
        make_builtin(BuiltinKind::Evaluate, {make_proto_val(big_body)}),
    });

    Opt::InlineOptions opts;
    opts.max_body_nodes = 10; // small_with_env has 3 body nodes (StructVal env not counted); big_body has 21.
    auto res = Opt::inline_small_protos(root, opts);
    assert(res.stats.inlined_eval_sites == 2);
    assert(res.stats.skipped_by_size == 1);

    // Verify `big_body` inside the two cloned StructVal environments stayed shared (not deep-cloned).
    const auto* rseq = std::get_if<SequenceExpr>(&res.root->node);
    assert(rseq && rseq->items.size() == 3);
    const auto& s1 = std::get<SequenceExpr>(rseq->items[0]->node);
    const auto& s2 = std::get<SequenceExpr>(rseq->items[1]->node);
    const auto& sv1 = std::get<StructVal>(std::get<ValueExpr>(s1.items[0]->node).value.data);
    const auto& sv2 = std::get<StructVal>(std::get<ValueExpr>(s2.items[0]->node).value.data);
    const auto& ap1 = std::get<AstProtoVal>(sv1.fields[0].value.data);
    const auto& ap2 = std::get<AstProtoVal>(sv2.fields[0].value.data);
    assert(ap1.ast.get() == big_body.get());
    assert(ap2.ast.get() == big_body.get());

    // Depth guard: p_outer -> #evaluate(p_inner) -> #evaluate(p_leaf)
    ExprPtr p_leaf = make_raw8(1);
    ExprPtr p_inner = make_builtin(BuiltinKind::Evaluate, {make_proto_val(p_leaf)});
    ExprPtr p_outer = make_builtin(BuiltinKind::Evaluate, {make_proto_val(p_inner)});
    ExprPtr depth_root = make_builtin(BuiltinKind::Evaluate, {make_proto_val(p_outer)});

    Opt::InlineOptions d_opts;
    d_opts.max_inline_depth = 1;
    auto d_res = Opt::inline_small_protos(depth_root, d_opts);
    assert(d_res.stats.skipped_by_depth_or_cycle == 1);
    // p_outer was inlined into depth_root, but p_inner was NOT inlined into p_outer (root stays #evaluate).
    const auto* dr_b = std::get_if<BuiltinExpr>(&d_res.root->node);
    assert(dr_b && dr_b->kind == BuiltinKind::Evaluate);

    // Budget guard: 5 call sites of a 3-node proto, budget = 6 -> only 2 inlined.
    ExprPtr tiny = make_expr<SequenceExpr>(std::vector<ExprPtr>{make_raw8(1), make_raw8(2)});
    std::vector<ExprPtr> calls;
    for (int i = 0; i < 5; ++i) {
        calls.push_back(make_builtin(BuiltinKind::Evaluate, {make_proto_val(tiny)}));
    }
    Opt::InlineOptions b_opts;
    b_opts.max_added_nodes = 6;
    auto b_res = Opt::inline_small_protos(make_expr<SequenceExpr>(std::move(calls)), b_opts);
    assert(b_res.stats.inlined_eval_sites == 2);
    assert(b_res.stats.skipped_by_budget == 3);
}

void test_interpreter_semantic_equivalence() {
    // Shared helper: #bind(x, #allocate_val(raw8(10), raw1(0))) ; #deref(#field(#this, x))
    ExprPtr helper = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_builtin(BuiltinKind::Bind, {
            make_symbol_expr("x"),
            make_builtin(BuiltinKind::AllocateVal, {make_raw8(12345), make_raw1(0)}),
        }),
        make_builtin(BuiltinKind::Deref, {
            make_builtin(BuiltinKind::Field, {make_builtin(BuiltinKind::This), make_symbol_expr("x")}),
        }),
    });

    // Two blocks each calling `#evaluate(helper)` and returning its result via `#break`.
    auto make_blk_call = [&]() {
        ExprPtr body = make_builtin(BuiltinKind::Break, {
            make_builtin(BuiltinKind::Evaluate, {make_proto_val(helper)}),
        });
        return make_builtin(BuiltinKind::Deref, {
            make_builtin(BuiltinKind::Block, {make_proto_val(body), make_raw1(0)}),
        });
    };

    ExprPtr prog = make_expr<SequenceExpr>(std::vector<ExprPtr>{make_blk_call(), make_blk_call()});
    auto inl = Opt::inline_small_protos(prog);
    assert(inl.stats.inlined_eval_sites == 2);

    auto run_eval = [](const ExprPtr& ast) -> uint64_t {
        Runtime::RuntimeContext rt;
        Eval::Evaluator ev(rt);
        Runtime::Value v = ev.run(ast);
        return rt.as<uint64_t>(v);
    };

    assert(run_eval(prog) == 12345);
    assert(run_eval(inl.root) == 12345);
}

void test_clone_shared_block_protos() {
    // Shared `#block(AstProtoVal, ...)` body gets cloned into distinct ExprId/ProtoId per call site,
    // while single-use `#block` is left untouched and a second pass converges immediately (0 clones).
    ExprPtr shared_body = make_builtin(BuiltinKind::Break, {TestHelpers::make_deref_field("x")});
    ExprPtr shared_proto = make_proto_val(shared_body);
    ExprPtr unique_body = make_builtin(BuiltinKind::Break, {make_raw8(7)});

    ExprPtr b1 = make_builtin(BuiltinKind::Block, {
        shared_proto, make_raw1(0), make_symbol_expr("x"), make_raw8(10), make_raw1(0),
    });
    ExprPtr b2 = make_builtin(BuiltinKind::Block, {
        shared_proto, make_raw1(0), make_symbol_expr("x"), make_raw8(20), make_raw1(0),
    });
    ExprPtr b3 = make_builtin(BuiltinKind::Block, {make_proto_val(unique_body), make_raw1(0)});

    ExprPtr prog = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_builtin(BuiltinKind::Deref, {b1}),
        make_builtin(BuiltinKind::Deref, {b2}),
        make_builtin(BuiltinKind::Deref, {b3}),
    });

    auto r1 = Opt::inline_small_protos(prog);
    assert(r1.stats.cloned_block_sites == 2);

    const auto& seq = std::get<SequenceExpr>(r1.root->node);
    const auto& blk1 = std::get<BuiltinExpr>(std::get<BuiltinExpr>(seq.items[0]->node).args[0]->node);
    const auto& blk2 = std::get<BuiltinExpr>(std::get<BuiltinExpr>(seq.items[1]->node).args[0]->node);
    const auto& blk3 = std::get<BuiltinExpr>(std::get<BuiltinExpr>(seq.items[2]->node).args[0]->node);
    const auto& p1 = std::get<AstProtoVal>(std::get<ValueExpr>(blk1.args[0]->node).value.data).ast;
    const auto& p2 = std::get<AstProtoVal>(std::get<ValueExpr>(blk2.args[0]->node).value.data).ast;
    const auto& p3 = std::get<AstProtoVal>(std::get<ValueExpr>(blk3.args[0]->node).value.data).ast;
    assert(p1.get() != p2.get());
    assert(p3.get() == unique_body.get());

    auto idx = Analysis::AstIndex::build(r1.root);
    assert(*idx->ast_proto_id(p1.get()) != *idx->ast_proto_id(p2.get()));

    // Fixed-point check: second pass does not re-clone unshared blocks.
    auto r2 = Opt::inline_small_protos(r1.root);
    assert(r2.stats.cloned_block_sites == 0);

    // Semantic equivalence in Evaluator.
    auto run_eval = [](const ExprPtr& ast) -> uint64_t {
        Runtime::RuntimeContext rt;
        Eval::Evaluator ev(rt);
        return rt.as<uint64_t>(ev.run(ast));
    };
    assert(run_eval(prog) == 7);
    assert(run_eval(r1.root) == 7);
}

} // namespace

int main() {
    test_inline_shared_eval_and_distinct_ids();
    test_size_budget_depth_and_struct_env_sharing();
    test_interpreter_semantic_equivalence();
    test_clone_shared_block_protos();
    std::cout << "test_ast_inline: ALL PASSED\n";
    return 0;
}
