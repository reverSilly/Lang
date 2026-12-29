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
    assert(pe.changed && pe.stats.inlined_calls == 2);
    assert(run(root) == 42 && run(pe.root) == 42);

    const auto& items = std::get<SequenceExpr>(pe.root->node).items;
    assert(items.size() == 4);
    auto idx = Analysis::AstIndex::build(pe.root);
    auto first = items[1], second = items[3];
    // Each call owns its executable nodes, including the zero-argument #this.
    for (auto kind : {BuiltinKind::Write, BuiltinKind::Field, BuiltinKind::This}) {
        assert(first != second);
        auto a = idx->expr_id(first.get()), b = idx->expr_id(second.get());
        assert(a && b && *a != *b);
        const auto& lhs = std::get<BuiltinExpr>(first->node);
        const auto& rhs = std::get<BuiltinExpr>(second->node);
        assert(lhs.kind == kind && rhs.kind == kind);
        if (kind == BuiltinKind::This) break;
        first = lhs.args.at(0);
        second = rhs.args.at(0);
    }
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
    assert(pe.stats.inlined_calls == 2 && pe.stats.budget_rejections == 0);
    const auto& items = std::get<SequenceExpr>(pe.root->node).items;
    assert(items.size() == 3);
    auto idx = Analysis::AstIndex::build(pe.root);
    for (auto i : {1, 2}) {
        const auto& result = std::get<SequenceExpr>(items[i]->node).items.back();
        const auto& value = std::get<ValueExpr>(result->node).value;
        const auto& field = std::get<StructVal>(value.data).fields.at(0);
        const auto& proto = std::get<AstProtoVal>(field.value.data);
        assert(proto.ast == nested && idx->ast_proto_id(proto.ast.get()));
    }
    assert(run(root) == 7 && run(pe.root) == 7);
}

void test_pe_budgets() {
    auto body = write_x(12345);
    auto root = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_bind("x", make_raw8(0), 1), call(body), write_x(0), call(body)});
    assert(run(root) == 12345);
    // One copy of #write(#field(#this, x), value) costs three executable nodes.
    for (auto budget : {Opt::PeOptions{.max_residual_nodes = 3},
                        Opt::PeOptions{.max_specializations_per_proto = 1}}) {
        auto pe = Opt::partial_eval(root, {}, budget);
        assert(pe.stats.inlined_calls == 1 && pe.stats.budget_rejections == 1);
        assert(pe.stats.cloned_nodes == 3 && run(pe.root) == 12345);
    }
    auto aborted = Opt::partial_eval(root, {}, {.max_eval_steps = 1});
    assert(aborted.stats.eval_budget_exhausted && !aborted.changed && aborted.root == root);

    Opt::ConstPropOptions off;
    off.enabled = false;
    auto disabled = Opt::partial_eval(root, off);
    assert(disabled.root == root && !disabled.changed && disabled.stats.inlined_calls == 0);
}

} // namespace

int main() {
    test_shared_effectful_calls();
    test_nested_proto_boundary();
    test_pe_budgets();
    std::cout << "test_ast_inline: ALL PASSED\n";
    return 0;
}
