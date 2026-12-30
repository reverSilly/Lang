#include "../ast/Ast.h"
#include "../eval/Evaluator.h"
#include "../opt/AstConstProp.h"
#include "../opt/AstConstPropInternal.h"
#include "../runtime/Runtime.h"
#include "TestHelpers.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <unordered_set>
#include <vector>

using namespace reverSilly::Lang;
using namespace reverSilly::Lang::Ast;
using namespace reverSilly::Lang::TestHelpers;

namespace {

ExprPtr B(BuiltinKind k, std::vector<ExprPtr> a = {}) { return make_expr<BuiltinExpr>(k, std::move(a)); }
ExprPtr S(std::vector<ExprPtr> items) { return make_expr<SequenceExpr>(std::move(items)); }
ExprPtr P(ExprPtr body) { return B(BuiltinKind::Proto, {make_expr<ValueExpr>(AstValue(AstProtoVal{std::move(body)}))}); }
ExprPtr I(AstIntrinsicSpec spec) { return B(BuiltinKind::Evaluate, {B(BuiltinKind::Proto, {make_expr<ValueExpr>(AstValue(IntrinsicVal{std::move(spec)}))})}); }
ExprPtr Bytes(std::string_view sv) { return make_expr<ValueExpr>(AstValue(RawBytes{1, {sv.begin(), sv.end()}})); }
ExprPtr RunBlk(std::vector<ExprPtr> items) { return make_deref(make_block(S(std::move(items)))); }
ExprPtr DynCond() { return B(BuiltinKind::Destroy, {B(BuiltinKind::Caller)}); }

struct Snap {
    uint64_t size = 0;
    std::vector<std::string> fields;
    std::vector<uint8_t> bytes;
    bool operator==(const Snap&) const = default;
    uint64_t u64() const { assert(bytes.size() == 8); uint64_t v = 0; std::memcpy(&v, bytes.data(), 8); return v; }
};

Snap eval_snap(const ExprPtr& ast) {
    Runtime::RuntimeContext rt;
    Runtime::Value val = Eval::Evaluator(rt).run(ast);
    const auto* sl = val.shape();
    assert(sl);
    Snap s{sl->size, {}, {}};
    for (uint32_t i = 0; i < sl->fields.count; ++i) s.fields.emplace_back(rt.symbols.name(sl->fields.entries_begin()[i].sym));
    if (sl->size > 0 && val.ptr) s.bytes.assign(val.ptr, val.ptr + sl->size);
    return s;
}

void collect_ptrs(const Expr* e, std::unordered_set<const Expr*>& out);
void collect_val_ptrs(const AstValue& av, std::unordered_set<const Expr*>& out) {
    if (const auto* ap = std::get_if<AstProtoVal>(&av.data)) { if (ap->ast) collect_ptrs(ap->ast.get(), out); }
    else if (const auto* sv = std::get_if<StructVal>(&av.data)) { for (const auto& f : sv->fields) collect_val_ptrs(f.value, out); }
}
void collect_ptrs(const Expr* e, std::unordered_set<const Expr*>& out) {
    if (!e || !out.insert(e).second) return;
    if (const auto* ve = std::get_if<ValueExpr>(&e->node)) collect_val_ptrs(ve->value, out);
    else if (const auto* sq = std::get_if<SequenceExpr>(&e->node)) { for (const auto& x : sq->items) collect_ptrs(x.get(), out); }
    else if (const auto* b = std::get_if<BuiltinExpr>(&e->node)) { for (const auto& x : b->args) collect_ptrs(x.get(), out); }
}

void assert_analysis_valid(const ExprPtr& root, const Opt::ConstPropAnalysis& an) {
    assert(an.analyzed_root == root.get());
    std::unordered_set<const Expr*> live;
    collect_ptrs(root.get(), live);
    for (const auto& [ptr, _] : an.exprs) assert(live.contains(ptr));
}

Opt::ConstPropResult check_equiv(const ExprPtr& root, uint64_t expected_u64, Opt::ConstPropOptions opts = {}) {
    Snap before = eval_snap(root);
    assert(before.u64() == expected_u64);
    auto an = Opt::analyze_ast(root, opts);
    assert_analysis_valid(root, an);
    auto pe = Opt::partial_eval(root, opts);
    assert(eval_snap(pe.root) == before);
    auto res = Opt::const_propagation(root, opts);
    assert(eval_snap(res.root) == before);
    return res;
}

// 1. All 6 Intrinsic classes + eval(ast) == eval(opt(ast))
void test_intrinsics() {
    auto root = RunBlk({
        make_bind("lhs", make_raw8(40)),
        make_bind("rhs", make_raw8(2)),
        make_bind("sum", I(AstIntBinOp{IntBinKind::Add, 8, "lhs", "rhs"})),
        make_bind("lt",  I(AstCmpOp{CmpKind::SLt, 8, "lhs", "rhs"})),
        make_bind("b",   I(AstCastOp{CastKind::Trunc, 8, 1, "lhs"})),
        make_bind("nb",  I(AstIntUnaryOp{IntUnaryKind::BitNot, 1, "b"})),
        make_break(make_deref_field("sum")),
    });
    auto res = check_equiv(root, 42);
    assert(res.changed && res.stats.intrinsic_evals >= 4 && res.stats.folded_constants >= 1);

    auto sym_root = RunBlk({
        make_bind("lhs", Bytes("hel")),
        make_bind("rhs", Bytes("lo")),
        make_bind("bytes", I(AstRuntimeOp{RuntimeIntrinsicKind::BytesConcat})),
        make_bind("sym",   I(AstRuntimeOp{RuntimeIntrinsicKind::SymbolInternBytes})),
        make_break(I(AstRuntimeOp{RuntimeIntrinsicKind::SymbolByteLen})),
    });
    assert(check_equiv(sym_root, 5).changed);
}

// 2. #block fallthrough closure order via SlotEntry::alloc_seq (with #drop + re-alloc)
void test_block_alloc_seq_order() {
    auto root = RunBlk({
        make_bind("a", make_raw8(1)), make_bind("b", make_raw8(2)), make_bind("c", make_raw8(3)),
        B(BuiltinKind::Drop, {make_this_field("a")}),
        make_bind("d", make_raw8(4)),
        make_raw1(0),
    });
    Snap before = eval_snap(root);
    assert(before.fields == (std::vector<std::string>{"b", "c", "d"}));
    auto an = Opt::analyze_ast(root);
    assert_analysis_valid(root, an);
    auto rw = Opt::rewrite_ast(root, an);
    assert(eval_snap(rw.root) == before);
    auto* ei = an.info(root.get());
    assert(ei && ei->value.is_const());
    const auto* sl = ei->value.shape_layout(an.rt->shapes);
    assert(sl && sl->fields.count == 3);
    assert(an.rt->symbols.name(sl->fields.entries_begin()[0].sym) == "b");
    assert(an.rt->symbols.name(sl->fields.entries_begin()[1].sym) == "c");
    assert(an.rt->symbols.name(sl->fields.entries_begin()[2].sym) == "d");
}

// 3. 0B ZST preserves distinct ShapeLayout* (never collapsed to unit_shape)
void test_zst_shape_preserved() {
    auto unit_v = make_expr<ValueExpr>(AstValue(RawBytes{1, {}}));
    auto tag_blk = RunBlk({make_bind("__my_tag", unit_v), unit_v});
    assert(eval_snap(tag_blk).size == 0);
    auto sh_expr = B(BuiltinKind::Shape, {tag_blk});
    auto an = Opt::analyze_ast(sh_expr);
    auto* ei = an.info(sh_expr.get());
    assert(ei && ei->value.is_const());
    Runtime::PointerLayout p{};
    std::memcpy(&p, std::get<Runtime::Value>(ei->value.data).ptr, sizeof(p));
    assert(an.rt->shapes.is_valid_shape_ptr(p) && p.addr != an.rt->shapes.unit_shape);
    const auto* sl = reinterpret_cast<const Runtime::ShapeLayout*>(p.addr);
    assert(sl->size == 0 && sl->fields.count == 1 && an.rt->symbols.name(sl->fields.entries_begin()[0].sym) == "__my_tag");
}

// 4. Constant #branch pruning, impure cond/arm guards, validation guard, and Diverged join
void test_online_specialization() {
    auto branch = B(BuiltinKind::Branch, {make_deref_field("flag"), P(make_raw8(100)), P(make_raw8(200))});
    auto write = B(BuiltinKind::Write, {make_deref_field("dst"), branch});
    auto shared = P(S({write, make_break(make_raw8(0))}));
    auto call = [&](uint8_t flag, const char* dst) {
        return B(BuiltinKind::Block, {shared, make_raw1(0),
            make_symbol_expr("flag"), make_raw1(flag), make_raw1(0),
            make_symbol_expr("dst"), make_this_field(dst), make_raw1(0)});
    };
    auto first = call(1, "p"), second = call(0, "q");
    auto root = S({make_bind("p", make_raw8(0), 1), make_bind("q", make_raw8(0), 1), first, second});
    auto pe = Opt::partial_eval(root);
    assert(pe.stats.specialized_blocks == 2);
    const auto& items = std::get<SequenceExpr>(pe.root->node).items;
    std::unordered_set<const Expr*> seen;
    for (size_t i : {2, 3}) {
        auto dst = make_deref_field(i == 2 ? "p" : "q");
        assert(eval_snap(S({root, dst})).u64() == (i == 2 ? 100 : 200));
        assert(eval_snap(S({pe.root, dst})) == eval_snap(S({root, dst})));
        std::unordered_set<const Expr*> nodes;
        collect_ptrs(items[i].get(), nodes);
        size_t writes = 0;
        for (auto* node : nodes) {
            if (std::holds_alternative<ValueExpr>(node->node)) continue;
            assert(seen.insert(node).second);
            if (const auto* b = std::get_if<BuiltinExpr>(&node->node)) {
                assert(b->kind != BuiltinKind::Branch);
                if (b->kind == BuiltinKind::Write) ++writes;
            }
        }
        assert(writes == 1 && !nodes.contains(write.get()));
    }
    auto limited = Opt::partial_eval(root, {}, {.max_specializations_per_proto = 1});
    assert(std::get<SequenceExpr>(limited.root->node).items[3] == second);
    assert(Opt::partial_eval(root, {}, {.max_residual_nodes = 0}).root == root);
    auto aborted = Opt::partial_eval(root, {}, {.max_eval_steps = pe.stats.visited_exprs - 1});
    assert(aborted.stats.eval_budget_exhausted && aborted.root == root && !aborted.changed);
    auto direct = B(BuiltinKind::Evaluate, {P(B(BuiltinKind::Write, {make_this_field("x"), make_raw8(9)}))});
    auto program = S({make_bind("x", make_raw8(0), 1), direct, make_deref_field("x")});
    auto inlined = Opt::partial_eval(program);
    assert(inlined.stats.inlined_calls == 1 && eval_snap(inlined.root) == eval_snap(program));
}

void test_branch_pruning_and_guards() {
    auto shared = P(B(BuiltinKind::Branch, {
        make_deref_field("flag"), P(make_raw8(11)), P(make_raw8(22))}));
    auto call = B(BuiltinKind::Evaluate, {shared});
    for (bool first : {true, false}) {
        check_equiv(S({
            make_bind("flag", make_raw1(1), 1),
            make_bind("first", call),
            B(BuiltinKind::Write, {make_this_field("flag"), make_raw1(0)}),
            make_bind("second", call),
            make_deref_field(first ? "first" : "second"),
        }), first ? 11 : 22);
    }

    // 4a. Pure branch folds to ValueExpr(42)
    auto br_pure = B(BuiltinKind::Branch, {make_raw1(1), P(make_raw8(42)), P(make_raw8(99))});
    auto local = Opt::partial_eval(S({make_raw1(0), br_pure}));
    assert(local.changed && std::holds_alternative<ValueExpr>(local.root->node));
    assert(eval_snap(local.root).u64() == 42);
    auto exit = S({make_raw1(0), make_break(make_raw8(7)), br_pure});
    auto r_exit = Opt::partial_eval(exit);
    assert(r_exit.changed);
    const auto* exit_b = std::get_if<BuiltinExpr>(&r_exit.root->node);
    assert(exit_b && exit_b->kind == BuiltinKind::Break);
    auto r_pure = check_equiv(br_pure, 42);
    assert(std::holds_alternative<ValueExpr>(r_pure.root->node));

    // 4b. Impure cond preserved
    auto imp_cond = S({B(BuiltinKind::Write, {make_this_field("x"), make_raw8(77)}), make_raw1(1)});
    check_equiv(RunBlk({
        make_bind("x", make_raw8(10), 1),
        B(BuiltinKind::Branch, {imp_cond, P(make_deref_field("x")), P(make_raw8(0))}),
        make_break(make_deref_field("x")),
    }), 77);

    // 4c. Impure dead arm preserved
    auto imp_else = S({B(BuiltinKind::Write, {make_this_field("x"), make_raw8(99)}), P(make_raw8(0))});
    check_equiv(RunBlk({
        make_bind("x", make_raw8(1), 1),
        B(BuiltinKind::Branch, {make_raw1(1), P(make_raw8(42)), imp_else}),
        make_break(make_deref_field("x")),
    }), 99);

    // 4d. Both arms impure -> keeps #branch
    auto imp_then = S({B(BuiltinKind::Write, {make_this_field("x"), make_raw8(10)}), P(make_deref_field("x"))});
    auto imp_else2 = S({B(BuiltinKind::Write, {make_this_field("x"), make_raw8(20)}), P(make_raw8(0))});
    auto r_both = check_equiv(RunBlk({
        make_bind("x", make_raw8(1), 1),
        make_break(B(BuiltinKind::Branch, {make_raw1(1), imp_then, imp_else2})),
    }), 20);
    assert(r_both.stats.folded_branches == 0);

    // 4e. Dead arm not Prototype -> preserves runtime validation trap
    auto bad_dead = B(BuiltinKind::Branch, {make_raw1(1), P(make_raw8(42)), make_raw8(99)});
    Opt::ConstPropOptions keep_trap;
    keep_trap.trap_policy = Opt::TrapPolicy::PreserveRuntimeTrap;
    auto bad_pe = Opt::partial_eval(bad_dead, keep_trap);
    assert(bad_pe.root == bad_dead);
    expect_throws([&] { eval_snap(bad_pe.root); }, "PE dead arm trap");
    auto r_bad = Opt::const_propagation(bad_dead, keep_trap);
    assert(r_bad.stats.folded_branches == 0);
    expect_throws([&] { eval_snap(r_bad.root); }, "bad dead arm trap");

    // 4f. Dynamic branch with trapping else arm: ok ⊔ Bottom == ok (silent assertion idiom)
    auto assert_br = B(BuiltinKind::Branch, {DynCond(), P(make_raw8(123)), P(make_deref(make_this_field("missing")))});
    auto r_div = Opt::analyze_ast(assert_br);
    auto* ei = r_div.info(assert_br.get());
    assert(ei && ei->value.is_const() && r_div.diagnostics.empty());
    uint64_t v = 0; std::memcpy(&v, std::get<Runtime::Value>(ei->value.data).ptr, 8);
    assert(v == 123);
}

// 5. #evaluate target constantization + self-recursion pre-degradation & cycle guard
void test_eval_target_and_self_recursion() {
    auto fn_body = B(BuiltinKind::Write, {make_this_field("x"), make_raw8(55)});
    auto r = check_equiv(RunBlk({
        make_bind("x", make_raw8(1), 1),
        make_bind("fn", P(fn_body)),
        B(BuiltinKind::Evaluate, {make_deref_field("fn")}),
        make_break(make_deref_field("x")),
    }), 55);
    assert(r.stats.folded_constants >= 1);
    // Also verify #evaluate target constantization directly without an enclosing foldable #block:
    auto r_tgt = Opt::const_propagation(S({
        make_bind("x", DynCond(), 1),
        make_bind("fn", P(B(BuiltinKind::Write, {make_this_field("x"), make_raw8(1)}))),
        B(BuiltinKind::Evaluate, {make_deref_field("fn")}),
        make_deref_field("x"),
    }));
    assert(r_tgt.stats.folded_proto_targets >= 1);

    auto loop_body = B(BuiltinKind::Branch, {
        DynCond(),
        P(S({B(BuiltinKind::Write, {make_this_field("cnt"), make_raw8(2)}), B(BuiltinKind::Evaluate, {make_deref_field("loop")})})),
        P(make_deref_field("cnt")),
    });
    auto rec_root = RunBlk({
        make_bind("cnt", make_raw8(0), 1),
        make_bind("loop", P(loop_body)),
        make_break(B(BuiltinKind::Evaluate, {make_deref_field("loop")})),
    });
    auto rec = Opt::analyze_ast(rec_root);
    auto* ei = rec.info(rec_root.get());
    assert(ei && !ei->value.is_const());
    assert(ei->value.shape_layout(rec.rt->shapes) == reinterpret_cast<const Runtime::ShapeLayout*>(rec.rt->shapes.raw8_shape));
    assert_analysis_valid(rec_root, rec);
}

// 6. Diagnostics, TrapPolicy, and uncalled #new coroutine body coverage
void test_diagnostics_and_trap_policy() {
    auto div0 = RunBlk({
        make_bind("lhs", make_raw8(10)), make_bind("rhs", make_raw8(0)),
        make_break(I(AstIntBinOp{IntBinKind::SDiv, 8, "lhs", "rhs"})),
    });
    Opt::ConstPropOptions o;
    o.trap_policy = Opt::TrapPolicy::PreserveRuntimeTrap;
    assert(Opt::const_propagation(div0, o).diagnostics.empty());
    o.trap_policy = Opt::TrapPolicy::WarnOnGuaranteedTrap;
    auto w = Opt::const_propagation(div0, o);
    assert(w.diagnostics.size() == 1 && w.diagnostics[0].severity == Opt::Diagnostic::Severity::Warning &&
           w.diagnostics[0].kind == Opt::Diagnostic::Kind::DivByZero);
    o.trap_policy = Opt::TrapPolicy::RejectUnconditional;
    auto e = Opt::const_propagation(div0, o);
    assert(e.diagnostics.size() == 1 && e.diagnostics[0].severity == Opt::Diagnostic::Severity::Error);

    // Uncalled #new body runs at branch_depth=1: warns (not Error) on WriteToImmutable
    auto coro = B(BuiltinKind::New, {
        P(S({make_bind("immut", make_raw8(1), 0), B(BuiltinKind::Write, {make_this_field("immut"), make_raw8(2)})})),
        make_raw8(4096), make_raw8(4096),
    });
    auto cr = Opt::const_propagation(coro, o);
    assert(cr.diagnostics.size() == 1 && cr.diagnostics[0].severity == Opt::Diagnostic::Severity::Warning &&
           cr.diagnostics[0].kind == Opt::Diagnostic::Kind::WriteToImmutable);
}

// 7. Sparse ShapedValue known_fields join + FieldMapInsert + #allocate init + shared DAG merge
void test_sparse_join_fieldmap_alloc_and_dag() {
    // 7a. Sparse known_fields join: {a:10, b:1} ⊔ {a:10, b:2} -> .a folds to 10
    auto pair = [](uint64_t a, uint64_t b) { return RunBlk({make_bind("a", make_raw8(a)), make_bind("b", make_raw8(b)), make_raw1(0)}); };
    auto sparse_root = RunBlk({
        make_bind("p", B(BuiltinKind::Branch, {DynCond(), P(pair(10, 1)), P(pair(10, 2))})),
        make_break(make_deref(B(BuiltinKind::Field, {make_this_field("p"), make_symbol_expr("a")}))),
    });
    auto sr = Opt::analyze_ast(sparse_root);
    auto* sei = sr.info(sparse_root.get());
    assert(sei && sei->value.is_const());
    uint64_t sv = 0; std::memcpy(&sv, std::get<Runtime::Value>(sei->value.data).ptr, 8);
    assert(sv == 10);

    // 7b. FieldMapEmpty + FieldMapInsert + seeded #block + FieldMapCount
    auto inner_cnt = B(BuiltinKind::Block, {
        P(make_break(I(AstRuntimeOp{RuntimeIntrinsicKind::FieldMapCount}))),
        make_raw1(0), make_symbol_expr("map"), make_deref_field("map2"), make_raw1(0),
    });
    check_equiv(RunBlk({
        make_bind("map", I(AstRuntimeOp{RuntimeIntrinsicKind::FieldMapEmpty})),
        make_bind("sym", make_symbol_expr("x")),
        make_bind("ptr", B(BuiltinKind::Shape, {make_raw8(0)})),
        make_bind("map2", I(AstRuntimeOp{RuntimeIntrinsicKind::FieldMapInsert})),
        make_break(make_deref(inner_cnt)),
    }), 1);

    // 7c. #allocate first-write to immutable slot succeeds; WriteShapeMismatch diagnoses
    auto r_alloc = check_equiv(RunBlk({
        make_bind("p", B(BuiltinKind::Allocate, {B(BuiltinKind::Shape, {make_raw8(0)}), make_raw1(0)})),
        B(BuiltinKind::Write, {make_deref_field("p"), make_raw8(88)}),
        make_break(make_deref(make_deref_field("p"))),
    }), 88);
    assert(r_alloc.diagnostics.empty());
    auto bad_w = Opt::const_propagation(RunBlk({
        make_bind("x", make_raw8(1), 1),
        B(BuiltinKind::Write, {make_this_field("x"), make_raw1(1)}),
        make_break(make_deref_field("x")),
    }));
    assert(bad_w.diagnostics.size() == 1 && bad_w.diagnostics[0].kind == Opt::Diagnostic::Kind::WriteShapeMismatch);

    // 7d. Shared DAG #branch visited with both cond=1 and cond=0 -> KeepOriginal + enabled=false
    auto shared_br = B(BuiltinKind::Branch, {make_deref_field("f"), P(make_raw8(100)), P(make_raw8(200))});
    auto call = [&](uint8_t flag) {
        return make_deref(B(BuiltinKind::Block, {P(make_break(shared_br)), make_raw1(0), make_symbol_expr("f"), make_raw1(flag), make_raw1(0)}));
    };
    auto dag = RunBlk({make_bind("r1", call(1)), make_bind("r2", call(0)), make_raw1(0)});
    auto dr_an = Opt::analyze_ast(dag);
    assert_analysis_valid(dag, dr_an);
    auto dr = Opt::const_propagation(dag);
    assert(dr.stats.folded_branches == 0 && eval_snap(dr.root) == eval_snap(dag));

    Opt::ConstPropOptions off; off.enabled = false;
    auto off_r = Opt::const_propagation(dag, off);
    assert(off_r.root.get() == dag.get() && !off_r.changed);

    // 7e. SymbolicAddr: #shape(x).addr is SymbolicAddr (never leaks host raw8), yet eq_bytes(8) folds to raw1(1/0)
    auto ptr_addr_read = make_deref(B(BuiltinKind::Field, {make_this_field("s"), make_symbol_expr("addr")}));
    auto host_ptr_ast = RunBlk({
        make_bind("s", B(BuiltinKind::Shape, {make_raw8(0)})),
        make_break(ptr_addr_read),
    });
    auto hpr_ao = Opt::analyze_ast(host_ptr_ast);
    const auto& addr_sum = hpr_ao.exprs.at(ptr_addr_read.get()).value;
    assert(!addr_sum.is_const());
    assert(std::holds_alternative<Opt::SymbolicAddr>(addr_sum.data));
    assert(std::get<Opt::SymbolicAddr>(addr_sum.data).shape == reinterpret_cast<const Runtime::ShapeLayout*>(hpr_ao.rt->shapes.raw8_shape));
    assert(eval_snap(Opt::const_propagation(host_ptr_ast).root).size == 8);

    auto eq_same = RunBlk({
        make_bind("s1", B(BuiltinKind::Shape, {make_raw8(1)})),
        make_bind("s2", B(BuiltinKind::Shape, {make_raw8(2)})),
        make_bind("a", make_deref(B(BuiltinKind::Field, {make_this_field("s1"), make_symbol_expr("addr")}))),
        make_bind("b", make_deref(B(BuiltinKind::Field, {make_this_field("s2"), make_symbol_expr("addr")}))),
        make_break(I(AstCmpOp{CmpKind::EqBytes, 8, "a", "b"})),
    });
    auto eq_same_r = Opt::const_propagation(eq_same);
    assert(eq_same_r.stats.intrinsic_evals >= 1 && eval_snap(eq_same_r.root).bytes == std::vector<uint8_t>{1});

    auto eq_diff = RunBlk({
        make_bind("s1", B(BuiltinKind::Shape, {make_raw8(1)})),
        make_bind("s2", B(BuiltinKind::Shape, {make_raw1(1)})),
        make_bind("a", make_deref(B(BuiltinKind::Field, {make_this_field("s1"), make_symbol_expr("addr")}))),
        make_bind("b", make_deref(B(BuiltinKind::Field, {make_this_field("s2"), make_symbol_expr("addr")}))),
        make_break(I(AstCmpOp{CmpKind::EqBytes, 8, "a", "b"})),
    });
    auto eq_diff_r = Opt::const_propagation(eq_diff);
    assert(eq_diff_r.stats.intrinsic_evals >= 1 && eval_snap(eq_diff_r.root).bytes == std::vector<uint8_t>{0});

    auto eq_nonnull = RunBlk({
        make_bind("s1", B(BuiltinKind::Shape, {make_raw8(1)})),
        make_bind("a", make_deref(B(BuiltinKind::Field, {make_this_field("s1"), make_symbol_expr("addr")}))),
        make_bind("b", make_raw8(0)),
        make_break(I(AstCmpOp{CmpKind::EqBytes, 8, "a", "b"})),
    });
    auto eq_nn_r = Opt::const_propagation(eq_nonnull);
    assert(eq_nn_r.stats.intrinsic_evals >= 1 && eval_snap(eq_nn_r.root).bytes == std::vector<uint8_t>{0});

    // 7f. Large proto is still fully analyzed (never skipped on max_eval_nodes); escaped proto under unknown call does not specialize
    auto shared_body = make_deref_field("v");
    auto shared_proto = P(shared_body);
    auto big_caller = P(S({
        make_bind("v", make_raw8(20)),
        make_raw8(1), make_raw8(2), make_raw8(3), make_raw8(4),
        make_raw8(5), make_raw8(6), make_raw8(7), make_raw8(8),
        make_break(B(BuiltinKind::Evaluate, {shared_proto})),
    }));
    auto shared_prog = RunBlk({
        make_bind("r1", make_deref(B(BuiltinKind::Block, {P(make_break(B(BuiltinKind::Evaluate, {shared_proto}))), make_raw1(0), make_symbol_expr("v"), make_raw8(10), make_raw1(0)}))),
        make_bind("r2", make_deref(B(BuiltinKind::Block, {big_caller, make_raw1(0)}))),
        make_break(make_deref_field("r2")),
    });
    auto shr = Opt::const_propagation(shared_prog);
    auto snap = eval_snap(shr.root);
    assert(snap == eval_snap(shared_prog));
    uint64_t got = 0; std::memcpy(&got, snap.bytes.data(), sizeof(got));
    assert(got == 20);
}

void test_ancestor_clobber_and_coro_soundness() {
    Opt::ConstPropOptions ao;

    // 8a. Unknown proto call inside a child block must clobber ancestor mut & imm slots
    //     (callee may #write mut or #drop imm in ancestor frames via __parent).
    auto read_imm_a = make_deref_field("imm");
    auto read_mut_a = make_deref_field("m");
    auto unk_proto_prog = RunBlk({
        make_bind("imm", make_raw8(42), false),
        make_bind("m", make_raw8(10), true),
        B(BuiltinKind::Block, {P(B(BuiltinKind::Evaluate, {make_deref(B(BuiltinKind::In, {}))})), make_raw1(0)}),
        read_imm_a,
        make_break(read_mut_a),
    });
    auto r_a = Opt::analyze_ast(unk_proto_prog, ao);
    assert(!r_a.exprs.at(read_imm_a.get()).value.is_const());
    assert(!r_a.exprs.at(read_mut_a.get()).value.is_const());

    // 8b. Unknown #block body must clobber parent/ancestor frame slots (including imm via #drop).
    auto read_imm_b = make_deref_field("imm");
    auto read_mut_b = make_deref_field("m");
    auto unk_blk_prog = RunBlk({
        make_bind("imm", make_raw8(7), false),
        make_bind("m", make_raw8(9), true),
        B(BuiltinKind::Block, {make_deref(B(BuiltinKind::In, {})), make_raw1(0)}),
        read_imm_b,
        make_break(read_mut_b),
    });
    auto r_b = Opt::analyze_ast(unk_blk_prog, ao);
    assert(!r_b.exprs.at(read_imm_b.get()).value.is_const());
    assert(!r_b.exprs.at(read_mut_b.get()).value.is_const());

    // 8c. #resume weakens mut slots across coroutines but preserves immutable slots
    //     (Coroutine::drop_in_chain forbids cross-coroutine #drop).
    auto read_imm_c = make_deref_field("imm");
    auto read_mut_c = make_deref_field("m");
    auto resume_prog = RunBlk({
        make_bind("imm", make_raw8(99), false),
        make_bind("m", make_raw8(1), true),
        B(BuiltinKind::Resume, {B(BuiltinKind::Caller, {}), make_raw8(0)}),
        read_mut_c,
        make_break(read_imm_c),
    });
    auto r_c = Opt::analyze_ast(resume_prog, ao);
    assert(!r_c.exprs.at(read_mut_c.get()).value.is_const());
    assert(r_c.exprs.at(read_imm_c.get()).value.is_const());
    auto imm_val = std::get<Runtime::Value>(r_c.exprs.at(read_imm_c.get()).value.data);
    uint64_t got_imm = 0;
    std::memcpy(&got_imm, imm_val.ptr, sizeof(got_imm));
    assert(got_imm == 99);
}


void test_phase1_dynamic_frame_degradation_and_summaries() {
    Opt::ConstPropOptions ao;
    auto as_u64 = [](const Opt::AbstractValue& av) {
        assert(av.is_const());
        uint64_t v = 0; std::memcpy(&v, std::get<Runtime::Value>(av.data).ptr, 8);
        return v;
    };

    // 9a. h_smart_bind indirect #bind + same-name #drop & type-rebind -> static layout + exact closed_src_offsets
    auto blk_sb = make_block(S({
        make_bind("__bv_x", B(BuiltinKind::AllocateVal, {make_raw8(42), make_raw1(0)})),
        B(BuiltinKind::Bind, {make_symbol_expr("x"), make_deref_field("__bv_x")}),
        B(BuiltinKind::Drop, {make_this_field("__bv_x")}),
        make_raw1(0),
    }));
    auto r_sb = Opt::analyze_ast(make_deref(blk_sb), ao);
    const auto& fs_sb = r_sb.exprs.at(blk_sb.get()).frame.value();
    assert(fs_sb.is_static_layout && fs_sb.body_size >= 32 && fs_sb.body_align == 8 && fs_sb.closed_src_offsets == (std::vector<uint64_t>{0}));
    assert(eval_snap(make_deref(blk_sb)).u64() == 42);

    auto blk_rb = make_block(S({make_bind("a", make_raw8(1)), make_bind("b", make_raw8(2)), B(BuiltinKind::Drop, {make_this_field("a")}), make_bind("a", make_raw1(7)), make_raw1(0)}));
    auto r_rb = Opt::analyze_ast(make_deref(blk_rb), ao);
    assert(r_rb.exprs.at(blk_rb.get()).frame.value().is_static_layout && r_rb.exprs.at(blk_rb.get()).frame.value().closed_src_offsets == (std::vector<uint64_t>{8, 16}));
    assert(eval_snap(Opt::const_propagation(make_deref(blk_rb)).root) == eval_snap(make_deref(blk_rb)));

    // 9b. Tail-Reclaim offset reuse: alloc_id catches stale pointer in straight-line code,
    //     while #branch allows differing alloc_id when physical layout matches!
    auto p1a = B(BuiltinKind::AllocateVal, {make_raw8(11), make_raw1(0)}), p2a = B(BuiltinKind::AllocateVal, {make_raw8(22), make_raw1(0)});
    auto fresh_d = make_deref(p2a);
    Opt::ConstPropOptions warn_ao = ao; warn_ao.trap_policy = Opt::TrapPolicy::WarnOnGuaranteedTrap;
    auto r_tr = Opt::analyze_ast(RunBlk({
        B(BuiltinKind::Bind, {make_symbol_expr("p1"), B(BuiltinKind::Allocate, {B(BuiltinKind::Shape, {B(BuiltinKind::This)}), make_raw1(1)})}),
        B(BuiltinKind::Write, {make_this_field("p1"), p1a}),
        B(BuiltinKind::Drop, {make_deref_field("p1")}),
        fresh_d, make_break(make_deref(make_deref_field("p1"))),
    }), warn_ao);
    const auto &s1 = std::get<Opt::SymbolicSlot>(r_tr.exprs.at(p1a.get()).value.data), &s2 = std::get<Opt::SymbolicSlot>(r_tr.exprs.at(p2a.get()).value.data);
    assert(s1.offset == 24 && s2.offset == 24 && s1.alloc_id != s2.alloc_id && as_u64(r_tr.exprs.at(fresh_d.get()).value) == 22);
    assert(!r_tr.diagnostics.empty() && r_tr.diagnostics[0].kind == Opt::Diagnostic::Kind::DerefUninitOrDropped);

    auto read_bx = make_deref_field("x");
    auto blk_br_tr = make_block(S({
        B(BuiltinKind::Branch, {
            DynCond(),
            P(S({make_bind("t", make_raw1(0)), B(BuiltinKind::Drop, {make_this_field("t")}), make_bind("x", make_raw8(10))})),
            P(make_bind("x", make_raw8(10))),
        }),
        make_break(read_bx),
    }));
    auto r_btr = Opt::analyze_ast(make_deref(blk_br_tr), ao);
    assert(r_btr.exprs.at(blk_br_tr.get()).frame.value().is_static_layout && as_u64(r_btr.exprs.at(read_bx.get()).value) == 10);

    // 9c. #write(unknown_ptr): degrades only if is_mut && Uninit exists; all-Live stays static
    auto blk_wu = make_block(S({B(BuiltinKind::Bind, {make_symbol_expr("u"), B(BuiltinKind::Allocate, {B(BuiltinKind::Shape, {make_raw8(0)}), make_raw1(1)})}), B(BuiltinKind::Write, {B(BuiltinKind::In), make_raw8(1)}), make_raw1(0)}));
    assert(!Opt::analyze_ast(make_deref(blk_wu), ao).exprs.at(blk_wu.get()).frame.value().is_static_layout);
    auto read_m = make_deref_field("m");
    auto blk_wl = make_block(S({make_bind("m", make_raw8(10), 1), B(BuiltinKind::Write, {B(BuiltinKind::In), make_raw8(1)}), make_break(read_m)}));
    auto r_wl = Opt::analyze_ast(make_deref(blk_wl), ao);
    assert(r_wl.exprs.at(blk_wl.get()).frame.value().is_static_layout && !r_wl.exprs.at(read_m.get()).value.is_const());

    // 9d. Dynamic #allocate / #bind / #drop preserve local tracked-slot folding
    auto rx = make_deref(B(BuiltinKind::Field, {make_deref_field("ts"), make_symbol_expr("x")})), fy_miss = B(BuiltinKind::Field, {make_deref_field("ts"), make_symbol_expr("y")});
    auto blk_da = make_block(S({B(BuiltinKind::Allocate, {B(BuiltinKind::In), make_raw1(0)}), make_bind("x", make_raw8(99)), make_bind("ts", B(BuiltinKind::This)), make_bind("y", make_raw8(1)), fy_miss, make_break(rx)}));
    auto r_da = Opt::analyze_ast(make_deref(blk_da), ao);
    Runtime::PointerLayout miss_p{}; std::memcpy(&miss_p, std::get<Runtime::Value>(r_da.exprs.at(fy_miss.get()).value.data).ptr, sizeof(miss_p));
    assert(!r_da.exprs.at(blk_da.get()).frame.value().is_static_layout && as_u64(r_da.exprs.at(rx.get()).value) == 99 && miss_p.is_null());

    auto ra_f = make_deref_field("a"), dp_b = make_deref(B(BuiltinKind::AllocateVal, {make_raw8(55), make_raw1(0)}));
    auto blk_db = make_block(S({make_bind("a", make_raw8(10)), B(BuiltinKind::Bind, {make_deref(B(BuiltinKind::In)), B(BuiltinKind::AllocateVal, {make_raw8(1), make_raw1(0)})}), ra_f, make_break(dp_b)}));
    auto r_db = Opt::analyze_ast(make_deref(blk_db), ao);
    assert(!r_db.exprs.at(blk_db.get()).frame.value().is_static_layout && as_u64(r_db.exprs.at(ra_f.get()).value) == 10 && as_u64(r_db.exprs.at(dp_b.get()).value) == 55);

    auto ro_d = make_deref_field("old"), dp_d = make_deref(B(BuiltinKind::AllocateVal, {make_raw8(77), make_raw1(0)}));
    auto blk_dd = make_block(S({make_bind("old", make_raw8(3)), B(BuiltinKind::Drop, {B(BuiltinKind::In)}), ro_d, make_break(dp_d)}));
    auto r_dd = Opt::analyze_ast(make_deref(blk_dd), ao);
    assert(!r_dd.exprs.at(blk_dd.get()).frame.value().is_static_layout && !r_dd.exprs.at(ro_d.get()).value.is_const() && as_u64(r_dd.exprs.at(dp_d.get()).value) == 77);

    // 9e. #this lazy open_shape snapshot immutability + #branch single-arm #break peak_size + ExprInfo::is_pure
    auto th1 = B(BuiltinKind::This), th2 = B(BuiltinKind::This);
    auto fb1 = B(BuiltinKind::Field, {make_deref_field("t1"), make_symbol_expr("b")});
    auto db2 = make_deref(B(BuiltinKind::Field, {make_deref_field("t2"), make_symbol_expr("b")}));
    auto blk_th = make_block(S({make_bind("a", make_raw8(10)), make_bind("t1", th1), make_bind("b", make_raw8(20)), B(BuiltinKind::Drop, {make_this_field("a")}), make_bind("t2", th2), fb1, make_break(db2)}));
    auto r_th = Opt::analyze_ast(make_deref(blk_th), ao);
    const auto &sf1 = std::get<Opt::SymbolicFrame>(r_th.exprs.at(th1.get()).value.data), &sf2 = std::get<Opt::SymbolicFrame>(r_th.exprs.at(th2.get()).value.data);
    const auto *os1 = sf1.intern_open_shape(r_th.rt->shapes), *os2 = sf2.intern_open_shape(r_th.rt->shapes);
    assert(os1 && os2 && os1 != os2 && !os1->fields.find(r_th.rt->symbols.intern("b")) && os2->fields.find(r_th.rt->symbols.intern("b")));
    Runtime::PointerLayout np{}; std::memcpy(&np, std::get<Runtime::Value>(r_th.exprs.at(fb1.get()).value.data).ptr, sizeof(np));
    assert(np.is_null() && as_u64(r_th.exprs.at(db2.get()).value) == 20 && eval_snap(make_deref(blk_th)).u64() == 20);

    auto lit5 = make_raw8(5), imp_a = B(BuiltinKind::AllocateVal, {make_raw8(1), make_raw1(0)});
    auto blk_pk = make_block(S({
        B(BuiltinKind::Branch, {DynCond(), P(S({B(BuiltinKind::AllocateVal, {make_raw8(1), make_raw1(0)}), B(BuiltinKind::AllocateVal, {make_raw8(2), make_raw1(0)}), B(BuiltinKind::AllocateVal, {make_raw8(3), make_raw1(0)}), B(BuiltinKind::AllocateVal, {make_raw8(4), make_raw1(0)}), make_break(lit5)})), P(make_raw1(0))}),
        imp_a, make_break(make_raw8(9)),
    }));
    auto r_pk = Opt::analyze_ast(make_deref(blk_pk), ao);
    assert(r_pk.exprs.at(blk_pk.get()).frame.value().is_static_layout && r_pk.exprs.at(blk_pk.get()).frame.value().body_size >= 32 && r_pk.exprs.at(lit5.get()).is_pure && !r_pk.exprs.at(imp_a.get()).is_pure);

    // 9f. Recursive fixpoint (> kMaxConstUnroll) with local #allocate_val + #drop widens and preserves closed static frame layout
    auto add_op = B(BuiltinKind::Proto, {Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::IntrinsicVal{Ast::AstIntBinOp{Ast::IntBinKind::Add, 8, "a", "step"}}))});
    auto lt_op = B(BuiltinKind::Proto, {Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::IntrinsicVal{Ast::AstCmpOp{Ast::CmpKind::ULt, 8, "a", "lim"}}))});
    auto loop_step = P(B(BuiltinKind::Branch, {
        B(BuiltinKind::Evaluate, {lt_op}),
        P(S({
            make_bind("tmp", make_raw8(99)),
            B(BuiltinKind::Write, {make_this_field("a"), B(BuiltinKind::Evaluate, {add_op})}),
            B(BuiltinKind::Drop, {make_this_field("tmp")}),
            B(BuiltinKind::Evaluate, {make_deref_field("loop")}),
        })),
        P(make_raw1(0)),
    }));
    auto blk_fix = make_block(S({
        make_bind("a", make_raw8(0), true),
        make_bind("step", make_raw8(1)),
        make_bind("lim", make_raw8(100)),
        make_bind("loop", loop_step),
        B(BuiltinKind::Evaluate, {make_deref_field("loop")}),
        make_break(make_deref_field("a")),
    }));
    auto read_i_after = std::get<Ast::BuiltinExpr>(
        std::get<Ast::SequenceExpr>(
            std::get<Ast::AstProtoVal>(std::get<Ast::ValueExpr>(std::get<Ast::BuiltinExpr>(std::get<Ast::BuiltinExpr>(blk_fix->node).args[0]->node).args[0]->node).value.data).ast->node
        ).items.back()->node).args[0];
    auto r_fix = Opt::analyze_ast(make_deref(blk_fix), ao);
    assert(r_fix.exprs.at(blk_fix.get()).frame.value().is_static_layout);
    assert(!r_fix.exprs.at(read_i_after.get()).value.is_const());
    assert(r_fix.exprs.at(read_i_after.get()).value.shape_layout(r_fix.rt->shapes) ==
           reinterpret_cast<const Runtime::ShapeLayout*>(r_fix.rt->shapes.raw8_shape));

    // 9g. Short bounded constant loop (<= kMaxConstUnroll) folds to exact constant
    auto blk_unroll = make_block(S({
        make_bind("a", make_raw8(0), true),
        make_bind("step", make_raw8(1)),
        make_bind("lim", make_raw8(3)),
        make_bind("loop", loop_step),
        B(BuiltinKind::Evaluate, {make_deref_field("loop")}),
        make_break(make_deref_field("a")),
    }));
    auto read_u_after = std::get<Ast::BuiltinExpr>(
        std::get<Ast::SequenceExpr>(
            std::get<Ast::AstProtoVal>(std::get<Ast::ValueExpr>(std::get<Ast::BuiltinExpr>(std::get<Ast::BuiltinExpr>(blk_unroll->node).args[0]->node).args[0]->node).value.data).ast->node
        ).items.back()->node).args[0];
    auto r_unroll = Opt::analyze_ast(make_deref(blk_unroll), ao);
    assert(r_unroll.exprs.at(read_u_after.get()).value.is_const());
    {
        uint64_t v = 0;
        std::memcpy(&v, std::get<Runtime::Value>(r_unroll.exprs.at(read_u_after.get()).value.data).ptr, 8);
        assert(v == 3);
    }

    auto W = [](const char* s) { return make_expr<ValueExpr>(AstValue(SymbolVal{std::string(s)})); };
    // 9h. ShapedValue(pointer_shape) #field probing (z_ptr pattern: missing -> null ptr, present -> non-null shape_ptr)
    auto eq8_op = B(BuiltinKind::Proto, {Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::IntrinsicVal{Ast::AstCmpOp{Ast::CmpKind::EqBytes, 8, "lhs", "rhs"}}))});
    auto zptr_probe = [&](const char* probe_sym) {
        auto mk_zptr = B(BuiltinKind::Block, {
            P(S({make_bind("__ptr_tag", make_deref(make_block(S({}))))})),
            make_raw1(0),
            W("addr"), make_raw8(0), make_raw1(0),
            W("shape_ptr"), make_deref(B(BuiltinKind::Field, {make_this_field("target_s"), W("addr")})), make_raw1(0),
            W("mutability"), make_raw1(0), make_raw1(0),
        });
        auto target_val = make_deref(make_block(S({make_bind("x", make_raw8(7))})));
        return make_deref(make_block(S({
            make_bind("target_s", B(BuiltinKind::Shape, {target_val})),
            make_bind("z_ptr", make_deref(mk_zptr)),
            make_bind("dp", B(BuiltinKind::Field, {make_deref_field("z_ptr"), W(probe_sym)})),
            make_bind("lhs", make_deref(B(BuiltinKind::Field, {make_this_field("dp"), W("shape_ptr")}))),
            make_bind("rhs", make_raw8(0)),
            make_break(B(BuiltinKind::Evaluate, {eq8_op})),
        })));
    };
    auto check_probe = [&](const char* sym, uint8_t expected) {
        auto root = zptr_probe(sym);
        auto r = Opt::analyze_ast(root, ao);
        const auto& av = r.exprs.at(root.get()).value;
        assert(av.is_const());
        assert(std::get<Runtime::Value>(av.data).ptr[0] == expected);
    };
    check_probe("__destroy", 1);
    check_probe("x", 0);
}


// 10. RFC-009: Pointer-Origin Escape Analysis, Multi-Round DCE, and Orthogonal Block/Deref/Move Folding
void test_rfc009_escape_dce_and_block_folding() {
    auto W = [](const char* s) { return make_expr<ValueExpr>(AstValue(SymbolVal{std::string(s)})); };
    auto run_rounds = [](ExprPtr ast, int max_rounds = 4) {
        Opt::ConstPropResult last;
        for (int i = 0; i < max_rounds; ++i) {
            last = Opt::const_propagation(ast);
            ast = last.root;
            if (!last.changed) break;
        }
        return last;
    };

    // 10a. Dead binding + write + drop eliminated across rounds while keeping observable result
    {
        auto prog = S({
            make_bind("dead_x", make_raw8(10), 1),
            B(BuiltinKind::Write, {make_this_field("dead_x"), make_raw8(20)}),
            B(BuiltinKind::Drop, {make_this_field("dead_x")}),
            make_raw8(42),
        });
        auto r = run_rounds(prog);
        assert(eval_snap(r.root).u64() == 42);
        assert(std::holds_alternative<Ast::ValueExpr>(r.root->node));
    }

    // 10b. Issue #89 contract: non-escaping #block has frame_escaped == false, while leaking .x marks frame_escaped == true
    {
        Opt::ConstPropOptions ao;
            auto blk_clean = make_block(S({
            make_bind("a", DynCond(), 1),
            B(BuiltinKind::Write, {make_this_field("a"), make_raw1(1)}),
            make_break(make_deref_field("a")),
        }));
        auto r_clean = Opt::analyze_ast(make_deref(blk_clean), ao);
        auto* ei_clean = r_clean.info(blk_clean.get());
        assert(ei_clean && ei_clean->frame.has_value());
        assert(ei_clean->frame->is_static_layout);
        assert(!ei_clean->frame->frame_escaped);

        auto blk_leak = make_block(S({
            make_bind("a", make_raw8(7), 1),
            make_break(make_this_field("a")),
        }));
        auto r_leak = Opt::analyze_ast(make_deref(blk_leak), ao);
        auto* ei_leak = r_leak.info(blk_leak.get());
        assert(ei_leak && ei_leak->frame.has_value());
        assert(ei_leak->frame->frame_escaped);
    }

    // 10c. Pure constant #block folds to #allocate_val; #deref(#block) and #move(#block) collapse to pure constant
    {
        auto pure_blk = make_block(S({
            make_bind("a", make_raw8(19)),
            make_break(make_deref_field("a")),
        }));
        auto r_deref = run_rounds(make_deref(pure_blk));
        assert(eval_snap(r_deref.root).u64() == 19);
        assert(std::holds_alternative<Ast::ValueExpr>(r_deref.root->node));

        auto r_move = run_rounds(B(BuiltinKind::Move, {pure_blk}));
        assert(eval_snap(r_move.root).u64() == 19);
        assert(std::holds_alternative<Ast::ValueExpr>(r_move.root->node));
    }

    // 10d. #block with outer-frame mutation MUST NOT fold to #allocate_val
    {
        auto prog = S({
            make_bind("outer", make_raw8(1), 1),
            B(BuiltinKind::Move, {
                B(BuiltinKind::Block, {
                    P(S({
                        B(BuiltinKind::Write, {B(BuiltinKind::Field, {make_deref_field("__p"), W("outer")}), make_raw8(99)}),
                        make_break(make_raw8(0)),
                    })),
                    make_raw1(0),
                    W("__p"), B(BuiltinKind::This, {}), make_raw1(0),
                })
            }),
            make_deref_field("outer"),
        });
        auto r = run_rounds(prog);
        assert(eval_snap(r.root).u64() == 99);
    }

    // 10e. Named variable #move(.x) -> (#drop(.x); C) -> dead bind+alloc+drop eliminated to C
    {
        auto prog = S({
            make_bind("x", make_raw8(77)),
            B(BuiltinKind::Move, {make_this_field("x")}),
        });
        auto r = run_rounds(prog);
        assert(eval_snap(r.root).u64() == 77);
        assert(std::holds_alternative<Ast::ValueExpr>(r.root->node));
    }

    // 10f. Shared #drop overflowing target_slots (>8 callers) stays sound without breaking any caller #bind
    {
        auto shared_drop_p = P(B(BuiltinKind::Drop, {make_this_field("tmp")}));
        std::vector<ExprPtr> seq;
        for (int i = 0; i < 10; ++i) {
            seq.push_back(B(BuiltinKind::Move, {
                make_block(S({
                    make_bind("tmp", make_raw8(static_cast<uint64_t>(i))),
                    B(BuiltinKind::Evaluate, {shared_drop_p}),
                    make_break(DynCond()),
                }))
            }));
        }
        seq.push_back(make_raw8(123));
        auto prog = S(std::move(seq));
        auto r = run_rounds(prog);
        assert(eval_snap(r.root).u64() == 123);
    }

    // 10g. Trapping #write to a dead immutable slot must NOT be eliminated by dead-slot DCE
    {
        auto prog = S({
            make_bind("imm", make_raw8(1), false),
            B(BuiltinKind::Write, {make_this_field("imm"), make_raw8(2)}),
            make_raw8(99),
        });
        Opt::ConstPropOptions opts;
        opts.trap_policy = Opt::TrapPolicy::PreserveRuntimeTrap;
        auto r = Opt::const_propagation(prog, opts);
        bool trapped = false;
        try {
            (void)eval_snap(r.root);
        } catch (const std::runtime_error&) {
            trapped = true;
        }
        assert(trapped);
    }

    // 10h. Shared #block that returns constant on one path and traps on another must NOT fold to #allocate_val
    {
        auto shared_blk = B(BuiltinKind::Block, {
            P(S({
                B(BuiltinKind::Branch, {
                    make_deref_field("ok"),
                    P(make_break(make_raw8(42))),
                    P(B(BuiltinKind::Write, {make_this_field("ok"), make_raw1(0)})),
                }),
            })),
            make_raw1(0),
            W("ok"), make_deref_field("flag"), make_raw1(0),
        });
        auto prog = S({
            make_bind("flag", make_raw1(1), true),
            B(BuiltinKind::Move, {shared_blk}),
            B(BuiltinKind::Write, {make_this_field("flag"), make_raw1(0)}),
            B(BuiltinKind::Move, {shared_blk}),
        });
        Opt::ConstPropOptions opts;
        opts.trap_policy = Opt::TrapPolicy::PreserveRuntimeTrap;
        auto r = Opt::const_propagation(prog, opts);
        bool trapped = false;
        try {
            (void)eval_snap(r.root);
        } catch (const std::runtime_error&) {
            trapped = true;
        }
        assert(trapped);
    }

    // 10i. #block returning a struct with a nested pointer to its own local slot marks frame_escaped == true
    {
        auto blk = make_block(S({
            make_bind("x", make_raw8(10)),
            make_bind("p", make_this_field("x")),
        }));
        auto prog = S({
            B(BuiltinKind::Drop, {blk}),
            make_raw8(0),
        });
        Opt::ConstPropOptions opts;
        auto r = Opt::analyze_ast(prog, opts);
        auto it = r.exprs.find(blk.get());
        assert(it != r.exprs.end() && it->second.frame.has_value());
        assert(it->second.frame->frame_escaped);
    }
}


// 11. RFC-010 Slice 1: FlowState::Unreachable, Broke ancestor writes, and alloc_id=0 abolition
void test_rfc010_slice1_soundness() {
    Opt::ConstPropOptions ao;
    Opt::ConstPropOptions warn_ao;
    warn_ao.trap_policy = Opt::TrapPolicy::WarnOnGuaranteedTrap;

    // 11a. P0 #1: Dynamic-branch non-tail recursion must NOT fold to base-case constant
    {
        auto f_body = B(BuiltinKind::Branch, {
            DynCond(),
            P(make_raw8(1)),
            P(S({
                make_bind("r", B(BuiltinKind::Evaluate, {make_deref_field("f")})),
                make_bind("one", make_raw8(1)),
                I(AstIntBinOp{IntBinKind::Add, 8, "r", "one"}),
            })),
        });
        auto read_res = make_deref_field("res");
        auto prog = RunBlk({
            make_bind("f", P(f_body)),
            make_bind("res", B(BuiltinKind::Evaluate, {make_deref_field("f")})),
            make_break(read_res),
        });
        auto r = Opt::analyze_ast(prog, ao);
        auto* ei = r.info(read_res.get());
        assert(ei && !ei->value.is_const());
        auto r_rw = Opt::const_propagation(prog);
        assert(!std::holds_alternative<Ast::ValueExpr>(r_rw.root->node));
    }

    // 11b. P0 #1 (SequenceExpr): statements after non-tail recursion must still be analyzed
    {
        auto read_x = make_deref_field("x");
        auto f_body = B(BuiltinKind::Branch, {
            DynCond(),
            P(make_raw8(0)),
            P(S({
                B(BuiltinKind::Evaluate, {make_deref_field("f")}),
                B(BuiltinKind::Write, {make_this_field("x"), make_raw8(99)}),
                make_raw8(0),
            })),
        });
        auto prog = RunBlk({
            make_bind("x", make_raw8(1), 1),
            make_bind("f", P(f_body)),
            B(BuiltinKind::Evaluate, {make_deref_field("f")}),
            make_break(read_x),
        });
        auto r = Opt::analyze_ast(prog, ao);
        auto* ei = r.info(read_x.get());
        assert(ei && !ei->value.is_const());
    }

    // 11c. P0 #2: #branch Broke arm mutating ancestor frame slot must NOT leave stale constant
    {
        auto read_x = make_deref_field("x");
        auto inner_body = S({
            B(BuiltinKind::Branch, {
                DynCond(),
                P(make_raw8(0)),
                P(S({
                    B(BuiltinKind::Write, {make_deref_field("px"), make_raw8(2)}),
                    make_break(make_raw8(0)),
                })),
            }),
            make_break(make_raw8(0)),
        });
        auto prog = RunBlk({
            make_bind("x", make_raw8(1), 1),
            B(BuiltinKind::Drop, {B(BuiltinKind::Block, {
                P(inner_body), make_raw1(0),
                make_symbol_expr("px"), make_this_field("x"), make_raw1(0),
            })}),
            make_break(read_x),
        });
        auto r = Opt::analyze_ast(prog, ao);
        auto* ei = r.info(read_x.get());
        assert(ei && !ei->value.is_const());
    }

    // 11d. P0 #2 (Broke + Broke): both arms break after writing ancestor frame slot
    {
        auto read_x = make_deref_field("x");
        auto inner_body = B(BuiltinKind::Branch, {
            DynCond(),
            P(S({
                B(BuiltinKind::Write, {make_deref_field("px"), make_raw8(2)}),
                make_break(make_raw8(10)),
            })),
            P(S({
                B(BuiltinKind::Write, {make_deref_field("px"), make_raw8(3)}),
                make_break(make_raw8(20)),
            })),
        });
        auto prog = RunBlk({
            make_bind("x", make_raw8(1), 1),
            B(BuiltinKind::Drop, {B(BuiltinKind::Block, {
                P(inner_body), make_raw1(0),
                make_symbol_expr("px"), make_this_field("x"), make_raw1(0),
            })}),
            make_break(read_x),
        });
        auto r = Opt::analyze_ast(prog, ao);
        auto* ei = r.info(read_x.get());
        assert(ei && !ei->value.is_const());
    }

    // 11e. P0 #3: tail-reclaim same offset, different alloc_id; direct deref of branch-returned slot ptr must NOT false-trap
    {
        auto br = B(BuiltinKind::Branch, {
            DynCond(),
            P(S({
                make_bind("t", make_raw1(0)),
                B(BuiltinKind::Drop, {make_this_field("t")}),
                B(BuiltinKind::AllocateVal, {make_raw8(10), make_raw1(0)}),
            })),
            P(B(BuiltinKind::AllocateVal, {make_raw8(10), make_raw1(0)})),
        });
        auto deref_p = make_deref(br);
        auto prog = RunBlk({make_break(deref_p)});
        auto r = Opt::analyze_ast(prog, warn_ao);
        assert(r.diagnostics.empty());
        auto* ei = r.info(prog.get());
        assert(ei && !ei->value.is_bottom());
    }
}


// 12. RFC-010 Slice 2: Scalar UB SSOT (SRem INT_MIN/-1), subfield Uninit slot, diag dedup, #block arg trap
void test_rfc010_slice2_semantics_and_diagnostics() {
    Opt::ConstPropOptions warn_ao;
    warn_ao.trap_policy = Opt::TrapPolicy::WarnOnGuaranteedTrap;

    // 12a. SRem(INT64_MIN, -1) is legal and folds to 0; SDiv(INT64_MIN, -1) still warns DivByZero
    {
        auto srem_prog = RunBlk({
            make_bind("lhs", make_raw8(uint64_t{1} << 63)),
            make_bind("rhs", make_raw8(~uint64_t{0})),
            make_break(I(AstIntBinOp{IntBinKind::SRem, 8, "lhs", "rhs"})),
        });
        auto r = check_equiv(srem_prog, 0);
        auto w = Opt::analyze_ast(srem_prog, warn_ao);
        assert(w.diagnostics.empty());

        auto sdiv_prog = RunBlk({
            make_bind("lhs", make_raw8(uint64_t{1} << 63)),
            make_bind("rhs", make_raw8(~uint64_t{0})),
            make_break(I(AstIntBinOp{IntBinKind::SDiv, 8, "lhs", "rhs"})),
        });
        auto wd = Opt::analyze_ast(sdiv_prog, warn_ao);
        assert(wd.diagnostics.size() == 1 && wd.diagnostics[0].kind == Opt::Diagnostic::Kind::DivByZero);
    }

    // 12b. Subfield #write to non-zero offset of an Uninitialized struct slot matches Runtime (no false trap)
    {
        auto pair_val = make_deref(make_block(S({
            make_bind("a", make_raw8(0), 1),
            make_bind("b", make_raw8(0), 1),
        })));
        auto prog = RunBlk({
            B(BuiltinKind::Bind, {make_symbol_expr("s"), B(BuiltinKind::Allocate, {B(BuiltinKind::Shape, {pair_val}), make_raw1(1)})}),
            B(BuiltinKind::Write, {B(BuiltinKind::Field, {make_this_field("s"), make_symbol_expr("b")}), make_raw8(42)}),
            make_break(make_deref(B(BuiltinKind::Field, {make_this_field("s"), make_symbol_expr("b")}))),
        });
        auto w = Opt::analyze_ast(prog, warn_ao);
        assert(w.diagnostics.empty());
        check_equiv(prog, 42);
    }

    // 12c. Shared DAG trap node evaluated in multiple branches emits only 1 deduplicated diagnostic
    {
        auto bad_div = I(AstIntBinOp{IntBinKind::SDiv, 8, "lhs", "rhs"});
        auto prog = RunBlk({
            make_bind("lhs", make_raw8(10)),
            make_bind("rhs", make_raw8(0)),
            B(BuiltinKind::Branch, {DynCond(), P(bad_div), P(bad_div)}),
            make_break(make_raw8(0)),
        });
        auto w = Opt::analyze_ast(prog, warn_ao);
        assert(w.diagnostics.size() == 1 && w.diagnostics[0].kind == Opt::Diagnostic::Kind::DivByZero);
    }

    // 12d. #block with non-Prototype arg 0 emits InvalidBuiltinArgShape
    {
        auto prog = RunBlk({
            B(BuiltinKind::Block, {make_raw8(123), make_raw1(0)}),
            make_break(make_raw8(0)),
        });
        auto w = Opt::analyze_ast(prog, warn_ao);
        assert(!w.diagnostics.empty() && w.diagnostics[0].kind == Opt::Diagnostic::Kind::InvalidBuiltinArgShape);
    }
}


// 13. RFC-010 Slice 3: Atomic #block seed + #drop elimination transaction
void test_rfc010_slice3_seed_lifecycle_transaction() {
    {
        auto later = S({B(BuiltinKind::Write, {make_this_field("x"), make_raw8(99)}), make_raw8(0)});
        auto block = B(BuiltinKind::Block, {
            P(S({B(BuiltinKind::Drop, {make_this_field("unused")}), make_break(make_deref_field("captured"))})),
            make_raw1(0), make_symbol_expr("captured"), make_deref_field("x"), make_raw1(0),
            make_symbol_expr("unused"), later, make_raw1(0)});
        auto root = S({make_bind("x", make_raw8(42), 1), make_deref(block)});
        auto an = Opt::analyze_ast(root);
        assert(eval_snap(Opt::rewrite_ast(root, an).root).u64() == 42);
        check_equiv(root, 42);
    }
    // 13a. Dead #block seed + #drop(seed) are eliminated together as one transaction;
    // remaining live field still closes to the exact expected struct shape.
    {
        auto blk = B(BuiltinKind::Block, {
            P(S({
                make_bind("keep", DynCond()),
                B(BuiltinKind::Drop, {make_this_field("dead_seed")}),
            })),
            make_raw1(0),
            make_symbol_expr("dead_seed"), make_raw8(77), make_raw1(0),
        });
        auto prog = make_deref(blk);
        auto r = Opt::const_propagation(prog);
        assert(r.changed);
        assert(r.stats.eliminated_dead_slots >= 2); // both seed and #drop eliminated
        // Re-analyzing the rewritten AST must see 0 seeds on the rewritten #block and static layout
        Opt::ConstPropOptions ao;
            auto r2 = Opt::analyze_ast(r.root, ao);
        const auto* deref_b = std::get_if<Ast::BuiltinExpr>(&r.root->node);
        assert(deref_b && deref_b->kind == BuiltinKind::Deref);
        const auto* blk_b = std::get_if<Ast::BuiltinExpr>(&deref_b->args[0]->node);
        assert(blk_b && blk_b->kind == BuiltinKind::Block);
        assert(blk_b->args.size() == 2); // seed triple stripped!
        auto* fi = r2.info(deref_b->args[0].get());
        assert(fi && fi->frame.has_value() && fi->frame->is_static_layout);
        assert(fi->frame->seed_offsets.empty());
        assert(fi->frame->closed_shape && fi->frame->closed_shape->fields.count == 1);
    }

    // 13b. Live #block seed (not dropped, part of closed_shape) is preserved
    {
        auto blk = B(BuiltinKind::Block, {
            P(S({make_bind("other", DynCond())})),
            make_raw1(0),
            make_symbol_expr("kept_seed"), make_raw8(42), make_raw1(0),
        });
        auto prog = make_deref(blk);
        auto r = Opt::const_propagation(prog);
        const auto* deref_b = std::get_if<Ast::BuiltinExpr>(&r.root->node);
        const auto* blk_b = std::get_if<Ast::BuiltinExpr>(&deref_b->args[0]->node);
        assert(blk_b && blk_b->kind == BuiltinKind::Block && blk_b->args.size() == 5);
    }
}

// 14. RFC-010 Slice 4: analyze_ast/rewrite_ast separation, root-mismatch guard, K::This snapshot cache
void test_rfc010_slice4_contract_and_this_cache() {
    // 14a. analyze_ast + rewrite_ast separation & root-mismatch throws
    auto root1 = S({make_bind("unused", make_raw8(20)), make_raw8(42)});
    auto an1 = Opt::analyze_ast(root1);
    assert_analysis_valid(root1, an1);
    auto rw1 = Opt::rewrite_ast(root1, an1);
    assert(rw1.changed && rw1.root.get() != root1.get());
    assert(eval_snap(rw1.root).u64() == 42);

    bool mismatched = false;
    try {
        (void)Opt::rewrite_ast(rw1.root, an1);
    } catch (const std::runtime_error& e) {
        mismatched = std::string(e.what()).find("does not match AST root") != std::string::npos;
    }
    assert(mismatched);

    // Re-analyzing converged root yields changed == false and identical root pointer
    auto an2 = Opt::analyze_ast(rw1.root);
    auto rw2 = Opt::rewrite_ast(rw1.root, an2);
    assert(!rw2.changed && rw2.root.get() == rw1.root.get());

    // 14b. K::This snapshot cache: consecutive #this share cached shape, invalidated after #bind/#drop
    auto th_a = B(BuiltinKind::This, {});
    auto th_b = B(BuiltinKind::This, {});
    auto th_c = B(BuiltinKind::This, {});
    auto blk_cache = B(BuiltinKind::Block, {P(S({
        make_bind("x", make_raw8(10)),
        th_a,
        th_b,
        make_bind("y", make_raw8(20)),
        th_c,
        make_break(make_deref(B(BuiltinKind::Field, {th_c, make_symbol_expr("y")}))),
    })), make_raw1(0)});
    auto an_cache = Opt::analyze_ast(make_deref(blk_cache));
    const auto& sfa = std::get<Opt::SymbolicFrame>(an_cache.exprs.at(th_a.get()).value.data);
    const auto& sfb = std::get<Opt::SymbolicFrame>(an_cache.exprs.at(th_b.get()).value.data);
    const auto& sfc = std::get<Opt::SymbolicFrame>(an_cache.exprs.at(th_c.get()).value.data);
    assert(sfa.shape && sfa.shape.get() == sfb.shape.get());
    assert(sfc.shape && sfc.shape.get() != sfa.shape.get());
    assert(eval_snap(make_deref(blk_cache)).u64() == 20);
}

void test_rfc012_slice1_drop_isolation_and_escape() {
    // 1. `#drop(#field(#this, sym(par)))` after an untracked `#bind` preserves
    //    unrelated named slots in the same frame and in the parent frame.
    auto read_parent_keep = make_deref_field("pkeep");
    auto read_child_keep = make_deref_field("ckeep");
    auto drop_local_prog = RunBlk({
        make_bind("pkeep", make_raw8(111), false),
        B(BuiltinKind::Block, {P(S({
            make_bind("ckeep", make_raw8(222), false),
            B(BuiltinKind::Bind, {
                make_deref(B(BuiltinKind::In, {})),
                B(BuiltinKind::AllocateVal, {make_raw8(333), make_raw1(0)}),
            }),
            B(BuiltinKind::Drop, {B(BuiltinKind::Field, {B(BuiltinKind::This, {}), make_symbol_expr("par")})}),
            make_break(read_child_keep),
        })), make_raw1(0)}),
        make_break(read_parent_keep),
    });
    auto an_local = Opt::analyze_ast(drop_local_prog);
    assert(an_local.exprs.at(read_child_keep.get()).value.is_const());
    assert(an_local.exprs.at(read_parent_keep.get()).value.is_const());

    // 2. Unknown `#drop` inside a child block that escaped `__parent` must clobber the parent frame
    //    via EscapeSink::deps propagation.
    auto read_parent_esc = make_deref_field("pkeep");
    auto drop_esc_prog = RunBlk({
        make_bind("pkeep", make_raw8(111), false),
        B(BuiltinKind::Block, {P(S({
            B(BuiltinKind::Drop, {make_deref(B(BuiltinKind::In, {}))}),
            make_break(make_raw8(0)),
        })), make_raw1(0), make_symbol_expr("__parent"), B(BuiltinKind::This, {}), make_raw1(0)}),
        make_break(read_parent_esc),
    });
    auto an_esc = Opt::analyze_ast(drop_esc_prog);
    assert(!an_esc.exprs.at(read_parent_esc.get()).value.is_const());

    // 3. Unknown `#drop` inside a child block with NO escaped parent reference preserves parent slots.
    auto read_parent_iso = make_deref_field("pkeep");
    auto drop_iso_prog = RunBlk({
        make_bind("pkeep", make_raw8(111), false),
        B(BuiltinKind::Block, {P(S({
            B(BuiltinKind::Drop, {make_deref(B(BuiltinKind::In, {}))}),
            make_break(make_raw8(0)),
        })), make_raw1(0)}),
        make_break(read_parent_iso),
    });
    auto an_iso = Opt::analyze_ast(drop_iso_prog);
    assert(an_iso.exprs.at(read_parent_iso.get()).value.is_const());
}

void test_rfc012_slice3_closed_root_top_params() {
    // With open_root = false and a Top parameter seed `x`, an unused local immutable
    // binding `unused_local` must be dead-slot eliminated, while `x` stays live/escaped.
    auto blk = S({
        make_bind("unused_local", make_raw8(999), false),
        make_break(make_deref_field("x")),
    });
    Opt::ConstPropOptions opts;
    opts.open_root = false;
    opts.root_seeds.push_back(Opt::RootSeed{"x", std::nullopt, true});
    auto res = Opt::const_propagation(blk, opts);
    assert(res.stats.eliminated_dead_binds >= 1);
    assert(res.stats.eliminated_dead_slots >= 1);

    // If `#this` escapes (e.g. returned from root), local binding must NOT be eliminated.
    auto blk_esc = S({
        make_bind("keep_local", make_raw8(999), false),
        B(BuiltinKind::This, {}),
    });
    auto res_esc = Opt::const_propagation(blk_esc, opts);
    assert(res_esc.stats.eliminated_dead_binds == 0);
}

void test_repeated_identical_block_summary_stays_static() {
    // Calling the same shared #block node twice with identical layout/seeds/break shape
    // must keep is_static_layout == true && frame_escaped == false (guards against
    // unordered_map::emplace moving from `s` on key collision in record_frame_summary).
    auto shared_blk = B(BuiltinKind::Block, {
        P(make_break(make_deref_field("x"))),
        make_raw1(0),
        make_symbol_expr("x"),
        make_raw8(42),
        make_raw1(0),
    });
    auto prog = RunBlk({
        shared_blk,
        shared_blk,
        make_break(make_raw8(0)),
    });
    auto an = Opt::analyze_ast(prog);
    const auto& fs = an.exprs.at(shared_blk.get()).frame;
    assert(fs.has_value());
    assert(fs->is_static_layout);
    assert(!fs->frame_escaped);
    assert(!fs->seed_offsets.empty());
    assert(!fs->seed_shapes.empty());
}

void test_summary_preserves_symbolic_slot_across_alloc_id() {
    // Same shared #block evaluated across two #branch arms at the exact same physical
    // (frame_id, offset, field_path, target_shape, mutability) but different alloc_id
    // (arm 0 first allocates & drops a temporary slot, bumping next_alloc_id).
    // Per-frame frame_expr() must keep SymbolicSlot (alloc_id != 0) instead of pointer_shape.
    auto shared_blk = B(BuiltinKind::Block, {
        P(make_break(make_raw8(7))),
        make_raw1(0),
    });
    auto prog = RunBlk({
        B(BuiltinKind::Branch, {
            DynCond(),
            P(S({
                make_bind("t", make_raw1(0)),
                B(BuiltinKind::Drop, {make_this_field("t")}),
                shared_blk,
            })),
            P(shared_blk),
        }),
        make_break(make_raw8(0)),
    });
    auto an = Opt::analyze_ast(prog);
    const auto* outer_fs = an.frame(std::get<BuiltinExpr>(prog->node).args[0].get());
    assert(outer_fs != nullptr);
    const auto* ei = an.info(shared_blk.get());
    assert(ei && ei->frame && ei->frame->is_static_layout);
    const auto* fav = an.frame_expr(outer_fs->frame_id, shared_blk.get());
    assert(fav != nullptr);
    const auto* ss = std::get_if<Opt::SymbolicSlot>(&fav->data);
    assert(ss != nullptr);
    assert(ss->alloc_id != 0);

    // Same shared #this proto evaluated inside two distinct #block frames must stay isolated per frame_id.
    auto shared_this = B(BuiltinKind::This, {});
    auto shared_proto = AstValue(AstProtoVal{make_break(shared_this)});
    auto call_shared = B(BuiltinKind::Proto, {make_expr<ValueExpr>(shared_proto)});
    auto b1 = B(BuiltinKind::Block, {call_shared, make_raw1(0)});
    auto b2 = B(BuiltinKind::Block, {call_shared, make_raw1(0)});
    auto multi = RunBlk({b1, b2, make_break(make_raw8(0))});
    auto man = Opt::analyze_ast(multi);
    const auto* f1 = man.frame(b1.get());
    const auto* f2 = man.frame(b2.get());
    assert(f1 && f2 && f1->frame_id != f2->frame_id);
    const auto* t1 = man.frame_expr(f1->frame_id, shared_this.get());
    const auto* t2 = man.frame_expr(f2->frame_id, shared_this.get());
    assert(t1 && t2);
    const auto* sf1 = std::get_if<Opt::SymbolicFrame>(&t1->data);
    const auto* sf2 = std::get_if<Opt::SymbolicFrame>(&t2->data);
    assert(sf1 && sf2 && sf1->frame_id == f1->frame_id && sf2->frame_id == f2->frame_id);
    // Cross-frame ExprInfo::value stays degraded to pointer_shape.
    const auto* merged = man.info(shared_this.get());
    assert(merged && std::holds_alternative<Opt::ShapedValue>(merged->value.data));
}

void test_loop_backedge_reallocated_slot_and_anon_temp_decoupling() {
    auto wrap_p = [](ExprPtr e) { return B(BuiltinKind::Proto, {std::move(e)}); };
    auto p_val = [](ExprPtr b) { return make_expr<ValueExpr>(AstValue(AstProtoVal{std::move(b)})); };

    // 1. Reallocating a named slot (drop + bind at same offset, bumped alloc_id)
    //    across a tail-recursive loop back-edge must NOT poison has_untracked_binds
    //    or has_untracked_layout (unified with #branch via merge_frame_env_slots).
    {
        auto th_after = B(BuiltinKind::This, {});
        auto w_body = S({
            B(BuiltinKind::Drop, {make_this_field("tmp")}),
            make_bind("tmp", make_raw1(1)),
            B(BuiltinKind::Branch, {
                DynCond(),
                P(B(BuiltinKind::Evaluate, {wrap_p(make_deref_field("__w"))})),
                P(B(BuiltinKind::This, {})),
            }),
        });
        auto prog = RunBlk({
            make_bind("keep", make_raw8(42)),
            make_bind("__w", p_val(w_body)),
            make_bind("tmp", make_raw1(0)),
            B(BuiltinKind::Evaluate, {wrap_p(make_deref_field("__w"))}),
            th_after,
            make_break(make_deref_field("keep")),
        });
        auto an = Opt::analyze_ast(prog);
        const auto* ei = an.info(th_after.get());
        assert(ei != nullptr);
        const auto* sf = std::get_if<Opt::SymbolicFrame>(&ei->value.data);
        assert(sf && sf->shape);
        assert(!sf->shape->has_untracked_binds);
        assert(!sf->shape->has_untracked_layout);
        auto r = Opt::const_propagation(prog);
        assert(r.stats.folded_constants >= 1);
    }

    // 2. An anonymous temporary slot on one branch inside a loop sets
    //    has_untracked_layout = true, while keeping has_untracked_binds = false
    //    so fixpoint still tracks named bindings like `keep`.
    {
        auto th_after = B(BuiltinKind::This, {});
        auto w_body = S({
            B(BuiltinKind::Branch, {
                DynCond(),
                P(S({
                    B(BuiltinKind::AllocateVal, {make_raw8(9), make_raw1(0)}),
                    B(BuiltinKind::Evaluate, {wrap_p(make_deref_field("__w"))}),
                })),
                P(B(BuiltinKind::This, {})),
            }),
        });
        auto prog = RunBlk({
            make_bind("keep", make_raw8(99)),
            make_bind("__w", p_val(w_body)),
            B(BuiltinKind::Evaluate, {wrap_p(make_deref_field("__w"))}),
            th_after,
            make_break(make_deref_field("keep")),
        });
        auto an = Opt::analyze_ast(prog);
        const auto* ei = an.info(th_after.get());
        assert(ei != nullptr);
        const auto* sf = std::get_if<Opt::SymbolicFrame>(&ei->value.data);
        assert(sf && sf->shape);
        assert(sf->shape->has_untracked_layout);
        assert(!sf->shape->has_untracked_binds);
    }
}

void test_block_fold_to_this_field() {
    auto getter_proto = P(make_break(
        B(BuiltinKind::Field, {make_deref_field("__par"), make_deref_field("sym")})));

    // 1. #move(#block(...)) -> #field(#this, x)
    {
        auto mv_get = B(BuiltinKind::Move, {B(BuiltinKind::Block, {
            getter_proto, make_raw1(0),
            make_symbol_expr("__par"), B(BuiltinKind::This, {}), make_raw1(0),
            make_symbol_expr("sym"), make_symbol_expr("x"), make_raw1(0),
        })});
        auto prog = RunBlk({
            make_bind("x", make_raw8(123), 1),
            B(BuiltinKind::Write, {mv_get, make_raw8(456)}),
            make_break(make_deref_field("x")),
        });
        auto r = Opt::const_propagation(prog);
        assert(r.changed);
        assert(r.stats.folded_constants >= 1);
        assert(eval_snap(r.root).u64() == 456);
    }

    // 1b. Dynamic Write target via #move(#block(...)) must rewrite to #field(#this, x)
    {
        auto mv_get = B(BuiltinKind::Move, {B(BuiltinKind::Block, {
            getter_proto, make_raw1(0),
            make_symbol_expr("__par"), B(BuiltinKind::This, {}), make_raw1(0),
            make_symbol_expr("sym"), make_symbol_expr("x"), make_raw1(0),
        })});
        auto prog = RunBlk({
            make_bind("x", DynCond(), 1),
            B(BuiltinKind::Write, {mv_get, DynCond()}),
            make_break(make_deref_field("x")),
        });
        auto r = Opt::const_propagation(prog);
        assert(r.changed);
        assert(r.stats.folded_constants >= 1);
        const auto* dr = std::get_if<Ast::BuiltinExpr>(&r.root->node);
        assert(dr && dr->kind == BuiltinKind::Deref);
        const auto* run_blk = std::get_if<Ast::BuiltinExpr>(&dr->args[0]->node);
        assert(run_blk && run_blk->kind == BuiltinKind::Block);
        const auto* run_p = std::get_if<Ast::BuiltinExpr>(&run_blk->args[0]->node);
        const auto* run_pv = run_p ? std::get_if<Ast::ValueExpr>(&run_p->args[0]->node) : nullptr;
        const auto* run_ap = run_pv ? std::get_if<Ast::AstProtoVal>(&run_pv->value.data) : nullptr;
        assert(run_ap && run_ap->ast);
        const auto* seq = std::get_if<Ast::SequenceExpr>(&run_ap->ast->node);
        assert(seq);
        bool saw_direct_field_write = false;
        for (const auto& item : seq->items) {
            const auto* wb = std::get_if<Ast::BuiltinExpr>(&item->node);
            if (!wb || wb->kind != BuiltinKind::Write || wb->args.size() != 2) continue;
            const auto* fl = std::get_if<Ast::BuiltinExpr>(&wb->args[0]->node);
            if (fl && fl->kind == BuiltinKind::Field && fl->args.size() == 2) {
                const auto* th = std::get_if<Ast::BuiltinExpr>(&fl->args[0]->node);
                const auto* sv = std::get_if<Ast::ValueExpr>(&fl->args[1]->node);
                const auto* sym = sv ? std::get_if<Ast::SymbolVal>(&sv->value.data) : nullptr;
                if (th && th->kind == BuiltinKind::This && sym && sym->name == "x") {
                    saw_direct_field_write = true;
                }
            }
        }
        assert(saw_direct_field_write);
    }

    // 2. Standalone #block(...) -> #allocate_val(#field(#this, x), 0)
    {
        auto raw_blk = B(BuiltinKind::Block, {
            getter_proto, make_raw1(0),
            make_symbol_expr("__par"), B(BuiltinKind::This, {}), make_raw1(0),
            make_symbol_expr("sym"), make_symbol_expr("x"), make_raw1(0),
        });
        auto prog = RunBlk({
            make_bind("x", make_raw8(77), 1),
            make_bind("p", make_deref(raw_blk)),
            make_break(make_deref(make_deref_field("p"))),
        });
        auto r = Opt::const_propagation(prog);
        assert(r.changed);
        assert(eval_snap(r.root).u64() == 77);
    }

    // 3. Shared #block returning different fields (`x` vs `y`) stays KeepOriginal.
    {
        auto shared_get = B(BuiltinKind::Block, {
            P(make_break(B(BuiltinKind::Field, {make_deref_field("__par"), make_deref_field("sym")}))),
            make_raw1(0),
            make_symbol_expr("__par"), B(BuiltinKind::This, {}), make_raw1(0),
            make_symbol_expr("sym"), make_deref_field("which"), make_raw1(0),
        });
        auto prog = RunBlk({
            make_bind("x", make_raw8(11), 1),
            make_bind("y", make_raw8(22), 1),
            make_bind("which", make_symbol_expr("x"), 1),
            make_bind("a", make_deref(B(BuiltinKind::Move, {shared_get}))),
            B(BuiltinKind::Write, {make_this_field("which"), make_symbol_expr("y")}),
            make_bind("b", make_deref(B(BuiltinKind::Move, {shared_get}))),
            make_break(make_deref_field("b")),
        });
        auto r = Opt::const_propagation(prog);
        assert(eval_snap(r.root).u64() == 22);
    }
}

void test_recursive_entry_specialization() {
    using K = BuiltinKind;
    auto call = B(K::Evaluate, {B(K::Proto, {make_deref_field("__code")})});
    auto run = [&](bool expose, bool seeded = false) {
        auto less = I(AstCmpOp{CmpKind::ULt, 8, "i", "limit"});
        auto add = I(AstIntBinOp{IntBinKind::Add, 8, "i", "step"});
        auto value = make_deref(make_block(make_break(make_raw8(42))));
        auto body = B(K::Branch, {less, P(S({
            B(K::Write, {make_this_field("out"), value}),
            B(K::Write, {make_this_field("i"), add}),
            call,
        })), P(make_raw1(0))});
        if (expose) body = S({B(K::Write, {make_this_field("saved"), make_deref_field("__code")}), body});
        auto code = make_expr<ValueExpr>(AstValue(AstProtoVal{body}));
        if (seeded) return make_deref(B(K::Block, {P(make_break(call)), make_raw1(0),
            make_symbol_expr("__code"), code, make_raw1(0),
            make_symbol_expr("i"), make_raw8(0), make_raw1(1),
            make_symbol_expr("step"), make_raw8(1), make_raw1(0),
            make_symbol_expr("limit"), make_raw8(3), make_raw1(0),
            make_symbol_expr("out"), make_raw8(0), make_raw1(1)}));
        return S({make_bind("i", make_raw8(0), 1), make_bind("limit", make_raw8(3)),
                  make_bind("step", make_raw8(1)), make_bind("out", make_raw8(0), 1),
                  make_bind("saved", make_expr<ValueExpr>(AstValue(AstProtoVal{make_raw8(0)})), 1),
                  make_bind("__code", code), call, B(K::Drop, {make_this_field("__code")}),
                  I(AstIntBinOp{IntBinKind::Add, 8, "i", "out"})});
    };
    auto root = run(false);
    auto pe = Opt::partial_eval(root);
    assert(pe.stats.recursive_versions == 1);
    assert(eval_snap(pe.root).u64() == 45);
    assert(eval_snap(Opt::const_propagation(root).root).u64() == 45);
    std::unordered_set<const Expr*> nodes;
    collect_ptrs(pe.root.get(), nodes);
    size_t branches = 0;
    for (const auto* e : nodes) {
        if (const auto* b = std::get_if<BuiltinExpr>(&e->node)) {
            assert(b->kind != K::Block);
            if (b->kind == K::Branch) ++branches;
        }
    }
    assert(branches == 1);
    Opt::PeOptions budget;
    budget.max_residual_nodes = 0;
    auto rejected = Opt::partial_eval(root, {}, budget);
    assert(rejected.stats.recursive_versions == 0 && rejected.stats.budget_rejections != 0);
    assert(eval_snap(rejected.root).u64() == 45);
    auto seeded = run(false, true);
    auto rebound = Opt::partial_eval(seeded);
    assert(rebound.stats.recursive_versions == 1 && eval_snap(rebound.root) == eval_snap(seeded));
    auto escaped = Opt::partial_eval(run(true));
    assert(escaped.stats.recursive_versions == 0 && eval_snap(escaped.root).u64() == 45);
}

void test_self_recursive_proto_rewrite_no_split() {
    auto wrap_p = [](ExprPtr e) { return B(BuiltinKind::Proto, {std::move(e)}); };
    auto make_proto_val = [](ExprPtr body, uint64_t origin_id) {
        return make_expr<ValueExpr>(AstValue(AstProtoVal{std::move(body), origin_id}));
    };
    auto collect_origin_asts = [](const ExprPtr& root, uint64_t origin_id) {
        std::vector<const Expr*> asts;
        std::unordered_set<const Expr*> seen_expr;
        std::unordered_set<const Expr*> seen_ast;
        std::function<void(const Expr*)> walk = [&](const Expr* e) {
            if (!e || !seen_expr.insert(e).second) return;
            if (const auto* b = std::get_if<BuiltinExpr>(&e->node)) {
                for (const auto& a : b->args) walk(a.get());
            } else if (const auto* sq = std::get_if<SequenceExpr>(&e->node)) {
                for (const auto& it : sq->items) walk(it.get());
            } else if (const auto* ve = std::get_if<ValueExpr>(&e->node)) {
                std::function<void(const AstValue&)> wv = [&](const AstValue& av) {
                    if (const auto* ap = std::get_if<AstProtoVal>(&av.data); ap && ap->ast) {
                        if (ap->origin_id == origin_id && seen_ast.insert(ap->ast.get()).second) {
                            asts.push_back(ap->ast.get());
                        }
                        walk(ap->ast.get());
                    } else if (const auto* sv = std::get_if<StructVal>(&av.data)) {
                        for (const auto& f : sv->fields) wv(f.value);
                    }
                };
                wv(ve->value);
            }
        };
        walk(root.get());
        return asts;
    };

    // Shared entry and backedge calls must retain a single version per recursive origin.
    const uint64_t outer_origin = Ast::alloc_proto_origin_id();
    const uint64_t inner_origin = Ast::alloc_proto_origin_id();
    auto fold_add = []() {
        return I(AstIntBinOp{IntBinKind::Add, 8, "c1", "c2"});
    };

    auto inner_ev = B(BuiltinKind::Evaluate, {wrap_p(make_deref_field("w_in"))});
    auto inner_body = B(BuiltinKind::Branch, {
        DynCond(),
        P(S({
            B(BuiltinKind::Write, {make_this_field("out"), fold_add()}),
            inner_ev,
        })),
        P(B(BuiltinKind::This, {})),
    });
    auto inner_loop = S({
        make_bind("w_in", make_proto_val(inner_body, inner_origin)),
        inner_ev,
        B(BuiltinKind::Drop, {make_this_field("w_in")}),
    });

    auto outer_ev = B(BuiltinKind::Evaluate, {wrap_p(make_deref_field("w_out"))});
    auto outer_body = B(BuiltinKind::Branch, {
        DynCond(),
        P(S({
            B(BuiltinKind::Write, {make_this_field("out"), fold_add()}),
            inner_loop,
            outer_ev,
        })),
        P(B(BuiltinKind::This, {})),
    });
    auto prog = RunBlk({
        make_bind("c1", make_raw8(1)),
        make_bind("c2", make_raw8(2)),
        make_bind("out", make_raw8(0), 1),
        make_bind("w_out", make_proto_val(outer_body, outer_origin)),
        outer_ev,
        B(BuiltinKind::Drop, {make_this_field("w_out")}),
        make_break(make_deref_field("out")),
    });

    auto r = Opt::const_propagation(prog);
    auto pe = Opt::partial_eval(prog);
    auto outer = collect_origin_asts(pe.root, outer_origin);
    auto inner = collect_origin_asts(pe.root, inner_origin);
    assert(outer.size() == 1 && outer.front() != outer_body.get());
    assert(inner.size() == 1 && inner.front() != inner_body.get());
    assert(collect_origin_asts(r.root, outer_origin).size() == 1);
    assert(collect_origin_asts(r.root, inner_origin).size() == 1);

    auto an = Opt::analyze_ast(r.root);
    for (const auto& [k, v] : an.frame_exprs) {
        if (const auto* sv = std::get_if<Opt::ShapedValue>(&v.data);
            sv && sv->layout == reinterpret_cast<const Runtime::ShapeLayout*>(an.rt->shapes.prototype_shape)) {
            const auto* b = std::get_if<BuiltinExpr>(&k.expr->node);
            assert(!(b && b->kind == BuiltinKind::Proto));
        }
    }
}


size_t count_builtin_kind(const Expr* e, BuiltinKind target, std::unordered_set<const Expr*>& seen) {
    if (!e || !seen.insert(e).second) return 0;
    size_t n = 0;
    if (const auto* b = std::get_if<BuiltinExpr>(&e->node)) {
        if (b->kind == target) ++n;
        for (const auto& a : b->args) n += count_builtin_kind(a.get(), target, seen);
    } else if (const auto* sq = std::get_if<SequenceExpr>(&e->node)) {
        for (const auto& it : sq->items) n += count_builtin_kind(it.get(), target, seen);
    } else if (const auto* ve = std::get_if<ValueExpr>(&e->node)) {
        if (const auto* ap = std::get_if<AstProtoVal>(&ve->value.data)) {
            n += count_builtin_kind(ap->ast.get(), target, seen);
        }
    }
    return n;
}

size_t count_builtin(const ExprPtr& root, BuiltinKind target) {
    std::unordered_set<const Expr*> seen;
    return count_builtin_kind(root.get(), target, seen);
}

void test_break_propagation_residuals() {
    auto add_const = []() {
        return I(AstIntBinOp{IntBinKind::Add, 8, "lhs", "rhs"});
    };

    // 1. Evaluate -> Break: residual retains Break after inlining Evaluate.
    {
        auto prog = RunBlk({
            make_bind("lhs", make_raw8(40)),
            make_bind("rhs", make_raw8(2)),
            B(BuiltinKind::Evaluate, {P(make_break(add_const()))}),
        });
        Snap before = eval_snap(prog);
        assert(before.u64() == 42);
        auto pe = Opt::partial_eval(prog);
        assert(eval_snap(pe.root) == before);
        assert(pe.stats.inlined_calls >= 1);
    }

    // 2. Branch -> Break: known condition eliminates unselected branch while keeping Break.
    {
        auto prog = RunBlk({
            B(BuiltinKind::Branch, {
                make_raw1(1),
                P(make_break(make_raw8(42))),
                P(make_break(make_raw8(99))),
            }),
        });
        Snap before = eval_snap(prog);
        assert(before.u64() == 42);
        auto pe = Opt::partial_eval(prog);
        assert(eval_snap(pe.root) == before);
        assert(pe.stats.folded_branches >= 1);
        assert(count_builtin(pe.root, BuiltinKind::Branch) == 0);
    }

    // 3. Nested Branch -> Branch -> Break: outer branch folds cleanly and preserves Break result.
    {
        auto nested_branch = B(BuiltinKind::Branch, {
            make_raw1(1),
            P(B(BuiltinKind::Branch, {
                make_raw1(1),
                P(make_break(make_raw8(42))),
                P(make_break(make_raw8(7))),
            })),
            P(make_break(make_raw8(99))),
        });
        auto prog = RunBlk({nested_branch});
        Snap before = eval_snap(prog);
        assert(before.u64() == 42);
        auto pe = Opt::partial_eval(prog);
        assert(eval_snap(pe.root) == before);
        assert(pe.stats.folded_branches >= 1);
        assert(count_builtin(pe.root, BuiltinKind::Branch) == 0);
    }

    // 4. Write -> Branch -> Break: side effect executes at most once and returns 42.
    {
        auto prog = RunBlk({
            make_bind("x", make_raw8(10), 1),
            B(BuiltinKind::Write, {make_this_field("x"), make_raw8(11)}),
            B(BuiltinKind::Evaluate, {P(B(BuiltinKind::Branch, {
                make_raw1(1),
                P(make_break(make_deref_field("x"))),
                P(make_break(make_raw8(0))),
            }))}),
        });
        Snap before = eval_snap(prog);
        assert(before.u64() == 11);
        auto pe = Opt::partial_eval(prog);
        assert(eval_snap(pe.root) == before);
        assert(count_builtin(pe.root, BuiltinKind::Branch) == 0);
        assert(count_builtin(pe.root, BuiltinKind::Write) <= 1);
    }

    // 5. Nested Block Break boundary: inner Break targets inner Block, not outer Block.
    {
        auto inner_blk = make_block(S({
            B(BuiltinKind::Evaluate, {P(B(BuiltinKind::Branch, {
                make_raw1(1),
                P(make_break(make_raw8(42))),
                P(make_break(make_raw8(0))),
            }))}),
        }));
        auto prog = RunBlk({
            make_bind("a", make_raw8(100)),
            make_bind("b", B(BuiltinKind::Deref, {inner_blk})),
            make_break(I(AstIntBinOp{IntBinKind::Add, 8, "a", "b"})),
        });
        Snap before = eval_snap(prog);
        assert(before.u64() == 142);
        auto pe = Opt::partial_eval(prog);
        assert(eval_snap(pe.root) == before);
        assert(count_builtin(pe.root, BuiltinKind::Branch) == 0);
    }
}


static void test_symbolic_bound_ffi() {
    using namespace Opt;

    const Ast::AstShape raw8_sh{8, 8, {}};
    const Ast::AstShape raw1_sh{1, 1, {}};
    auto bind_desc = make_expr<ValueExpr>(AstValue{Ast::FfiBindPtrVal{"target_fn", raw8_sh, raw8_sh, "c"}});
    auto field_of = [](std::string name) {
        return B(BuiltinKind::Field, {B(BuiltinKind::This, {}), make_symbol_expr(std::move(name))});
    };

    // 1. Binder produces SymbolicBoundFfi (not SymbolicProto or const), preserving ABI & return shape.
    //    Calling the bound callable preserves ret_shape_addr as ShapedValue (not Top).
    {
        auto bind_expr = B(BuiltinKind::Evaluate, {B(BuiltinKind::Proto, {bind_desc})});
        auto call_expr = B(BuiltinKind::Evaluate, {B(BuiltinKind::Deref, {field_of("bound")})});
        auto prog = RunBlk({
            make_bind("target_fn", make_raw8(0x1234)),
            make_bind("unused_sibling", make_raw8(99)),
            make_bind("bound", bind_expr),
            make_bind("res", call_expr),
        });

        ConstPropAnalysis a = analyze_ast(prog);
        assert(a.rt != nullptr);
        const auto& shapes = a.rt->shapes;
        const ExprInfo* bind_info = a.info(bind_expr.get());
        assert(bind_info != nullptr);
        const auto* sbf = std::get_if<SymbolicBoundFfi>(&bind_info->value.data);
        assert(sbf != nullptr);
        assert(sbf->args_shape_addr == shapes.raw8_shape);
        assert(sbf->ret_shape_addr == shapes.raw8_shape);
        assert(sbf->cc == a.rt->symbols.intern("c"));
        assert(!bind_info->value.is_const());
        assert(bind_info->value.shape_layout(shapes) ==
               reinterpret_cast<const Runtime::ShapeLayout*>(shapes.prototype_shape));

        const ExprInfo* call_info = a.info(call_expr.get());
        assert(call_info != nullptr);
        assert(call_info->value.shape_layout(shapes) ==
               reinterpret_cast<const Runtime::ShapeLayout*>(shapes.raw8_shape));
        assert(!call_info->value.is_top());
    }

    // 2. Binder marks fn_slot live (not dead) without spuriously escaping an unrelated sibling slot.
    {
        auto prog = RunBlk({
            make_bind("target_fn", make_raw8(0x1234)),
            make_bind("unused_sibling", make_raw8(99)),
            make_bind("bound", B(BuiltinKind::Evaluate, {B(BuiltinKind::Proto, {bind_desc})})),
            make_break(make_raw8(0)),
        });
        ConstPropAnalysis a = analyze_ast(prog);
        RewriteResult rw = rewrite_ast(prog, a);
        // Only unused_sibling (and possibly bound) should be eliminated; target_fn stays live.
        assert(rw.stats.eliminated_dead_binds >= 1);
        auto check_has_sym = [&](const Ast::ExprPtr& root, const std::string& target) {
            bool found = false;
            std::function<void(const Ast::ExprPtr&)> walk = [&](const Ast::ExprPtr& e) {
                if (!e || found) return;
                if (const auto* ve = std::get_if<ValueExpr>(&e->node)) {
                    if (const auto* sv = std::get_if<SymbolVal>(&ve->value.data); sv && sv->name == target) {
                        found = true;
                        return;
                    }
                    if (const auto* ap = std::get_if<AstProtoVal>(&ve->value.data)) {
                        walk(ap->ast);
                    }
                } else if (const auto* be = std::get_if<BuiltinExpr>(&e->node)) {
                    for (const auto& arg : be->args) walk(arg);
                } else if (const auto* se = std::get_if<SequenceExpr>(&e->node)) {
                    for (const auto& item : se->items) walk(item);
                }
            };
            walk(root);
            return found;
        };
        assert(check_has_sym(rw.root, "target_fn"));
        assert(!check_has_sym(rw.root, "unused_sibling"));
    }

    // 3. Lattice join / equality on SymbolicBoundFfi.
    {
        Runtime::RuntimeContext rt;
        const Runtime::SymbolId fn_sym = rt.symbols.intern("target_fn");
        const Runtime::SymbolId cc_sym = rt.symbols.intern("c");
        const uint64_t other_desc_addr = rt.proto_descs.intern_ffi_bind_ptr(
            Runtime::FfiBindPtrSpec{fn_sym, rt.shapes.raw8_shape, rt.shapes.raw1_shape, cc_sym});

        ConstPropOptions opts;
        AbstractValue v1 = AbstractValue::sym_bound_ffi(rt.shapes.raw8_shape, rt.shapes.raw8_shape, cc_sym);
        AbstractValue v1b = AbstractValue::sym_bound_ffi(rt.shapes.raw8_shape, rt.shapes.raw8_shape, cc_sym);
        AbstractValue v2 = AbstractValue::sym_bound_ffi(rt.shapes.raw8_shape, rt.shapes.raw1_shape, cc_sym);
        AbstractValue vp = AbstractValue::sym_proto(rt.proto_descs.get(other_desc_addr));

        assert(Opt::Detail::abstract_values_equal(rt.shapes, v1, v1b));
        assert(!Opt::Detail::abstract_values_equal(rt.shapes, v1, v2));
        assert(!Opt::Detail::abstract_values_equal(rt.shapes, v1, vp));

        AbstractValue j_same = Opt::Detail::join_values(rt.shapes, opts, v1, v1b);
        assert(std::holds_alternative<SymbolicBoundFfi>(j_same.data));

        AbstractValue j_diff = Opt::Detail::join_values(rt.shapes, opts, v1, v2);
        assert(std::holds_alternative<ShapedValue>(j_diff.data));
        assert(j_diff.shape_layout(rt.shapes) ==
               reinterpret_cast<const Runtime::ShapeLayout*>(rt.shapes.prototype_shape));

        AbstractValue j_mixed = Opt::Detail::join_values(rt.shapes, opts, v1, vp);
        assert(std::holds_alternative<ShapedValue>(j_mixed.data));
        assert(j_mixed.shape_layout(rt.shapes) ==
               reinterpret_cast<const Runtime::ShapeLayout*>(rt.shapes.prototype_shape));
    }
    (void)raw1_sh;
}


static void test_escape_live_lost_provenance_decoupling() {
    using namespace Opt;
    Runtime::RuntimeContext rt;
    const auto* raw8 = reinterpret_cast<const Runtime::ShapeLayout*>(rt.shapes.raw8_shape);
    ConstPropOptions opts;

    // 1. Joining two distinct SymbolicSlots sets lost_provenance (not escaped),
    //    keeps both non-dead, and marks both aliased_or_escaped.
    {
        Detail::EscapeSink sink;
        sink.shapes = &rt.shapes;
        sink.proto_descs = &rt.proto_descs;

        AbstractValue sa = AbstractValue::sym_slot({1, 0, 1, {}, raw8, 0});
        AbstractValue sb = AbstractValue::sym_slot({1, 8, 2, {}, raw8, 0});
        AbstractValue j = Detail::join_values(rt.shapes, opts, sa, sb, 0, &sink);
        assert(std::holds_alternative<ShapedValue>(j.data));

        const Detail::SlotKey ka = Detail::make_slot_key(1, 1);
        const Detail::SlotKey kb = Detail::make_slot_key(1, 2);
        assert(!sink.is_slot_escaped(ka));
        assert(!sink.is_slot_escaped(kb));
        assert(sink.is_slot_lost_provenance(ka));
        assert(sink.is_slot_lost_provenance(kb));
        assert(sink.is_slot_aliased_or_escaped(ka));
        assert(sink.is_slot_aliased_or_escaped(kb));
        assert(!sink.is_slot_dead(ka));
        assert(!sink.is_slot_dead(kb));

        // Storing a third slot into a lost_provenance slot propagates lost_provenance, not escaped.
        const Detail::SlotKey kc = Detail::make_slot_key(1, 3);
        AbstractValue sc = AbstractValue::sym_slot({1, 16, 3, {}, raw8, 0});
        sink.record_store(ka, sc);
        assert(sink.is_slot_lost_provenance(kc));
        assert(!sink.is_slot_escaped(kc));
        assert(!sink.is_slot_dead(kc));

        // Subsequent escape of the joined pointer escalates BOTH original slots to escaped.
        sink.mark_value_escaped(j);
        assert(sink.is_slot_escaped(ka));
        assert(sink.is_slot_escaped(kb));
    }

    // 1b. Storing a joined pointer into an escaped slot also promotes both origins to escaped.
    {
        Detail::EscapeSink sink;
        sink.shapes = &rt.shapes;
        sink.proto_descs = &rt.proto_descs;
        AbstractValue sa = AbstractValue::sym_slot({1, 0, 1, {}, raw8, 0});
        AbstractValue sb = AbstractValue::sym_slot({1, 8, 2, {}, raw8, 0});
        AbstractValue j = Detail::join_values(rt.shapes, opts, sa, sb, 0, &sink);
        const Detail::SlotKey ka = Detail::make_slot_key(1, 1);
        const Detail::SlotKey kb = Detail::make_slot_key(1, 2);
        const Detail::SlotKey ext = Detail::make_slot_key(99, 1);
        sink.mark_slot_escaped(ext);
        assert(!sink.is_slot_escaped(ka));
        assert(!sink.is_slot_escaped(kb));
        sink.record_store(ext, j);
        assert(sink.is_slot_escaped(ka));
        assert(sink.is_slot_escaped(kb));
    }

    // 2. End-to-end: dynamic branch merging two slots keeps both alive after rewrite.
    {
        auto field_of = [](std::string name) {
            return B(BuiltinKind::Field, {B(BuiltinKind::This, {}), make_symbol_expr(std::move(name))});
        };
        auto prog = RunBlk({
            make_bind("a", make_raw8(11)),
            make_bind("b", make_raw8(22)),
            make_bind("p", B(BuiltinKind::Branch, {
                DynCond(),
                P(field_of("a")),
                P(field_of("b")),
            })),
            make_break(B(BuiltinKind::Deref, {B(BuiltinKind::Deref, {field_of("p")})})),
        });
        ConstPropAnalysis a = analyze_ast(prog);
        RewriteResult rw = rewrite_ast(prog, a);
        auto has_sym = [&](const Ast::ExprPtr& root, const std::string& target) {
            bool found = false;
            std::function<void(const Ast::ExprPtr&)> walk = [&](const Ast::ExprPtr& e) {
                if (!e || found) return;
                if (const auto* ve = std::get_if<ValueExpr>(&e->node)) {
                    if (const auto* sv = std::get_if<SymbolVal>(&ve->value.data); sv && sv->name == target) {
                        found = true;
                    } else if (const auto* ap = std::get_if<AstProtoVal>(&ve->value.data)) {
                        walk(ap->ast);
                    }
                } else if (const auto* be = std::get_if<BuiltinExpr>(&e->node)) {
                    for (const auto& arg : be->args) walk(arg);
                } else if (const auto* se = std::get_if<SequenceExpr>(&e->node)) {
                    for (const auto& item : se->items) walk(item);
                }
            };
            walk(root);
            return found;
        };
        assert(has_sym(rw.root, "a"));
        assert(has_sym(rw.root, "b"));
    }

    // 3. End-to-end: returning a joined pointer to local slots from #block marks frame_escaped.
    {
        auto field_of = [](std::string name) {
            return B(BuiltinKind::Field, {B(BuiltinKind::This, {}), make_symbol_expr(std::move(name))});
        };
        auto leak_blk = make_block(S({
            make_bind("a", make_raw8(11)),
            make_bind("b", make_raw8(22)),
            make_break(B(BuiltinKind::Branch, {
                DynCond(),
                P(field_of("a")),
                P(field_of("b")),
            })),
        }));
        auto prog = RunBlk({
            make_bind("leaked", make_deref(leak_blk)),
            make_break(make_raw8(0)),
        });
        ConstPropAnalysis a = analyze_ast(prog);
        const FrameSummary* fsum = a.frame(leak_blk.get());
        assert(fsum != nullptr && fsum->frame_escaped);
    }
}

static void test_stage4c_ffi_clobber_refinement() {
    using namespace Opt;

    const Ast::AstShape raw8_sh{8, 8, {}};
    const Ast::AstShape args_one_raw8{8, 8, {Ast::AstField{"0", 0, raw8_sh, 0}}};
    auto ffi_extern_desc = make_expr<ValueExpr>(AstValue{Ast::FfiExternVal{"", "ext_mutate", args_one_raw8, raw8_sh, "c"}});
    auto ffi_bind_desc = make_expr<ValueExpr>(AstValue{Ast::FfiBindPtrVal{"fn_ptr", args_one_raw8, raw8_sh, "c"}});
    auto field_of = [](std::string name) {
        return B(BuiltinKind::Field, {B(BuiltinKind::This, {}), make_symbol_expr(std::move(name))});
    };
    auto has_sym = [](const Ast::ExprPtr& root, const std::string& target) {
        bool found = false;
        std::function<void(const Ast::ExprPtr&)> walk = [&](const Ast::ExprPtr& e) {
            if (!e || found) return;
            if (const auto* ve = std::get_if<ValueExpr>(&e->node)) {
                if (const auto* sv = std::get_if<SymbolVal>(&ve->value.data); sv && sv->name == target) {
                    found = true;
                } else if (const auto* ap = std::get_if<AstProtoVal>(&ve->value.data)) {
                    walk(ap->ast);
                }
            } else if (const auto* be = std::get_if<BuiltinExpr>(&e->node)) {
                for (const auto& arg : be->args) walk(arg);
            } else if (const auto* se = std::get_if<SequenceExpr>(&e->node)) {
                for (const auto& item : se->items) walk(item);
            }
        };
        walk(root);
        return found;
    };

    // 1. FFI call mutating an outer mutable slot via pointer: old constant must NOT be reused after call,
    //    while an unrelated immutable sibling in the same call frame is NOT spuriously kept alive / escaped.
    {
        auto call_blk = B(BuiltinKind::Block, {
            B(BuiltinKind::Proto, {ffi_extern_desc}),
            make_raw1(0),
            make_symbol_expr("0"), make_raw8(0), make_raw1(0),
            make_symbol_expr("unused_sib"), make_raw8(99), make_raw1(0),
        });
        auto after_read = make_deref(field_of("outer_mut"));
        auto imm_read = make_deref(field_of("outer_imm"));
        auto prog = RunBlk({
            make_bind("outer_mut", make_raw8(10), 1),
            make_bind("outer_imm", make_raw8(7)),
            call_blk,
            make_bind("after_m", after_read),
            make_bind("after_i", imm_read),
            make_break(make_deref(field_of("after_m"))),
        });
        ConstPropAnalysis a = analyze_ast(prog);
        assert(a.rt != nullptr);
        const ExprInfo* after_m_info = a.info(after_read.get());
        assert(after_m_info != nullptr);
        assert(!after_m_info->value.is_const());
        assert(after_m_info->value.shape_layout(a.rt->shapes) ==
               reinterpret_cast<const Runtime::ShapeLayout*>(a.rt->shapes.raw8_shape));
        const ExprInfo* after_i_info = a.info(imm_read.get());
        assert(after_i_info != nullptr);
        assert(a.const_as<uint64_t>(imm_read.get(), a.rt->shapes.raw8_shape) == 7ULL);

        // Call block itself does not escape its whole frame just because of FfiExternDesc.
        const FrameSummary* fsum = a.frame(call_blk.get());
        assert(fsum != nullptr);
        assert(fsum->is_static_layout);
        assert(!fsum->frame_escaped);
    }

    // 2. Unused immutable sibling in the exact frame calling FfiExternDesc stays dead (DCE removes it).
    {
        auto prog = RunBlk({
            make_bind("0", make_raw8(123)),
            make_bind("dead_imm", make_raw8(456)),
            B(BuiltinKind::Evaluate, {B(BuiltinKind::Proto, {ffi_extern_desc})}),
            make_break(make_raw8(0)),
        });
        ConstPropAnalysis a = analyze_ast(prog);
        RewriteResult rw = rewrite_ast(prog, a);
        assert(has_sym(rw.root, "0"));
        assert(!has_sym(rw.root, "dead_imm"));
    }

    // 3. SymbolicBoundFfi obeys the same contract: weakens outer mutable slot, keeps unrelated immutable
    //    sibling dead, and preserves return shape.
    {
        auto bind_expr = B(BuiltinKind::Evaluate, {B(BuiltinKind::Proto, {ffi_bind_desc})});
        auto bound_call = B(BuiltinKind::Evaluate, {B(BuiltinKind::Deref, {field_of("bound")})});
        auto after_read = make_deref(field_of("m"));
        auto prog = RunBlk({
            make_bind("m", make_raw8(11), 1),
            make_bind("fn_ptr", make_raw8(0x1234)),
            make_bind("0", make_raw8(42)),
            make_bind("dead_imm", make_raw8(77)),
            make_bind("bound", bind_expr),
            make_bind("ret", bound_call),
            make_bind("after", after_read),
            make_break(make_deref(field_of("after"))),
        });
        ConstPropAnalysis a = analyze_ast(prog);
        assert(a.rt != nullptr);
        const ExprInfo* ret_info = a.info(bound_call.get());
        assert(ret_info != nullptr);
        assert(ret_info->value.shape_layout(a.rt->shapes) ==
               reinterpret_cast<const Runtime::ShapeLayout*>(a.rt->shapes.raw8_shape));
        const ExprInfo* after_info = a.info(after_read.get());
        assert(after_info != nullptr && !after_info->value.is_const());
        RewriteResult rw = rewrite_ast(prog, a);
        assert(has_sym(rw.root, "0"));
        assert(!has_sym(rw.root, "dead_imm"));
    }

    // 4. Missing ABI slot falls back conservatively to whole-frame escape (does not drop sibling).
    {
        auto prog = RunBlk({
            make_bind("sib", make_raw8(88)),
            B(BuiltinKind::Evaluate, {B(BuiltinKind::Proto, {ffi_extern_desc})}),
            make_break(make_raw8(0)),
        });
        ConstPropAnalysis a = analyze_ast(prog);
        RewriteResult rw = rewrite_ast(prog, a);
        assert(has_sym(rw.root, "sib"));
    }

    // 5. Immutable slot whose pointer is passed to an exact-arg FFI call must be weakened
    //    (cannot keep reusing stale constant), while an unpassed immutable sibling stays constant.
    {
        const Ast::AstShape unit_sh{0, 1, {}};
        const Ast::AstShape raw1_sh{1, 1, {}};
        const Ast::AstShape ptr_sh{24, 8, {
            Ast::AstField{"addr", 0, raw8_sh, 0},
            Ast::AstField{"shape_ptr", 8, raw8_sh, 0},
            Ast::AstField{"mutability", 16, raw1_sh, 0},
            Ast::AstField{"__ptr_tag", 17, unit_sh, 0},
        }};
        const Ast::AstShape args_one_ptr{24, 8, {Ast::AstField{"0", 0, ptr_sh, 0}}};
        auto ffi_ptr_desc = make_expr<ValueExpr>(AstValue{Ast::FfiExternVal{"", "ext_ptr", args_one_ptr, raw8_sh, "c"}});
        auto call_blk = B(BuiltinKind::Block, {
            B(BuiltinKind::Proto, {ffi_ptr_desc}),
            make_raw1(0),
            make_symbol_expr("0"), field_of("outer_imm"), make_raw1(0),
        });
        auto after_esc_imm = make_deref(field_of("outer_imm"));
        auto after_clean_imm = make_deref(field_of("other_imm"));
        auto prog = RunBlk({
            make_bind("outer_imm", make_raw8(7)),
            make_bind("other_imm", make_raw8(99)),
            call_blk,
            make_bind("r1", after_esc_imm),
            make_bind("r2", after_clean_imm),
            make_break(make_deref(field_of("r1"))),
        });
        ConstPropAnalysis a = analyze_ast(prog);
        assert(a.rt != nullptr);
        const ExprInfo* r1_info = a.info(after_esc_imm.get());
        assert(r1_info != nullptr && !r1_info->value.is_const());
        assert(a.const_as<uint64_t>(after_clean_imm.get(), a.rt->shapes.raw8_shape) == 99ULL);
    }

    // 6. Joined pointer (lost_provenance origins) passed to FFI escalates BOTH source slots
    //    to escaped and weakens them.
    {
        const Ast::AstShape unit_sh{0, 1, {}};
        const Ast::AstShape raw1_sh{1, 1, {}};
        const Ast::AstShape ptr_sh{24, 8, {
            Ast::AstField{"addr", 0, raw8_sh, 0},
            Ast::AstField{"shape_ptr", 8, raw8_sh, 0},
            Ast::AstField{"mutability", 16, raw1_sh, 0},
            Ast::AstField{"__ptr_tag", 17, unit_sh, 0},
        }};
        const Ast::AstShape args_one_ptr{24, 8, {Ast::AstField{"0", 0, ptr_sh, 0}}};
        auto ffi_ptr_desc = make_expr<ValueExpr>(AstValue{Ast::FfiExternVal{"", "ext_ptr2", args_one_ptr, raw8_sh, "c"}});
        auto joined_p = B(BuiltinKind::Branch, {
            DynCond(),
            P(field_of("a")),
            P(field_of("b")),
        });
        auto call_blk = B(BuiltinKind::Block, {
            B(BuiltinKind::Proto, {ffi_ptr_desc}),
            make_raw1(0),
            make_symbol_expr("0"), make_deref(field_of("p")), make_raw1(0),
        });
        auto read_a = make_deref(field_of("a"));
        auto read_b = make_deref(field_of("b"));
        auto prog = RunBlk({
            make_bind("a", make_raw8(11)),
            make_bind("b", make_raw8(22)),
            make_bind("p", joined_p),
            call_blk,
            make_bind("ra", read_a),
            make_bind("rb", read_b),
            make_break(make_deref(field_of("ra"))),
        });
        ConstPropAnalysis a = analyze_ast(prog);
        assert(a.rt != nullptr);
        assert(a.info(read_a.get()) && !a.info(read_a.get())->value.is_const());
        assert(a.info(read_b.get()) && !a.info(read_b.get())->value.is_const());
    }
}


static void test_stage4d_recursive_block_ret_shape() {
    using namespace Opt;

    auto field_of = [](std::string name) {
        return B(BuiltinKind::Field, {B(BuiltinKind::This, {}), make_symbol_expr(std::move(name))});
    };

    // 1. Recursive #block returning uniform raw8 across base case and recursive call converges
    //    to raw8_shape, so caller gets a typed SymbolicSlot and stays closed-world / non-escaped.
    {
        auto self_rec_body = S({
            B(BuiltinKind::Branch, {
                DynCond(),
                P(B(BuiltinKind::Break, {make_raw8(42)})),
                P(S({
                    make_bind("r", make_deref(B(BuiltinKind::Block, {
                        B(BuiltinKind::Proto, {B(BuiltinKind::Deref, {field_of("self")})}),
                        make_raw1(0),
                        make_symbol_expr("self"), make_deref(field_of("self")), make_raw1(0),
                        make_symbol_expr("n"), make_raw8(1), make_raw1(0),
                    }))),
                    B(BuiltinKind::Break, {make_deref(field_of("r"))}),
                })),
            }),
        });
        auto rec_desc = make_expr<ValueExpr>(AstValue(AstProtoVal{self_rec_body}));
        auto outer_call = B(BuiltinKind::Block, {
            B(BuiltinKind::Proto, {rec_desc}),
            make_raw1(0),
            make_symbol_expr("self"), rec_desc, make_raw1(0),
            make_symbol_expr("n"), make_raw8(10), make_raw1(0),
        });
        auto prog = RunBlk({
            make_bind("ans", make_deref(outer_call)),
            make_break(make_deref(field_of("ans"))),
        });
        ConstPropAnalysis a = analyze_ast(prog);
        assert(a.rt != nullptr);
        const auto* raw8 = reinterpret_cast<const Runtime::ShapeLayout*>(a.rt->shapes.raw8_shape);
        const ExprInfo* call_info = a.info(outer_call.get());
        assert(call_info != nullptr);
        const auto* ss = std::get_if<SymbolicSlot>(&call_info->value.data);
        assert(ss != nullptr && ss->target_shape == raw8);
        const FrameSummary* outer_fsum = a.frame(outer_call.get());
        assert(outer_fsum != nullptr && outer_fsum->break_shape == raw8);
    }

    // 2. Recursive #block where normal close-frame ({a: raw8}) and #break (raw8) return different shapes
    //    must fall back to Unknown / dynamic layout (untyped slot, frame escaped).
    {
        auto mismatch_body = S({
            B(BuiltinKind::Branch, {
                DynCond(),
                P(S({
                    make_bind("a", make_raw8(1)),
                    make_bind("b", make_raw8(2)),
                })),
                P(S({
                    make_bind("r", B(BuiltinKind::Block, {
                        B(BuiltinKind::Proto, {B(BuiltinKind::Deref, {field_of("self")})}),
                        make_raw1(0),
                        make_symbol_expr("self"), make_deref(field_of("self")), make_raw1(0),
                    })),
                    B(BuiltinKind::Break, {make_raw8(9)}),
                })),
            }),
        });
        auto mismatch_desc = make_expr<ValueExpr>(AstValue(AstProtoVal{mismatch_body}));
        auto outer_call = B(BuiltinKind::Block, {
            B(BuiltinKind::Proto, {mismatch_desc}),
            make_raw1(0),
            make_symbol_expr("self"), mismatch_desc, make_raw1(0),
        });
        auto prog = RunBlk({
            make_bind("ans", outer_call),
            make_break(make_raw8(0)),
        });
        ConstPropAnalysis a = analyze_ast(prog);
        const ExprInfo* call_info = a.info(outer_call.get());
        assert(call_info != nullptr);
        const auto* ss = std::get_if<SymbolicSlot>(&call_info->value.data);
        assert(ss != nullptr && ss->target_shape == nullptr);
        const FrameSummary* fsum = a.frame(outer_call.get());
        assert(fsum != nullptr && fsum->frame_escaped);
    }

    // 3. Return shape fixed != whole FrameLayout fixed: a recursive #block with dynamic internal layout
    //    can still converge on break_shape = raw8_shape while keeping is_static_layout == false.
    {
        auto dyn_layout_body = S({
            B(BuiltinKind::Branch, {
                DynCond(),
                P(S({
                    B(BuiltinKind::AllocateVal, {make_raw8(1), DynCond()}),
                    B(BuiltinKind::Break, {make_raw8(7)}),
                })),
                P(S({
                    make_bind("r", make_deref(B(BuiltinKind::Block, {
                        B(BuiltinKind::Proto, {B(BuiltinKind::Deref, {field_of("self")})}),
                        make_raw1(0),
                        make_symbol_expr("self"), make_deref(field_of("self")), make_raw1(0),
                    }))),
                    B(BuiltinKind::Break, {make_deref(field_of("r"))}),
                })),
            }),
        });
        auto desc = make_expr<ValueExpr>(AstValue(AstProtoVal{dyn_layout_body}));
        auto outer_call = B(BuiltinKind::Block, {
            B(BuiltinKind::Proto, {desc}),
            make_raw1(0),
            make_symbol_expr("self"), desc, make_raw1(0),
        });
        auto prog = RunBlk({
            make_bind("ans", make_deref(outer_call)),
            make_break(make_deref(field_of("ans"))),
        });
        ConstPropAnalysis a = analyze_ast(prog);
        assert(a.rt != nullptr);
        const auto* raw8 = reinterpret_cast<const Runtime::ShapeLayout*>(a.rt->shapes.raw8_shape);
        const FrameSummary* fsum = a.frame(outer_call.get());
        assert(fsum != nullptr);
        assert(fsum->break_shape == raw8);
        assert(!fsum->is_static_layout);
    }

    // 4. Recursive #block with no base case (fixed at Bottom) falls back safely to untyped slot.
    {
        auto no_base_body = B(BuiltinKind::Break, {
            make_deref(B(BuiltinKind::Block, {
                B(BuiltinKind::Proto, {B(BuiltinKind::Deref, {field_of("self")})}),
                make_raw1(0),
                make_symbol_expr("self"), make_deref(field_of("self")), make_raw1(0),
            })),
        });
        auto desc = make_expr<ValueExpr>(AstValue(AstProtoVal{no_base_body}));
        auto outer_call = B(BuiltinKind::Block, {
            B(BuiltinKind::Proto, {desc}),
            make_raw1(0),
            make_symbol_expr("self"), desc, make_raw1(0),
        });
        auto prog = RunBlk({
            make_bind("ans", outer_call),
            make_break(make_raw8(0)),
        });
        ConstPropAnalysis a = analyze_ast(prog);
        const ExprInfo* call_info = a.info(outer_call.get());
        assert(call_info != nullptr);
        const auto* ss = std::get_if<SymbolicSlot>(&call_info->value.data);
        assert(ss != nullptr && ss->target_shape == nullptr);
        const FrameSummary* fsum = a.frame(outer_call.get());
        assert(fsum != nullptr && fsum->frame_escaped);
    }

    // 5. Differential execution equivalence: partial_eval on a terminating recursive #block
    //    returning uniform raw8 preserves runtime result.
    {
        auto rec_term_body = S({
            B(BuiltinKind::Branch, {
                I(AstCmpOp{CmpKind::EqBytes, 8, "n", "z"}),
                P(B(BuiltinKind::Break, {make_raw8(42)})),
                P(S({
                    make_bind("n1", I(AstIntBinOp{IntBinKind::Sub, 8, "n", "one"})),
                    make_bind("r", make_deref(B(BuiltinKind::Block, {
                        B(BuiltinKind::Proto, {B(BuiltinKind::Deref, {field_of("self")})}),
                        make_raw1(0),
                        make_symbol_expr("self"), make_deref(field_of("self")), make_raw1(0),
                        make_symbol_expr("n"), make_deref(field_of("n1")), make_raw1(0),
                        make_symbol_expr("z"), make_raw8(0), make_raw1(0),
                        make_symbol_expr("one"), make_raw8(1), make_raw1(0),
                    }))),
                    B(BuiltinKind::Break, {make_deref(field_of("r"))}),
                })),
            }),
        });
        auto desc = make_expr<ValueExpr>(AstValue(AstProtoVal{rec_term_body}));
        auto prog = RunBlk({
            make_bind("ans", make_deref(B(BuiltinKind::Block, {
                B(BuiltinKind::Proto, {desc}),
                make_raw1(0),
                make_symbol_expr("self"), desc, make_raw1(0),
                make_symbol_expr("n"), make_raw8(3), make_raw1(0),
                make_symbol_expr("z"), make_raw8(0), make_raw1(0),
                make_symbol_expr("one"), make_raw8(1), make_raw1(0),
            }))),
            make_break(make_deref(field_of("ans"))),
        });
        assert(eval_snap(prog).u64() == 42);
        auto pe = Opt::partial_eval(prog);
        assert(eval_snap(pe.root).u64() == 42);
        assert(eval_snap(Opt::const_propagation(prog).root).u64() == 42);
    }
}

static void test_stage5_ctfe_and_mutual_scc() {
    using K = BuiltinKind;

    // 1. Pure constant recursive #block (sum(5) == 15) folds under CTFE budgets;
    //    tightening max_recursive_unroll or max_const_eval_steps rejects unroll cleanly
    //    without altering runtime result.
    {
        auto sum_body = B(K::Branch, {
            I(AstCmpOp{CmpKind::EqBytes, 8, "n", "z"}),
            P(B(K::Break, {make_raw8(0)})),
            P(S({
                make_bind("n1", I(AstIntBinOp{IntBinKind::Sub, 8, "n", "one"})),
                make_bind("sub", make_deref(B(K::Block, {
                    B(K::Proto, {make_deref_field("self")}),
                    make_raw1(0),
                    make_symbol_expr("self"), make_deref_field("self"), make_raw1(0),
                    make_symbol_expr("n"), make_deref_field("n1"), make_raw1(0),
                    make_symbol_expr("z"), make_raw8(0), make_raw1(0),
                    make_symbol_expr("one"), make_raw8(1), make_raw1(0),
                }))),
                B(K::Break, {I(AstIntBinOp{IntBinKind::Add, 8, "n", "sub"})}),
            })),
        });
        auto sum_desc = make_expr<ValueExpr>(AstValue(AstProtoVal{sum_body}));
        auto prog = RunBlk({
            make_bind("ans", make_deref(B(K::Block, {
                B(K::Proto, {sum_desc}),
                make_raw1(0),
                make_symbol_expr("self"), sum_desc, make_raw1(0),
                make_symbol_expr("n"), make_raw8(5), make_raw1(0),
                make_symbol_expr("z"), make_raw8(0), make_raw1(0),
                make_symbol_expr("one"), make_raw8(1), make_raw1(0),
            }))),
            make_break(make_deref_field("ans")),
        });
        assert(eval_snap(prog).u64() == 15);

        auto pe_full = Opt::partial_eval(prog);
        assert(pe_full.stats.recursive_unrolls >= 5);
        assert(pe_full.stats.folded_constants >= 1);
        assert(eval_snap(pe_full.root).u64() == 15);

        Opt::PeOptions low_unroll;
        low_unroll.max_recursive_unroll = 2;
        auto pe_unroll = Opt::partial_eval(prog, {}, low_unroll);
        assert(pe_unroll.stats.budget_rejections >= 1);
        assert(pe_unroll.stats.recursive_unrolls == 2);
        assert(eval_snap(pe_unroll.root).u64() == 15);

        Opt::PeOptions low_steps;
        low_steps.max_const_eval_steps = 1;
        auto pe_steps = Opt::partial_eval(prog, {}, low_steps);
        assert(pe_steps.stats.budget_rejections >= 1);
        assert(pe_steps.stats.recursive_unrolls == 1);
        assert(eval_snap(pe_steps.root).u64() == 15);
    }

    // 2. Counter-example: specialized entry n=3, recursive countdown reaching n=0
    //    must preserve termination condition and avoid infinite recursion.
    {
        auto call = B(K::Evaluate, {B(K::Proto, {make_deref_field("__code")})});
        auto body = B(K::Branch, {
            I(AstCmpOp{CmpKind::ULt, 8, "z", "n"}),
            P(S({
                B(K::Write, {make_this_field("acc"), I(AstIntBinOp{IntBinKind::Add, 8, "acc", "n"})}),
                B(K::Write, {make_this_field("n"), I(AstIntBinOp{IntBinKind::Sub, 8, "n", "one"})}),
                call,
            })),
            P(B(K::This, {})),
        });
        auto code = make_expr<ValueExpr>(AstValue(AstProtoVal{body}));
        auto prog = RunBlk({
            make_bind("n", make_raw8(3), 1),
            make_bind("z", make_raw8(0)),
            make_bind("one", make_raw8(1)),
            make_bind("acc", make_raw8(0), 1),
            make_bind("__code", code),
            call,
            B(K::Drop, {make_this_field("__code")}),
            make_break(make_deref_field("acc")),
        });
        assert(eval_snap(prog).u64() == 6);
        auto pe = Opt::partial_eval(prog);
        assert(eval_snap(pe.root).u64() == 6);
        auto cp = Opt::const_propagation(prog);
        assert(eval_snap(cp.root).u64() == 6);
    }

    // 3. Mutual-recursion SCC (even <-> odd): folds immutable constant in both members,
    //    preserves termination condition, rejects atomically on data exposure or budget.
    {
        auto make_scc_prog = [&](bool expose_peer, bool leading_discard = false) {
            auto call_even = B(K::Evaluate, {B(K::Proto, {make_deref_field("even")})});
            auto call_odd = B(K::Evaluate, {B(K::Proto, {make_deref_field("odd")})});
            auto fold_k = []() { return I(AstIntBinOp{IntBinKind::Add, 8, "c1", "c2"}); };
            auto even_then = S({
                B(K::Write, {make_this_field("out"), I(AstIntBinOp{IntBinKind::Add, 8, "out", "step"})}),
                B(K::Write, {make_this_field("bonus"), fold_k()}),
                B(K::Write, {make_this_field("i"), I(AstIntBinOp{IntBinKind::Add, 8, "i", "step"})}),
                call_odd,
            });
            if (expose_peer) {
                even_then = S({B(K::Write, {make_this_field("saved"), make_deref_field("odd")}), even_then});
            }
            auto even_body = B(K::Branch, {
                I(AstCmpOp{CmpKind::ULt, 8, "i", "limit"}),
                P(even_then),
                P(B(K::This, {})),
            });
            auto odd_body = B(K::Branch, {
                I(AstCmpOp{CmpKind::ULt, 8, "i", "limit"}),
                P(S({
                    B(K::Write, {make_this_field("out"), I(AstIntBinOp{IntBinKind::Add, 8, "out", "step"})}),
                    B(K::Write, {make_this_field("bonus2"), fold_k()}),
                    B(K::Write, {make_this_field("i"), I(AstIntBinOp{IntBinKind::Add, 8, "i", "step"})}),
                    call_even,
                })),
                P(B(K::This, {})),
            });
            auto even_val = make_expr<ValueExpr>(AstValue(AstProtoVal{even_body}));
            auto odd_val = make_expr<ValueExpr>(AstValue(AstProtoVal{odd_body}));
            std::vector<Ast::ExprPtr> seq{
                make_bind("c1", make_raw8(10)),
                make_bind("c2", make_raw8(20)),
            };
            if (leading_discard) seq.push_back(fold_k());
            seq.push_back(make_bind("i", make_raw8(0), 1));
            seq.push_back(make_bind("limit", make_raw8(4)));
            seq.push_back(make_bind("step", make_raw8(1)));
            seq.push_back(make_bind("out", make_raw8(0), 1));
            seq.push_back(make_bind("bonus", make_raw8(0), 1));
            seq.push_back(make_bind("bonus2", make_raw8(0), 1));
            seq.push_back(make_bind("saved", make_expr<ValueExpr>(AstValue(AstProtoVal{make_raw8(0)})), 1));
            seq.push_back(make_bind("even", even_val));
            seq.push_back(make_bind("odd", odd_val));
            seq.push_back(call_even);
            seq.push_back(B(K::Drop, {make_this_field("even")}));
            seq.push_back(B(K::Drop, {make_this_field("odd")}));
            seq.push_back(make_break(I(AstIntBinOp{IntBinKind::Add, 8, "out", "bonus"})));
            return RunBlk(std::move(seq));
        };

        auto prog = make_scc_prog(false);
        assert(eval_snap(prog).u64() == 34);
        auto pe = Opt::partial_eval(prog);
        assert(pe.stats.recursive_versions == 2);
        assert(pe.stats.folded_constants >= 2);
        assert(eval_snap(pe.root).u64() == 34);
        assert(eval_snap(Opt::const_propagation(prog).root).u64() == 34);

        Opt::PeOptions zero_budget;
        zero_budget.max_residual_nodes = 0;
        auto pe_rej = Opt::partial_eval(prog, {}, zero_budget);
        assert(pe_rej.stats.recursive_versions == 0 && pe_rej.stats.budget_rejections >= 1);
        assert(eval_snap(pe_rej.root).u64() == 34);

        auto exposed = make_scc_prog(true);
        auto pe_exp = Opt::partial_eval(exposed);
        assert(pe_exp.stats.recursive_versions == 0);
        assert(eval_snap(pe_exp.root).u64() == 34);

        // Preceded by a foldable non-tail pure expression that gets discarded from `items`
        // (shifts residual indices relative to original `seq.items` indices).
        auto shifted_prog = make_scc_prog(false, true);
        assert(eval_snap(shifted_prog).u64() == 34);
        auto pe_shifted = Opt::partial_eval(shifted_prog);
        assert(pe_shifted.stats.recursive_versions == 2);
        assert(eval_snap(pe_shifted.root).u64() == 34);
        assert(eval_snap(Opt::const_propagation(shifted_prog).root).u64() == 34);

        // Partial atomic rollback: allow enough residual nodes for the first member clone
        // while rejecting the second; verify no half-rewritten SCC or leaked counter remains.
        const size_t full_cloned = pe.stats.cloned_nodes;
        assert(full_cloned >= 4);
        Opt::PeOptions mid_budget;
        mid_budget.max_residual_nodes = full_cloned / 2;
        auto pe_mid = Opt::partial_eval(prog, {}, mid_budget);
        assert(pe_mid.stats.recursive_versions == 0);
        assert(pe_mid.stats.cloned_nodes < full_cloned);
        assert(pe_mid.stats.budget_rejections >= 1);
        assert(eval_snap(pe_mid.root).u64() == 34);
    }

    // 4. Non-tail #break discards unreachable suffix while preserving prefix write and #break.
    {
        auto seq = S({
            B(K::Write, {make_this_field("x"), make_raw8(1)}),
            make_break(make_raw8(42)),
            B(K::Write, {make_this_field("x"), make_raw8(2)}),
        });
        Opt::ConstPropOptions open_opts;
        open_opts.open_root = true;
        auto pe = Opt::partial_eval(seq, open_opts);
        auto count_writes = [](const Ast::ExprPtr& root) {
            size_t n = 0;
            std::function<void(const Ast::ExprPtr&)> walk = [&](const Ast::ExprPtr& e) {
                if (!e) return;
                if (const auto* be = std::get_if<BuiltinExpr>(&e->node)) {
                    if (be->kind == K::Write) ++n;
                    for (const auto& a : be->args) walk(a);
                } else if (const auto* se = std::get_if<SequenceExpr>(&e->node)) {
                    for (const auto& it : se->items) walk(it);
                } else if (const auto* ve = std::get_if<ValueExpr>(&e->node)) {
                    if (const auto* ap = std::get_if<AstProtoVal>(&ve->value.data)) walk(ap->ast);
                }
            };
            walk(root);
            return n;
        };
        assert(count_writes(pe.root) == 1);
        const auto* res_seq = std::get_if<SequenceExpr>(&pe.root->node);
        assert(res_seq && res_seq->items.size() == 2);
        const auto* brk = std::get_if<BuiltinExpr>(&res_seq->items[1]->node);
        assert(brk && brk->kind == K::Break);

        auto blk = RunBlk({make_bind("x", make_raw8(0), 1), seq, make_break(make_deref_field("x"))});
        assert(eval_snap(blk).u64() == 42);
        assert(eval_snap(Opt::partial_eval(blk).root).u64() == 42);
    }
}

} // namespace

int main() {
    test_intrinsics();
    test_block_alloc_seq_order();
    test_zst_shape_preserved();
    test_online_specialization();
    test_branch_pruning_and_guards();
    test_eval_target_and_self_recursion();
    test_diagnostics_and_trap_policy();
    test_sparse_join_fieldmap_alloc_and_dag();
    test_ancestor_clobber_and_coro_soundness();
    test_phase1_dynamic_frame_degradation_and_summaries();
    test_rfc009_escape_dce_and_block_folding();
    test_rfc010_slice1_soundness();
    test_rfc010_slice2_semantics_and_diagnostics();
    test_rfc010_slice3_seed_lifecycle_transaction();
    test_rfc010_slice4_contract_and_this_cache();
    test_rfc012_slice1_drop_isolation_and_escape();
    test_rfc012_slice3_closed_root_top_params();
    test_repeated_identical_block_summary_stays_static();
    test_summary_preserves_symbolic_slot_across_alloc_id();
    test_loop_backedge_reallocated_slot_and_anon_temp_decoupling();
    test_block_fold_to_this_field();
    test_recursive_entry_specialization();
    test_self_recursive_proto_rewrite_no_split();
    test_break_propagation_residuals();
    test_symbolic_bound_ffi();
    test_escape_live_lost_provenance_decoupling();
    test_stage4c_ffi_clobber_refinement();
    test_stage4d_recursive_block_ret_shape();
    test_stage5_ctfe_and_mutual_scc();
    std::cout << "test_ast_const_prop: all tests passed!\n";
    return 0;
}
