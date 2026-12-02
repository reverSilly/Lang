#include "../ast/Ast.h"
#include "../ast/AstPrinter.h"
#include "../eval/Capabilities.h"
#include "../eval/Evaluator.h"
#include "../runtime/Runtime.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

using namespace reverSilly::Lang;

namespace {

size_t count_substr(std::string_view hay, std::string_view needle) {
    size_t cnt = 0;
    size_t pos = 0;
    while ((pos = hay.find(needle, pos)) != std::string_view::npos) {
        ++cnt;
        pos += needle.size();
    }
    return cnt;
}

Ast::ExprPtr make_raw8_expr(uint64_t v) {
    Ast::RawBytes rb;
    rb.align = 8;
    rb.bytes.resize(8);
    std::memcpy(rb.bytes.data(), &v, 8);
    return Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(std::move(rb)));
}

void test_symmetric_value_pooling_and_inlining() {
    Ast::AstShape raw8{8, 8, {}};
    Ast::AstShape pair_shape{
        16, 8,
        {
            Ast::AstField{"a", 0, raw8, 0},
            Ast::AstField{"b", 8, raw8, 1},
        }};

    // Used twice (via shared_body + structurally identical cloned_body) -> must be pooled as @vN
    Ast::ExprPtr shared_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::This, std::vector<Ast::ExprPtr>{}),
        Ast::make_expr<Ast::BuiltinExpr>(
            Ast::BuiltinKind::Break, std::vector<Ast::ExprPtr>{make_raw8_expr(42)}),
    });
    Ast::ExprPtr cloned_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::This, std::vector<Ast::ExprPtr>{}),
        Ast::make_expr<Ast::BuiltinExpr>(
            Ast::BuiltinKind::Break, std::vector<Ast::ExprPtr>{make_raw8_expr(42)}),
    });

    // Used only once -> must stay inline (not pooled)
    Ast::ExprPtr single_use_proto = Ast::make_expr<Ast::ValueExpr>(
        Ast::AstValue{Ast::AstProtoVal{Ast::make_symbol_expr("inline_only")}});

    auto make_mod_struct = [&]() {
        Ast::StructVal sv;
        sv.size = 16;
        sv.align = 8;
        sv.fields.push_back(Ast::AstStructField{
            "add", 0,
            Ast::AstValue{Ast::IntrinsicVal{Ast::AstIntBinOp{Ast::IntBinKind::Add, 8, "lhs", "rhs"}}},
            0});
        sv.fields.push_back(Ast::AstStructField{
            "body", 8, Ast::AstValue{Ast::AstProtoVal{shared_body}}, 1});
        return Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(std::move(sv)));
    };

    Ast::ExprPtr root = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        Ast::make_symbol_expr("alpha"),
        Ast::make_symbol_expr("alpha"), // atomic -> always inline even when repeated
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue{Ast::RawBytes{1, {}}}),
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue{Ast::RawBytes{1, {'h', 'i'}}}),
        // ShapeVal repeated twice -> pooled symmetrically into @vN
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue{Ast::ShapeVal{pair_shape}}),
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue{Ast::ShapeVal{pair_shape}}),
        // AstProtoVal repeated -> pooled symmetrically into @vN
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue{Ast::AstProtoVal{shared_body}}),
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue{Ast::AstProtoVal{cloned_body}}),
        // Single-use AstProtoVal -> stays inline
        single_use_proto,
        // Single-use IntrinsicVal / FfiExternVal / FfiBindPtrVal -> stay inline
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue{Ast::IntrinsicVal{Ast::AstRuntimeOp{Ast::RuntimeIntrinsicKind::FieldMapCount}}}),
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue{Ast::FfiExternVal{"libc.so.6", "puts", pair_shape, raw8, "c"}}),
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue{Ast::FfiBindPtrVal{"fn_ptr", pair_shape, raw8, "c"}}),
        // StructVal repeated twice -> pooled symmetrically into @vN
        make_mod_struct(),
        make_mod_struct(),
    });

    std::string text = Ast::to_text(root);
    assert(text.find("! Core AST (") != std::string::npos);
    assert(text.find("! --- Values ---") != std::string::npos);
    assert(text.find("! --- Root ---") != std::string::npos);
    assert(text.find("sym(alpha)") != std::string::npos);
    assert(text.find("unit") != std::string::npos);
    assert(text.find("bytes(\"hi\")") != std::string::npos);
    assert(text.find("intrinsic add(w=8, lhs=lhs, rhs=rhs)") != std::string::npos);
    assert(text.find("intrinsic field_map.count") != std::string::npos);
    assert(text.find("ffi_extern(lib=\"libc.so.6\", sym=\"puts\", cc=\"c\"") != std::string::npos);
    assert(text.find("ffi_bind_ptr(slot=fn_ptr, cc=\"c\"") != std::string::npos);
    assert(text.find("#break(raw8(42))") != std::string::npos);

    // Symmetric pooling: pair_shape (x2), shared_body proto (x3), mod_struct (x2) -> 3 pooled @vN entries.
    assert(text.find("pooled_values=3)") != std::string::npos);
    assert(count_substr(text, "! ref=2 ! shape(16, 8) { a@0:shape(8, 8), b@8[mut]:shape(8, 8) }") == 1);
    assert(count_substr(text, "! ref=3 ! proto {") == 1);
    assert(count_substr(text, "} ! end @v") == 1);
    assert(count_substr(text, "! ref=2 ! struct(size=16, align=8)") == 1);
    // Single-use proto stays inline in Root.
    assert(text.find("proto { sym(inline_only) }") != std::string::npos);
}

void test_annotate_expr_hook() {
    Ast::ExprPtr blk = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Block,
        std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue{Ast::AstProtoVal{Ast::make_symbol_expr("ok")}}),
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue{Ast::RawBytes{1, {0}}}),
        });

    Ast::AstPrintOptions opts;
    opts.annotate_expr = [&](const Ast::Expr* e) -> std::string {
        return (e == blk.get()) ? "StaticFrame" : "";
    };
    std::string text = Ast::to_text(blk, opts);
    assert(text.find("#block(proto { sym(ok) }, raw1(0x00)) /* StaticFrame */") != std::string::npos);
}

void test_canonical_index_labels() {
    auto shared = Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::This, std::vector<Ast::ExprPtr>{});
    auto r = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue{Ast::AstProtoVal{shared}}),
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue{Ast::AstProtoVal{shared}}),
    });
    auto idx = Ast::AstIndex::build(r);
    auto pid = idx->ast_proto_id(shared.get());
    assert(pid && *pid >= 1);
    Ast::AstPrintOptions po;
    po.index = idx.get();
    std::string txt = Ast::to_text(r, po);
    assert(txt.find("@v" + std::to_string(*pid) + " = ! ref=2 ! proto") != std::string::npos);
}

void test_capability_ast_to_text() {
    Runtime::RuntimeContext rt;
    Eval::install_all_capabilities(rt);
    Eval::Evaluator ev(rt);

    Runtime::PointerLayout caps_ptr = rt.current_frame()->field(rt.symbols.intern("capabilities"));
    Runtime::PointerLayout ast_mod = rt.field(caps_ptr, rt.symbols.intern("ast"));
    uint64_t new_arena_p = rt.as<uint64_t>(rt.deref(rt.field(ast_mod, rt.symbols.intern("new_arena"))));
    uint64_t word_p = rt.as<uint64_t>(rt.deref(rt.field(ast_mod, rt.symbols.intern("word"))));
    uint64_t to_text_p = rt.as<uint64_t>(rt.deref(rt.field(ast_mod, rt.symbols.intern("to_text"))));
    uint64_t destroy_arena_p = rt.as<uint64_t>(rt.deref(rt.field(ast_mod, rt.symbols.intern("destroy_arena"))));

    Runtime::ConstructingFrame* rf = rt.current_frame();
    Runtime::Value arena_val = ev.eval_proto_sync(new_arena_p);
    rf->bind(rt.symbols.intern("arena"), rt.allocate_val(arena_val, false)->pointer());
    rf->bind(
        rt.symbols.intern("sym"),
        rt.allocate_val(rt.make_symbol(rt.symbols.intern("hello_text")), false)->pointer());
    Runtime::Value ast_handle = ev.eval_proto_sync(word_p);
    rf->bind(rt.symbols.intern("ast"), rt.allocate_val(ast_handle, false)->pointer());

    Runtime::Value text_val = ev.eval_proto_sync(to_text_p);
    auto span = rt.bytes(text_val);
    std::string_view sv(reinterpret_cast<const char*>(span.data()), span.size());
    assert(sv.find("! Core AST (unique_exprs=1, unique_values=1, pooled_values=0)") != std::string_view::npos);
    assert(sv.find("sym(hello_text)") != std::string_view::npos);

    (void)ev.eval_proto_sync(destroy_arena_p);
}

} // namespace

int main() {
    test_symmetric_value_pooling_and_inlining();
    test_annotate_expr_hook();
    test_canonical_index_labels();
    test_capability_ast_to_text();
    std::cout << "All AstPrinter tests passed!" << std::endl;
    return 0;
}
