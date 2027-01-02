#include "../ast/AstCodec.h"
#include "../utility/Overloaded.h"
#include "TestHelpers.h"

#include <cassert>
#include <cstdint>
#include <iostream>
#include <string>
#include <tuple>
#include <variant>
#include <vector>

using namespace reverSilly::Lang::Ast;

namespace {

using reverSilly::Lang::TestHelpers::expect_throws;
using reverSilly::Lang::Utility::Overloaded;

template <class... Ts>
using overloaded = Overloaded<Ts...>;

bool eq_shape(const AstShape& a, const AstShape& b);
bool eq_value(const AstValue& a, const AstValue& b);
bool eq_expr(const ExprPtr& a, const ExprPtr& b);

template <class T, class Pred>
bool eq_vec(const std::vector<T>& a, const std::vector<T>& b, Pred pred) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (!pred(a[i], b[i])) return false;
    return true;
}

bool eq_shape(const AstShape& a, const AstShape& b) {
    return a.size == b.size && a.align == b.align &&
           eq_vec(a.fields, b.fields, [](const AstField& x, const AstField& y) {
               return std::tie(x.name, x.offset, x.mutability) == std::tie(y.name, y.offset, y.mutability) &&
                      eq_shape(x.shape, y.shape);
           });
}

bool eq_intrinsic(const AstIntrinsicSpec& a, const AstIntrinsicSpec& b) {
    if (a.index() != b.index()) return false;
    return std::visit(overloaded{
        [&](const AstIntBinOp& x) { auto& y = std::get<AstIntBinOp>(b); return std::tie(x.op, x.width, x.lhs, x.rhs) == std::tie(y.op, y.width, y.lhs, y.rhs); },
        [&](const AstIntUnaryOp& x) { auto& y = std::get<AstIntUnaryOp>(b); return std::tie(x.op, x.width, x.src) == std::tie(y.op, y.width, y.src); },
        [&](const AstFloatBinOp& x) { auto& y = std::get<AstFloatBinOp>(b); return std::tie(x.op, x.width, x.lhs, x.rhs) == std::tie(y.op, y.width, y.lhs, y.rhs); },
        [&](const AstCastOp& x) { auto& y = std::get<AstCastOp>(b); return std::tie(x.op, x.from_width, x.to_width, x.src) == std::tie(y.op, y.from_width, y.to_width, y.src); },
        [&](const AstCmpOp& x) { auto& y = std::get<AstCmpOp>(b); return std::tie(x.op, x.width, x.lhs, x.rhs) == std::tie(y.op, y.width, y.lhs, y.rhs); },
        [&](const AstRuntimeOp& x) { return x.op == std::get<AstRuntimeOp>(b).op; },
    }, a);
}

bool eq_value(const AstValue& a, const AstValue& b) {
    if (a.data.index() != b.data.index()) return false;
    return std::visit(overloaded{
        [&](const RawBytes& x) { auto& y = std::get<RawBytes>(b.data); return x.align == y.align && x.bytes == y.bytes; },
        [&](const SymbolVal& x) { return x.name == std::get<SymbolVal>(b.data).name; },
        [&](const ShapeVal& x) { return eq_shape(x.shape, std::get<ShapeVal>(b.data).shape); },
        [&](const AstProtoVal& x) { return eq_expr(x.ast, std::get<AstProtoVal>(b.data).ast); },
        [&](const IntrinsicVal& x) { return eq_intrinsic(x.spec, std::get<IntrinsicVal>(b.data).spec); },
        [&](const FfiExternVal& x) { auto& y = std::get<FfiExternVal>(b.data); return std::tie(x.lib_name, x.symbol_name, x.cc) == std::tie(y.lib_name, y.symbol_name, y.cc) && eq_shape(x.args, y.args) && eq_shape(x.ret, y.ret); },
        [&](const FfiBindPtrVal& x) { auto& y = std::get<FfiBindPtrVal>(b.data); return std::tie(x.fn_slot, x.cc) == std::tie(y.fn_slot, y.cc) && eq_shape(x.args, y.args) && eq_shape(x.ret, y.ret); },
        [&](const StructVal& x) { auto& y = std::get<StructVal>(b.data); return x.size == y.size && x.align == y.align && eq_vec(x.fields, y.fields, [](const AstStructField& f1, const AstStructField& f2) { return std::tie(f1.name, f1.offset, f1.mutability) == std::tie(f2.name, f2.offset, f2.mutability) && eq_value(f1.value, f2.value); }); },
    }, a.data);
}

bool eq_expr(const ExprPtr& a, const ExprPtr& b) {
    if (!a || !b) return !a && !b;
    if (a->node.index() != b->node.index()) return false;
    return std::visit(overloaded{
        [&](const BuiltinExpr& x) { auto& y = std::get<BuiltinExpr>(b->node); return x.kind == y.kind && eq_vec(x.args, y.args, eq_expr); },
        [&](const SequenceExpr& x) { return eq_vec(x.items, std::get<SequenceExpr>(b->node).items, eq_expr); },
        [&](const ValueExpr& x) { return eq_value(x.value, std::get<ValueExpr>(b->node).value); },
    }, a->node);
}

void test_all_variants_roundtrip() {
    AstShape raw8{8, 8, {}};
    AstShape pair_shape{
        16, 8,
        {
            AstField{"a", 0, raw8, 0},
            AstField{"b", 8, raw8, 1},
        }};

    ExprPtr inner_body = make_expr<BuiltinExpr>(
        BuiltinKind::Break,
        std::vector<ExprPtr>{make_symbol_expr("inner_result")});

    StructVal nested_struct{
        16, 8,
        {
            AstStructField{"raw", 0, AstValue{RawBytes{4, {0xDE, 0xAD, 0xBE, 0xEF}}}, 1},
            AstStructField{"sym", 8, AstValue{SymbolVal{"hello_world"}}, 0},
        }};

    std::vector<ExprPtr> items;
    items.push_back(make_symbol_expr("alpha"));
    items.push_back(make_expr<BuiltinExpr>(BuiltinKind::This, std::vector<ExprPtr>{}));
    items.push_back(make_expr<ValueExpr>(AstValue{RawBytes{1, {1, 2, 3, 0, 255}}}));
    items.push_back(make_expr<ValueExpr>(AstValue{SymbolVal{"my_sym"}}));
    items.push_back(make_expr<ValueExpr>(AstValue{ShapeVal{pair_shape}}));
    items.push_back(make_expr<ValueExpr>(AstValue{AstProtoVal{inner_body}}));
    items.push_back(make_expr<ValueExpr>(AstValue{IntrinsicVal{AstIntBinOp{IntBinKind::SDiv, 8, "lhs", "rhs"}}}));
    items.push_back(make_expr<ValueExpr>(AstValue{IntrinsicVal{AstIntUnaryOp{IntUnaryKind::BitNot, 4, "src"}}}));
    items.push_back(make_expr<ValueExpr>(AstValue{IntrinsicVal{AstFloatBinOp{FloatBinKind::Mul, 8, "x", "y"}}}));
    items.push_back(make_expr<ValueExpr>(AstValue{IntrinsicVal{AstCastOp{CastKind::SIToFP, 4, 8, "v"}}}));
    items.push_back(make_expr<ValueExpr>(AstValue{IntrinsicVal{AstCmpOp{CmpKind::SLt, 8, "l", "r"}}}));
    items.push_back(make_expr<ValueExpr>(AstValue{IntrinsicVal{AstRuntimeOp{RuntimeIntrinsicKind::InternShape}}}));
    items.push_back(make_expr<ValueExpr>(AstValue{IntrinsicVal{AstRuntimeOp{RuntimeIntrinsicKind::FieldMapCount}}}));
    items.push_back(make_expr<ValueExpr>(AstValue{IntrinsicVal{AstRuntimeOp{RuntimeIntrinsicKind::BytesConcat}}}));
    items.push_back(make_expr<ValueExpr>(AstValue{FfiExternVal{"libc.so.6", "puts", pair_shape, raw8, "c"}}));
    items.push_back(make_expr<ValueExpr>(AstValue{FfiBindPtrVal{"fn_ptr", pair_shape, raw8, "c"}}));
    items.push_back(make_expr<ValueExpr>(AstValue{nested_struct}));

    ExprPtr root = make_expr<SequenceExpr>(std::move(items));

    std::vector<uint8_t> bytes = serialize(root);
    assert(bytes.size() > 12);

    ExprPtr decoded = deserialize(bytes);
    assert(eq_expr(root, decoded));
}

void test_dag_sharing_preserved() {
    ExprPtr shared_leaf = make_expr<BuiltinExpr>(
        BuiltinKind::Field,
        std::vector<ExprPtr>{
            make_expr<BuiltinExpr>(BuiltinKind::This, std::vector<ExprPtr>{}),
            make_symbol_expr("shared_slot"),
        });

    ExprPtr proto_holder = make_expr<ValueExpr>(AstValue{AstProtoVal{shared_leaf}});

    ExprPtr root = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        shared_leaf,
        make_expr<BuiltinExpr>(BuiltinKind::Deref, std::vector<ExprPtr>{shared_leaf}),
        proto_holder,
    });

    std::vector<uint8_t> bytes = serialize(root);
    ExprPtr decoded = deserialize(bytes);
    assert(eq_expr(root, decoded));

    const auto& seq = std::get<SequenceExpr>(decoded->node);
    assert(seq.items.size() == 3);
    const ExprPtr& ref0 = seq.items[0];
    const ExprPtr& ref1 = std::get<BuiltinExpr>(seq.items[1]->node).args[0];
    const ExprPtr& ref2 = std::get<AstProtoVal>(std::get<ValueExpr>(seq.items[2]->node).value.data).ast;

    assert(ref0.get() == ref1.get());
    assert(ref0.get() == ref2.get());
}

void test_error_cases() {
    expect_throws([] { (void)serialize(ExprPtr{}); }, "null root serialize");

    std::vector<uint8_t> empty;
    expect_throws([&] { (void)deserialize(empty); }, "empty bytes");

    ExprPtr simple = make_symbol_expr("ok");
    std::vector<uint8_t> valid = serialize(simple);

    // Bad magic
    std::vector<uint8_t> bad_magic = valid;
    bad_magic[0] = 'X';
    expect_throws([&] { (void)deserialize(bad_magic); }, "bad magic");

    // Wrong version
    std::vector<uint8_t> bad_ver = valid;
    bad_ver[8] = 99;
    expect_throws([&] { (void)deserialize(bad_ver); }, "wrong version");

    // Truncated payload
    std::vector<uint8_t> truncated(valid.begin(), valid.begin() + 14);
    expect_throws([&] { (void)deserialize(truncated); }, "truncated payload");

    // Trailing garbage
    std::vector<uint8_t> trailing = valid;
    trailing.push_back(0x42);
    expect_throws([&] { (void)deserialize(trailing); }, "trailing bytes");
}

} // namespace

int main() {
    test_all_variants_roundtrip();
    test_dag_sharing_preserved();
    test_error_cases();
    std::cout << "test_ast_codec: all tests passed.\n";
    return 0;
}
