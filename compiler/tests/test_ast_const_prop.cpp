#include "../ast/Ast.h"
#include "../eval/Evaluator.h"
#include "../opt/AstConstProp.h"
#include "../runtime/Runtime.h"
#include "TestHelpers.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <unordered_set>
#include <vector>

using namespace reverSilly::Lang;
using namespace reverSilly::Lang::Ast;
using namespace reverSilly::Lang::TestHelpers;

namespace {

ExprPtr make_builtin(BuiltinKind k, std::vector<ExprPtr> args = {}) {
    return make_expr<BuiltinExpr>(k, std::move(args));
}

ExprPtr make_seq(std::vector<ExprPtr> items) {
    return make_expr<SequenceExpr>(std::move(items));
}

ExprPtr make_proto(ExprPtr body) {
    return make_expr<ValueExpr>(AstValue(AstProtoVal{std::move(body)}));
}

ExprPtr make_intrinsic(AstIntrinsicSpec spec) {
    return make_expr<ValueExpr>(AstValue(IntrinsicVal{std::move(spec)}));
}

ExprPtr make_raw_bytes(std::string_view s) {
    RawBytes rb{1, std::vector<uint8_t>(s.begin(), s.end())};
    return make_expr<ValueExpr>(AstValue(std::move(rb)));
}

// Helper: evaluate an AST in a fresh RuntimeContext and return raw bytes + shape size/field count.
struct EvalSnapshot {
    uint64_t size = 0;
    uint32_t field_count = 0;
    std::vector<std::string> field_names;
    std::vector<uint8_t> bytes;

    bool operator==(const EvalSnapshot&) const = default;
};

EvalSnapshot eval_snapshot(const ExprPtr& ast) {
    Runtime::RuntimeContext rt;
    Eval::Evaluator evaluator(rt);
    Runtime::Value val = evaluator.run(ast);
    const auto* sl = val.shape();
    assert(sl != nullptr);
    EvalSnapshot snap;
    snap.size = sl->size;
    snap.field_count = sl->fields.count;
    const auto* arr = sl->fields.entries_begin();
    for (uint32_t i = 0; i < sl->fields.count; ++i) {
        snap.field_names.emplace_back(rt.symbols.name(arr[i].sym));
    }
    if (sl->size > 0 && val.ptr) {
        snap.bytes.assign(val.ptr, val.ptr + sl->size);
    }
    return snap;
}

uint64_t snapshot_u64(const EvalSnapshot& s) {
    assert(s.bytes.size() == 8);
    uint64_t v = 0;
    std::memcpy(&v, s.bytes.data(), 8);
    return v;
}

void collect_all_expr_ptrs(const Expr* e, std::unordered_set<const Expr*>& out);

void collect_all_expr_ptrs_val(const AstValue& av, std::unordered_set<const Expr*>& out) {
    if (const auto* ap = std::get_if<AstProtoVal>(&av.data)) {
        if (ap->ast) collect_all_expr_ptrs(ap->ast.get(), out);
    } else if (const auto* sv = std::get_if<StructVal>(&av.data)) {
        for (const auto& f : sv->fields) {
            collect_all_expr_ptrs_val(f.value, out);
        }
    }
}

void collect_all_expr_ptrs(const Expr* e, std::unordered_set<const Expr*>& out) {
    if (!e || !out.insert(e).second) return;
    if (const auto* ve = std::get_if<ValueExpr>(&e->node)) {
        collect_all_expr_ptrs_val(ve->value, out);
    } else if (const auto* seq = std::get_if<SequenceExpr>(&e->node)) {
        for (const auto& item : seq->items) collect_all_expr_ptrs(item.get(), out);
    } else if (const auto* b = std::get_if<BuiltinExpr>(&e->node)) {
        for (const auto& arg : b->args) collect_all_expr_ptrs(arg.get(), out);
    }
}

void assert_summaries_in_root(const Opt::ConstPropResult& res) {
    std::unordered_set<const Expr*> live;
    collect_all_expr_ptrs(res.root.get(), live);
    for (const auto& [ptr, _] : res.expr_summaries) {
        assert(live.contains(ptr));
    }
}

// 1. All 6 Intrinsic classes + eval(ast) == eval(opt(ast))
void test_intrinsics_and_constant_folding() {
    // Frame binds lhs=40, rhs=2, computes add -> 42, bitnot, cmp, cast, bytes_concat
    auto add_proto = make_intrinsic(AstIntBinOp{IntBinKind::Add, 8, "lhs", "rhs"});
    auto cmp_proto = make_intrinsic(AstCmpOp{CmpKind::SLt, 8, "lhs", "rhs"});
    auto cast_proto = make_intrinsic(AstCastOp{CastKind::Trunc, 8, 1, "lhs"});
    auto not_proto = make_intrinsic(AstIntUnaryOp{IntUnaryKind::BitNot, 1, "b"});
    auto concat_proto = make_intrinsic(AstRuntimeOp{RuntimeIntrinsicKind::BytesConcat});

    auto body = make_seq({
        make_bind("lhs", make_raw8(40)),
        make_bind("rhs", make_raw8(2)),
        make_bind("sum", make_builtin(BuiltinKind::Evaluate, {add_proto})),
        make_bind("lt", make_builtin(BuiltinKind::Evaluate, {cmp_proto})),
        make_bind("b", make_builtin(BuiltinKind::Evaluate, {cast_proto})),
        make_bind("nb", make_builtin(BuiltinKind::Evaluate, {not_proto})),
        make_break(make_deref_field("sum")),
    });

    auto root = make_deref(make_block(body));
    auto before = eval_snapshot(root);
    assert(snapshot_u64(before) == 42);

    auto res = Opt::const_propagation(root);
    assert(res.changed);
    assert(res.stats.intrinsic_evals >= 4);
    assert(res.stats.folded_constants >= 1);
    assert(eval_snapshot(res.root) == before);
    assert_summaries_in_root(res);

    // BytesConcat + SymbolInternBytes + SymbolByteLen
    auto sym_body = make_seq({
        make_bind("lhs", make_raw_bytes("hel")),
        make_bind("rhs", make_raw_bytes("lo")),
        make_bind("bytes", make_builtin(BuiltinKind::Evaluate, {concat_proto})),
        make_bind("sym", make_builtin(BuiltinKind::Evaluate,
                                      {make_intrinsic(AstRuntimeOp{RuntimeIntrinsicKind::SymbolInternBytes})})),
        make_break(make_builtin(BuiltinKind::Evaluate,
                                {make_intrinsic(AstRuntimeOp{RuntimeIntrinsicKind::SymbolByteLen})})),
    });
    auto sym_root = make_deref(make_block(sym_body));
    auto sym_before = eval_snapshot(sym_root);
    assert(snapshot_u64(sym_before) == 5);
    auto sym_res = Opt::const_propagation(sym_root);
    assert(sym_res.changed);
    assert(eval_snapshot(sym_res.root) == sym_before);
    assert_summaries_in_root(sym_res);
}

// 2. #block fallthrough closure order via SlotEntry::alloc_seq (with #drop + re-allocate)
void test_block_fallthrough_alloc_seq_order() {
    // Allocate a, b, c; drop a; allocate d -> live bound order MUST be [b, c, d]
    // matching runtime DynamicFrame::finish_frame_close sorting by offset().
    auto body = make_seq({
        make_bind("a", make_raw8(1)),
        make_bind("b", make_raw8(2)),
        make_bind("c", make_raw8(3)),
        make_builtin(BuiltinKind::Drop, {make_this_field("a")}),
        make_bind("d", make_raw8(4)),
        make_raw1(0), // fallthrough ignores sequence value, closes frame by alloc order
    });
    auto root = make_deref(make_block(body));
    auto before = eval_snapshot(root);
    assert(before.field_names == (std::vector<std::string>{"b", "c", "d"}));

    auto res = Opt::const_propagation(root);
    assert(eval_snapshot(res.root) == before);

    // Verify summary on `root` is a constant closed struct with exact field order [b, c, d].
    auto it = res.expr_summaries.find(res.root.get());
    assert(it != res.expr_summaries.end() && it->second.is_const());
    const auto* sl = it->second.shape_layout(res.rt->shapes);
    assert(sl && sl->fields.count == 3);
    const auto* arr = sl->fields.entries_begin();
    assert(res.rt->symbols.name(arr[0].sym) == "b");
    assert(res.rt->symbols.name(arr[1].sym) == "c");
    assert(res.rt->symbols.name(arr[2].sym) == "d");
    assert_summaries_in_root(res);
}

// 3. 0B ZST preserves distinct ShapeLayout* (never collapsed to unit_shape)
void test_zst_preserves_distinct_shape_layout() {
    // Construct a 0B tagged struct `{ __tag: unit }` via #block fallthrough.
    auto unit_val = make_expr<ValueExpr>(AstValue(RawBytes{1, {}}));
    auto tag_blk = make_deref(make_block(make_seq({
        make_bind("__my_tag", unit_val),
        unit_val,
    })));
    auto shape_expr = make_builtin(BuiltinKind::Shape, {tag_blk});

    auto before = eval_snapshot(tag_blk);
    assert(before.size == 0 && before.field_count == 1 && before.field_names[0] == "__my_tag");

    auto res = Opt::const_propagation(shape_expr);
    auto it = res.expr_summaries.find(res.root.get());
    assert(it != res.expr_summaries.end() && it->second.is_const());
    const auto& cv = std::get<Runtime::Value>(it->second.data);
    Runtime::PointerLayout p{};
    std::memcpy(&p, cv.ptr, sizeof(p));
    assert(res.rt->shapes.is_valid_shape_ptr(p));
    // Must NOT be collapsed to unit_shape!
    assert(p.addr != res.rt->shapes.unit_shape);
    const auto* sl = reinterpret_cast<const Runtime::ShapeLayout*>(p.addr);
    assert(sl->size == 0 && sl->fields.count == 1);
    assert(res.rt->symbols.name(sl->fields.entries_begin()[0].sym) == "__my_tag");
}

// 4. Constant #branch pruning & separation of evaluation and validation
void test_branch_pruning_and_purity_guards() {
    // 4a. Pure cond + pure dead arm -> folds directly to #evaluate(then) or ValueExpr(42)
    auto br_pure = make_builtin(BuiltinKind::Branch, {
        make_raw1(1),
        make_proto(make_raw8(42)),
        make_proto(make_raw8(99)),
    });
    auto before_pure = eval_snapshot(br_pure);
    assert(snapshot_u64(before_pure) == 42);
    auto res_pure = Opt::const_propagation(br_pure);
    assert(res_pure.changed);
    // Entire pure branch folds all the way to ValueExpr(42)!
    assert(std::holds_alternative<ValueExpr>(res_pure.root->node));
    assert(eval_snapshot(res_pure.root) == before_pure);

    // 4b. Impure cond (mutates slot x) + pure dead arm -> preserves cond side effect!
    auto impure_cond = make_seq({
        make_builtin(BuiltinKind::Write, {make_this_field("x"), make_raw8(77)}),
        make_raw1(1),
    });
    auto body_impure = make_seq({
        make_bind("x", make_raw8(10), /*is_mut=*/1),
        make_builtin(BuiltinKind::Branch, {
            impure_cond,
            make_proto(make_deref_field("x")),
            make_proto(make_raw8(0)),
        }),
        make_break(make_deref_field("x")),
    });
    auto root_impure = make_deref(make_block(body_impure));
    auto before_impure = eval_snapshot(root_impure);
    assert(snapshot_u64(before_impure) == 77);
    auto res_impure = Opt::const_propagation(root_impure);
    assert(res_impure.changed);
    assert(eval_snapshot(res_impure.root) == before_impure);
    assert_summaries_in_root(res_impure);

    // 4c. Dynamic branch where else-arm traps (Diverged) -> ok ⊔ Bottom == ok
    auto dyn_cond = make_builtin(BuiltinKind::Destroy, {make_builtin(BuiltinKind::Caller)});
    auto trap_arm = make_proto(make_deref(make_this_field("nonexistent"))); // DerefNullPtr -> Diverged
    auto ok_arm = make_proto(make_raw8(123));
    auto assert_br = make_builtin(BuiltinKind::Branch, {dyn_cond, ok_arm, trap_arm});
    Opt::ConstPropOptions opts;
    opts.analyze_only = true;
    auto res_div = Opt::const_propagation(assert_br, opts);
    auto dit = res_div.expr_summaries.find(assert_br.get());
    assert(dit != res_div.expr_summaries.end() && dit->second.is_const());
    const auto& dv = std::get<Runtime::Value>(dit->second.data);
    uint64_t val = 0;
    std::memcpy(&val, dv.ptr, 8);
    assert(val == 123);
    // Conditional branch DerefNullPtr must NOT emit an error or warning (assertion idiom).
    assert(res_div.diagnostics.empty());
}

// 5. #evaluate target constantization + self-recursion pre-degradation & cycle guard
void test_eval_target_constantization_and_self_recursion() {
    // 5a. Pure #deref(#field(#this, #fn)) as #evaluate target -> constantized to ValueExpr(AstProtoVal)
    auto fn_body = make_builtin(BuiltinKind::Write, {make_this_field("x"), make_raw8(55)});
    auto root = make_deref(make_block(make_seq({
        make_bind("x", make_raw8(1), /*is_mut=*/1),
        make_bind("fn", make_proto(fn_body)),
        make_builtin(BuiltinKind::Evaluate, {make_deref_field("fn")}),
        make_break(make_deref_field("x")),
    })));
    auto before = eval_snapshot(root);
    assert(snapshot_u64(before) == 55);
    auto res = Opt::const_propagation(root);
    assert(res.changed);
    assert(res.stats.folded_proto_targets >= 1);
    assert(eval_snapshot(res.root) == before);
    assert_summaries_in_root(res);

    // 5b. Self-recursive proto stored in slot `loop` calling `#evaluate(#deref(#field(#this, #loop)))`
    // Must terminate cleanly (no infinite recursion, no shared_ptr cycle) and preserve mut slot shape!
    auto dyn_cond = make_builtin(BuiltinKind::Destroy, {make_builtin(BuiltinKind::Caller)});
    auto loop_body = make_builtin(BuiltinKind::Branch, {
        dyn_cond,
        make_proto(make_seq({
            make_builtin(BuiltinKind::Write, {make_this_field("cnt"), make_raw8(2)}),
            make_builtin(BuiltinKind::Evaluate, {make_deref_field("loop")}),
        })),
        make_proto(make_deref_field("cnt")),
    });
    auto rec_root = make_deref(make_block(make_seq({
        make_bind("cnt", make_raw8(0), /*is_mut=*/1),
        make_bind("loop", make_proto(loop_body)),
        make_break(make_builtin(BuiltinKind::Evaluate, {make_deref_field("loop")})),
    })));
    Opt::ConstPropOptions opts;
    auto rec_res = Opt::const_propagation(rec_root, opts);
    assert(rec_res.root != nullptr);
    assert_summaries_in_root(rec_res);
    // Result of loop must keep raw8 shape (not degrade to Top), while value is non-const (ShapedValue).
    auto rit = rec_res.expr_summaries.find(rec_res.root.get());
    assert(rit != rec_res.expr_summaries.end());
    assert(!rit->second.is_const());
    assert(rit->second.shape_layout(rec_res.rt->shapes) ==
           reinterpret_cast<const Runtime::ShapeLayout*>(rec_res.rt->shapes.raw8_shape));
}

// 6. Diagnostics, TrapPolicy, and uncalled #new coroutine body coverage
void test_diagnostics_and_trap_policy() {
    // Unconditional division by zero at branch_depth == 0
    auto div_proto = make_intrinsic(AstIntBinOp{IntBinKind::SDiv, 8, "lhs", "rhs"});
    auto div_zero = make_deref(make_block(make_seq({
        make_bind("lhs", make_raw8(10)),
        make_bind("rhs", make_raw8(0)),
        make_break(make_builtin(BuiltinKind::Evaluate, {div_proto})),
    })));

    {
        Opt::ConstPropOptions opts;
        opts.trap_policy = Opt::TrapPolicy::PreserveRuntimeTrap;
        auto res = Opt::const_propagation(div_zero, opts);
        assert(res.diagnostics.empty());
    }
    {
        Opt::ConstPropOptions opts;
        opts.trap_policy = Opt::TrapPolicy::WarnOnGuaranteedTrap;
        auto res = Opt::const_propagation(div_zero, opts);
        assert(res.diagnostics.size() == 1);
        assert(res.diagnostics[0].severity == Opt::Diagnostic::Severity::Warning);
        assert(res.diagnostics[0].kind == Opt::Diagnostic::Kind::DivByZero);
    }
    {
        Opt::ConstPropOptions opts;
        opts.trap_policy = Opt::TrapPolicy::RejectUnconditional;
        auto res = Opt::const_propagation(div_zero, opts);
        assert(res.diagnostics.size() == 1);
        assert(res.diagnostics[0].severity == Opt::Diagnostic::Severity::Error);
        assert(res.diagnostics[0].kind == Opt::Diagnostic::Kind::DivByZero);
    }

    // Uncalled #new coroutine body: runs at branch_depth == 1, so RejectUnconditional warns (not Error)
    // on high-confidence bugs like WriteToImmutable, and still folds constants inside it!
    auto coro_body = make_seq({
        make_bind("immut", make_raw8(1), /*is_mut=*/0),
        make_builtin(BuiltinKind::Write, {make_this_field("immut"), make_raw8(2)}),
    });
    auto new_coro = make_builtin(BuiltinKind::New, {
        make_proto(coro_body), make_raw8(4096), make_raw8(4096),
    });
    Opt::ConstPropOptions strict;
    strict.trap_policy = Opt::TrapPolicy::RejectUnconditional;
    auto coro_res = Opt::const_propagation(new_coro, strict);
    assert(coro_res.diagnostics.size() == 1);
    assert(coro_res.diagnostics[0].severity == Opt::Diagnostic::Severity::Warning);
    assert(coro_res.diagnostics[0].kind == Opt::Diagnostic::Kind::WriteToImmutable);
}

// 7. Partial ShapedValue sparse known_fields across dynamic #branch join
void test_sparse_shaped_known_fields_join() {
    // Two branches produce structs `{ a: 10, b: 1 }` vs `{ a: 10, b: 2 }` -> joined struct has
    // known_fields = [(0, const 10)], field 1 unknown; reading `.a` still folds to 10!
    auto dyn_cond = make_builtin(BuiltinKind::Destroy, {make_builtin(BuiltinKind::Caller)});
    auto make_pair = [](uint64_t a, uint64_t b) {
        return make_deref(make_block(make_seq({
            make_bind("a", make_raw8(a)),
            make_bind("b", make_raw8(b)),
            make_raw1(0),
        })));
    };
    auto br = make_builtin(BuiltinKind::Branch, {
        dyn_cond,
        make_proto(make_pair(10, 1)),
        make_proto(make_pair(10, 2)),
    });
    auto root = make_deref(make_block(make_seq({
        make_bind("p", br),
        make_break(make_deref(make_builtin(BuiltinKind::Field, {make_this_field("p"), make_symbol_expr("a")}))),
    })));

    Opt::ConstPropOptions opts;
    opts.analyze_only = true;
    auto res = Opt::const_propagation(root, opts);
    auto it = res.expr_summaries.find(root.get());
    assert(it != res.expr_summaries.end() && it->second.is_const());
    const auto& cv = std::get<Runtime::Value>(it->second.data);
    uint64_t val = 0;
    std::memcpy(&val, cv.ptr, 8);
    assert(val == 10);
}

// 8. FieldMapInsert + FieldMapCount + InternShape (FieldMap non-reifiable skips fold, downstream folds!)
void test_field_map_and_intern_shape_intrinsics() {
    auto fm_empty = make_intrinsic(AstRuntimeOp{RuntimeIntrinsicKind::FieldMapEmpty});
    auto fm_insert = make_intrinsic(AstRuntimeOp{RuntimeIntrinsicKind::FieldMapInsert});
    auto fm_count = make_intrinsic(AstRuntimeOp{RuntimeIntrinsicKind::FieldMapCount});

    auto raw8_shape_expr = make_builtin(BuiltinKind::Shape, {make_raw8(0)});
    auto inner_count = make_builtin(BuiltinKind::Block, {
        make_proto(make_break(make_builtin(BuiltinKind::Evaluate, {fm_count}))),
        make_raw1(0),
        make_symbol_expr("map"),
        make_deref_field("map2"),
        make_raw1(0),
    });
    auto root = make_deref(make_block(make_seq({
        make_bind("map", make_builtin(BuiltinKind::Evaluate, {fm_empty})),
        make_bind("sym", make_symbol_expr("x")),
        make_bind("ptr", raw8_shape_expr),
        make_bind("map2", make_builtin(BuiltinKind::Evaluate, {fm_insert})),
        make_break(make_deref(inner_count)),
    })));

    auto before = eval_snapshot(root);
    assert(snapshot_u64(before) == 1);
    auto res = Opt::const_propagation(root);
    assert(res.changed);
    assert(eval_snapshot(res.root) == before);
    assert_summaries_in_root(res);
}

// 9. #allocate + #write first-init on immutable slot + WriteShapeMismatch diagnostic
void test_allocate_init_and_shape_mismatch() {
    auto raw8_shape = make_builtin(BuiltinKind::Shape, {make_raw8(0)});
    auto root = make_deref(make_block(make_seq({
        make_bind("p", make_builtin(BuiltinKind::Allocate, {raw8_shape, make_raw1(0)})),
        // First write to uninitialized immutable slot is legal and transitions it to Live!
        make_builtin(BuiltinKind::Write, {make_deref_field("p"), make_raw8(88)}),
        make_break(make_deref(make_deref_field("p"))),
    })));
    auto before = eval_snapshot(root);
    assert(snapshot_u64(before) == 88);
    auto res = Opt::const_propagation(root);
    assert(res.diagnostics.empty());
    assert(eval_snapshot(res.root) == before);
    assert_summaries_in_root(res);

    // WriteShapeMismatch: writing raw1 into raw8 slot
    auto bad_write = make_deref(make_block(make_seq({
        make_bind("x", make_raw8(1), /*is_mut=*/1),
        make_builtin(BuiltinKind::Write, {make_this_field("x"), make_raw1(1)}),
        make_break(make_deref_field("x")),
    })));
    auto bad_res = Opt::const_propagation(bad_write);
    assert(bad_res.diagnostics.size() == 1);
    assert(bad_res.diagnostics[0].kind == Opt::Diagnostic::Kind::WriteShapeMismatch);
}

// 10. #branch impure dead arm preservation, both-arms-impure guard, and invalid dead-arm validation guard
void test_branch_impure_arms_and_validation_guard() {
    // 10a. Pure cond=1, pure then, impure else (mutates x) -> else side effect preserved!
    auto impure_else = make_seq({
        make_builtin(BuiltinKind::Write, {make_this_field("x"), make_raw8(99)}),
        make_proto(make_raw8(0)),
    });
    auto root_a = make_deref(make_block(make_seq({
        make_bind("x", make_raw8(1), /*is_mut=*/1),
        make_builtin(BuiltinKind::Branch, {
            make_raw1(1),
            make_proto(make_raw8(42)),
            impure_else,
        }),
        make_break(make_deref_field("x")),
    })));
    auto before_a = eval_snapshot(root_a);
    assert(snapshot_u64(before_a) == 99);
    auto res_a = Opt::const_propagation(root_a);
    assert(eval_snapshot(res_a.root) == before_a);
    assert_summaries_in_root(res_a);

    // 10b. Both then_expr and else_expr impure -> must preserve #branch order!
    auto impure_then = make_seq({
        make_builtin(BuiltinKind::Write, {make_this_field("x"), make_raw8(10)}),
        make_proto(make_deref_field("x")),
    });
    auto impure_else2 = make_seq({
        make_builtin(BuiltinKind::Write, {make_this_field("x"), make_raw8(20)}),
        make_proto(make_raw8(0)),
    });
    auto root_b = make_deref(make_block(make_seq({
        make_bind("x", make_raw8(1), /*is_mut=*/1),
        make_break(make_builtin(BuiltinKind::Branch, {
            make_raw1(1),
            impure_then,
            impure_else2,
        })),
    })));
    auto before_b = eval_snapshot(root_b);
    assert(snapshot_u64(before_b) == 20);
    auto res_b = Opt::const_propagation(root_b);
    assert(res_b.stats.folded_branches == 0);
    assert(eval_snapshot(res_b.root) == before_b);

    // 10c. Dead arm is NOT prototype_shape (raw8 instead of Proto) -> must NOT fold away trap!
    auto bad_dead = make_builtin(BuiltinKind::Branch, {
        make_raw1(1),
        make_proto(make_raw8(42)),
        make_raw8(99), // runtime must trap because else arm is not Prototype!
    });
    Opt::ConstPropOptions opts;
    opts.trap_policy = Opt::TrapPolicy::PreserveRuntimeTrap;
    auto res_c = Opt::const_propagation(bad_dead, opts);
    assert(res_c.stats.folded_branches == 0);
    expect_throws([&] { eval_snapshot(res_c.root); }, "bad dead arm branch trap preserved");
}

// 11. Shared DAG #branch visited with both cond=1 and cond=0 merges to KeepOriginal
void test_shared_dag_branch_monotonic_merge() {
    auto shared_br = make_builtin(BuiltinKind::Branch, {
        make_deref_field("flag"),
        make_proto(make_raw8(100)),
        make_proto(make_raw8(200)),
    });
    auto call1 = make_builtin(BuiltinKind::Block, {
        make_proto(make_break(shared_br)),
        make_raw1(0),
        make_symbol_expr("flag"), make_raw1(1), make_raw1(0),
    });
    auto call2 = make_builtin(BuiltinKind::Block, {
        make_proto(make_break(shared_br)),
        make_raw1(0),
        make_symbol_expr("flag"), make_raw1(0), make_raw1(0),
    });
    auto root = make_deref(make_block(make_seq({
        make_bind("r1", make_deref(call1)),
        make_bind("r2", make_deref(call2)),
        make_raw1(0),
    })));
    auto before = eval_snapshot(root);
    auto res = Opt::const_propagation(root);
    assert(res.stats.folded_branches == 0);
    assert(eval_snapshot(res.root) == before);
    assert_summaries_in_root(res);

    // Disabled pass returns exact pointer
    Opt::ConstPropOptions off;
    off.enabled = false;
    auto off_res = Opt::const_propagation(root, off);
    assert(off_res.root.get() == root.get() && !off_res.changed);
}

} // namespace

int main() {
    test_intrinsics_and_constant_folding();
    test_block_fallthrough_alloc_seq_order();
    test_zst_preserves_distinct_shape_layout();
    test_branch_pruning_and_purity_guards();
    test_eval_target_constantization_and_self_recursion();
    test_diagnostics_and_trap_policy();
    test_sparse_shaped_known_fields_join();
    test_field_map_and_intern_shape_intrinsics();
    test_allocate_init_and_shape_mismatch();
    test_branch_impure_arms_and_validation_guard();
    test_shared_dag_branch_monotonic_merge();
    std::cout << "test_ast_const_prop: all 11 test suites passed!\n";
    return 0;
}
