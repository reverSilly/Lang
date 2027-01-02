#include "../analysis/AstIndex.h"
#include "../ast/Ast.h"
#include "../eval/Evaluator.h"
#include "../opt/AstConstProp.h"
#include "../runtime/Runtime.h"
#include "TestHelpers.h"

#include <cassert>
#include <cstdint>
#include <iostream>
#include <utility>
#include <vector>

using namespace reverSilly::Lang;
using namespace reverSilly::Lang::Ast;

namespace {
using namespace TestHelpers;

ExprPtr call(const ExprPtr& body) {
    auto desc = make_expr<ValueExpr>(AstValue(AstProtoVal{body}));
    auto proto = make_expr<BuiltinExpr>(BuiltinKind::Proto, std::vector<ExprPtr>{desc});
    return make_expr<BuiltinExpr>(BuiltinKind::Evaluate, std::vector<ExprPtr>{proto});
}

ExprPtr write_x(uint64_t value) {
    return make_expr<BuiltinExpr>(BuiltinKind::Write,
        std::vector<ExprPtr>{make_this_field("x"), make_raw8(value)});
}

uint64_t run(const ExprPtr& root) {
    Runtime::RuntimeContext rt;
    Eval::Evaluator ev(rt);
    // Observe the mutation outside PE so a folded final read cannot hide a lost write.
    auto probe = make_expr<SequenceExpr>(std::vector<ExprPtr>{root, make_deref_field("x")});
    return rt.as<uint64_t>(ev.run(probe));
}

void test_shared_effectful_calls() {
    auto body = write_x(42);
    auto root = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_bind("x", make_raw8(0), 1), call(body), write_x(0), call(body)});
    auto pe = Opt::partial_eval(root);
    assert(pe.changed && run(root) == 42 && run(pe.root) == 42);

    const auto& items = std::get<SequenceExpr>(pe.root->node).items;
    assert(items.size() == 4);
    auto idx = Analysis::AstIndex::build(pe.root);
    // Shared effectful calls must not alias their residual expression nodes.
    auto a = idx->expr_id(items[1].get()), b = idx->expr_id(items[3].get());
    assert(items[1] != items[3] && a && b && *a != *b);
}

void test_nested_proto_boundary() {
    // A prototype stored as data is not part of the executable clone budget.
    auto nested = make_expr<SequenceExpr>(std::vector<ExprPtr>(100, write_x(99)));
    StructVal env;
    env.size = 8;
    env.align = 8;
    env.fields.push_back(AstStructField{"nested", 0, AstValue(AstProtoVal{nested}), 0});
    auto body = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        write_x(7), make_expr<ValueExpr>(AstValue(std::move(env)))});
    auto root = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_bind("x", make_raw8(0), 1), call(body), call(body)});
    auto pe = Opt::partial_eval(root, {}, {.max_residual_nodes = 8});
    assert(pe.stats.budget_rejections == 0);
    assert(run(root) == 7 && run(pe.root) == 7);
    const auto& items = std::get<SequenceExpr>(pe.root->node).items;
    assert(items.size() == 3);
    for (auto i : {1, 2}) {
        const auto& result = std::get<SequenceExpr>(items[i]->node).items.back();
        const auto& value = std::get<ValueExpr>(result->node).value;
        const auto& field = std::get<StructVal>(value.data).fields.at(0);
        assert(std::get<AstProtoVal>(field.value.data).ast == nested);
    }
}

void test_pe_budgets() {
    auto body = write_x(12345);
    auto root = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_bind("x", make_raw8(0), 1), call(body), write_x(0), call(body)});
    assert(run(root) == 12345);
    for (auto budget : {Opt::PeOptions{.max_residual_nodes = 3},
                        Opt::PeOptions{.max_specializations_per_proto = 1}}) {
        auto pe = Opt::partial_eval(root, {}, budget);
        assert(pe.stats.budget_rejections >= 1 && run(pe.root) == 12345);
    }
    auto aborted = Opt::partial_eval(root, {}, {.max_eval_steps = 1});
    assert(aborted.stats.eval_budget_exhausted && !aborted.changed && aborted.root == root);

    Opt::ConstPropOptions off;
    off.enabled = false;
    auto disabled = Opt::partial_eval(root, off);
    assert(disabled.root == root && !disabled.changed);
}

void test_bounded_reentrant_shared_wrapper() {
    // Mimics p_raii_apply_body: two distinct functions share one wrapper AST across nested #block frames.
    auto call_in_block = [](const ExprPtr& body, const ExprPtr& fn_expr, const ExprPtr& dst_expr) {
        auto proto = make_expr<BuiltinExpr>(BuiltinKind::Proto,
            std::vector<ExprPtr>{make_expr<ValueExpr>(AstValue(AstProtoVal{body}))});
        return make_expr<BuiltinExpr>(BuiltinKind::Block, std::vector<ExprPtr>{
            proto, make_raw1(0),
            make_symbol_expr("fn"), fn_expr, make_raw1(0),
            make_symbol_expr("dst"), dst_expr, make_raw1(0),
        });
    };

    auto eval_expr_proto = [](const ExprPtr& proto_desc_expr) {
        auto proto = make_expr<BuiltinExpr>(BuiltinKind::Proto, std::vector<ExprPtr>{proto_desc_expr});
        return make_expr<BuiltinExpr>(BuiltinKind::Evaluate, std::vector<ExprPtr>{proto});
    };

    auto wrapper = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_bind("saved", make_deref_field("fn"), 0),
        make_break(eval_expr_proto(make_deref_field("saved"))),
    });
    auto inner = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_expr<BuiltinExpr>(BuiltinKind::Write,
            std::vector<ExprPtr>{make_deref_field("dst"), make_raw8(99)}),
        make_raw8(99),
    });
    auto outer = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_bind("inner_fn", make_expr<ValueExpr>(AstValue(AstProtoVal{inner})), 0),
        call_in_block(call(wrapper), make_deref_field("inner_fn"), make_deref_field("dst")),
    });
    auto root = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_bind("x", make_raw8(0), 1),
        make_bind("outer_fn", make_expr<ValueExpr>(AstValue(AstProtoVal{outer})), 0),
        call_in_block(call(wrapper), make_deref_field("outer_fn"), make_this_field("x")),
    });

    auto pe = Opt::partial_eval(root);
    assert(pe.changed);
    assert(pe.stats.inlined_calls >= 2);
    assert(run(root) == 99 && run(pe.root) == 99);
}

void test_cross_frame_lookup_folding() {
    auto this_expr = [] { return make_expr<BuiltinExpr>(BuiltinKind::This, std::vector<ExprPtr>{}); };
    auto field_of = [](ExprPtr base, const char* name) {
        return make_expr<BuiltinExpr>(BuiltinKind::Field, std::vector<ExprPtr>{std::move(base), make_symbol_expr(name)});
    };
    auto deref_of = [](ExprPtr ptr) {
        return make_expr<BuiltinExpr>(BuiltinKind::Deref, std::vector<ExprPtr>{std::move(ptr)});
    };
    auto block_of = [](ExprPtr body, std::vector<ExprPtr> seeds) {
        auto proto = make_expr<BuiltinExpr>(BuiltinKind::Proto,
            std::vector<ExprPtr>{make_expr<ValueExpr>(AstValue(AstProtoVal{std::move(body)}))});
        std::vector<ExprPtr> args;
        args.push_back(std::move(proto));
        args.push_back(make_raw1(0));
        for (auto& s : seeds) args.push_back(std::move(s));
        return make_expr<BuiltinExpr>(BuiltinKind::Block, std::move(args));
    };

    // 3-hop upward lookup (lookup -> inner -> mid -> root) returning pointer to outer `target` slot.
    auto lookup_3hop = make_break(field_of(
        deref_of(field_of(deref_of(field_of(deref_of(field_of(this_expr(), "__parent")), "__parent")), "__parent")),
        "target"));
    auto inner_body = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_bind("p", deref_of(block_of(lookup_3hop, {make_symbol_expr("__parent"), this_expr(), make_raw1(0)})), 0),
        make_expr<BuiltinExpr>(BuiltinKind::Write, std::vector<ExprPtr>{deref_of(make_this_field("p")), make_raw8(77)}),
        make_break(make_raw8(0)),
    });
    auto mid_body = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_bind("inner", block_of(inner_body, {make_symbol_expr("__parent"), this_expr(), make_raw1(0)}), 0),
        make_break(make_raw8(0)),
    });
    // Allocate `after` in the outer frame *after* the nested block to exercise late frame growth.
    auto root = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_bind("target", make_raw8(0), 1),
        make_bind("mid", block_of(mid_body, {make_symbol_expr("__parent"), this_expr(), make_raw1(0)}), 0),
        make_bind("after", make_raw8(1), 0),
        make_expr<BuiltinExpr>(BuiltinKind::Write, std::vector<ExprPtr>{
            make_this_field("x"),
            deref_of(make_this_field("target")),
        }),
    });
    auto wrapped = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_bind("x", make_raw8(0), 1),
        root,
    });

    auto pe = Opt::partial_eval(wrapped);
    assert(pe.changed);
    assert(run(wrapped) == 77 && run(pe.root) == 77);
    // The lookup #block inside `inner` should fold into `#field(#deref(#field(#this, __parent)), target)`.
    // Only the `mid` and `inner` #blocks remain (2 total, down from 3).
    auto count_blocks = [](const auto& self, const ExprPtr& e) -> size_t {
        if (!e) return 0;
        size_t n = 0;
        if (const auto* b = std::get_if<BuiltinExpr>(&e->node)) {
            if (b->kind == BuiltinKind::Block) ++n;
            for (const auto& arg : b->args) n += self(self, arg);
        } else if (const auto* s = std::get_if<SequenceExpr>(&e->node)) {
            for (const auto& item : s->items) n += self(self, item);
        } else if (const auto* v = std::get_if<ValueExpr>(&e->node)) {
            if (const auto* ap = std::get_if<AstProtoVal>(&v->value.data); ap && ap->ast) {
                n += self(self, ap->ast);
            }
        }
        return n;
    };
    assert(count_blocks(count_blocks, wrapped) == 3);
    assert(count_blocks(count_blocks, pe.root) == 2);
}

} // namespace

int main() {
    test_shared_effectful_calls();
    test_nested_proto_boundary();
    test_pe_budgets();
    test_bounded_reentrant_shared_wrapper();
    test_cross_frame_lookup_folding();
    std::cout << "test_partial_eval: ALL PASSED\n";
    return 0;
}
