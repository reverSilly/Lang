#include "../backend/LlvmBackend.h"
#include "../eval/Capabilities.h"
#include "../eval/Evaluator.h"
#include "../runtime/Runtime.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>

using namespace reverSilly::Lang;

static Ast::ExprPtr make_raw1_expr(uint8_t v) {
    Ast::RawBytes rb;
    rb.align = 1;
    rb.bytes = {v};
    return Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(std::move(rb)));
}

static Ast::ExprPtr make_raw8_expr(uint64_t v) {
    Ast::RawBytes rb;
    rb.align = 8;
    rb.bytes.resize(8);
    std::memcpy(rb.bytes.data(), &v, 8);
    return Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(std::move(rb)));
}

static void test_cpp_api() {
    if (!Backend::llvm_backend_available()) {
        assert(Backend::llvm_backend_version().empty());
        bool threw = false;
        try {
            auto ast = Ast::make_expr<Ast::WordExpr>("hello");
            (void)Backend::emit_llvm(ast);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        assert(threw);
        return;
    }

    assert(!Backend::llvm_backend_version().empty());

    // 1. Sequence + literals (mark/reset across dropped statements)
    auto seq_ast = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::WordExpr>("ignored"),
        make_raw8_expr(42),
    });

    Backend::LlvmEmitOptions ir_opts;
    ir_opts.kind = Backend::LlvmEmitKind::Ir;
    ir_opts.opt_level = 0;
    Backend::LlvmEmitResult ir_res = Backend::emit_llvm(seq_ast, ir_opts);
    assert(ir_res.kind == Backend::LlvmEmitKind::Ir);
    assert(ir_res.format == "llvm_ir");
    std::string ir_str(reinterpret_cast<const char*>(ir_res.bytes.data()), ir_res.bytes.size());
    assert(ir_str.find("@lang_user_main") != std::string::npos);
    assert(ir_str.find("@lang_rt_scratch_mark") != std::string::npos);
    assert(ir_str.find("@lang_rt_scratch_reset") != std::string::npos);
    assert(ir_str.find("@lang_rt_scratch_commit") != std::string::npos);
    assert(ir_str.find("@lang_rt_scratch_push") != std::string::npos);
    assert(ir_str.find("@lang_rt_shape_raw8") != std::string::npos);

    // 2. Native IntrinsicVal (add/icmp) + FfiExternVal (libffi registration) + #branch + #block + #break
    Ast::AstShape raw8_sh{8, 8, {}};
    Ast::AstShape unit_sh{0, 1, {}};
    Ast::AstShape args_1_u64{8, 8, {{"0", 0, raw8_sh, 0}}};

    auto add_intrinsic = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
        Ast::IntrinsicVal{Ast::AstIntBinOp{Ast::IntBinKind::Add, 8, "lhs", "rhs"}}));
    auto slt_intrinsic = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
        Ast::IntrinsicVal{Ast::AstCmpOp{Ast::CmpKind::SLt, 8, "lhs", "rhs"}}));
    auto ffi_malloc = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
        Ast::FfiExternVal{"", "malloc", args_1_u64, raw8_sh, "c"}));
    auto ffi_free = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
        Ast::FfiExternVal{"", "free", args_1_u64, unit_sh, "c"}));

    auto then_body = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Break, std::vector<Ast::ExprPtr>{make_raw8_expr(77)});
    auto else_body = make_raw8_expr(99);
    auto branch_expr = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Branch,
        std::vector<Ast::ExprPtr>{
            make_raw1_expr(1),
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{then_body})),
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{else_body})),
        });
    auto block_proto = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{branch_expr}));
    auto block_expr = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Block,
        std::vector<Ast::ExprPtr>{block_proto, make_raw1_expr(0)});
    auto full_ast = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        add_intrinsic,
        slt_intrinsic,
        ffi_malloc,
        ffi_free,
        Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::Deref, std::vector<Ast::ExprPtr>{block_expr}),
    });

    Backend::LlvmEmitResult hybrid_ir = Backend::emit_llvm(full_ast, ir_opts);
    std::string hybrid_str(reinterpret_cast<const char*>(hybrid_ir.bytes.data()), hybrid_ir.bytes.size());
    assert(hybrid_str.find("add i64") != std::string::npos);
    assert(hybrid_str.find("icmp slt i64") != std::string::npos);
    assert(hybrid_str.find("@lang_rt_make_ffi_extern") != std::string::npos);
    assert(hybrid_str.find("br i1") != std::string::npos);
    assert(hybrid_str.find("@lang_rt_block") != std::string::npos);
    assert(hybrid_str.find("@lang_rt_eval_proto") != std::string::npos);

    // 3. Emit relocatable object file (.o) at O0 and O2
    for (uint8_t lvl : {uint8_t{0}, uint8_t{2}}) {
        Backend::LlvmEmitOptions obj_opts;
        obj_opts.kind = Backend::LlvmEmitKind::Object;
        obj_opts.opt_level = lvl;
        Backend::LlvmEmitResult obj_res = Backend::emit_llvm(full_ast, obj_opts);
        assert(obj_res.kind == Backend::LlvmEmitKind::Object);
        assert(!obj_res.bytes.empty());
        if (obj_res.format == "elf") {
            assert(obj_res.bytes.size() >= 4);
            assert(obj_res.bytes[0] == 0x7f && obj_res.bytes[1] == 'E' &&
                   obj_res.bytes[2] == 'L'  && obj_res.bytes[3] == 'F');
        }
    }

    // 4. DAG & structural deduplication for AstProtoVal, IntrinsicVal, and StructVal
    auto count_substr = [](std::string_view hay, std::string_view needle) {
        size_t cnt = 0, pos = 0;
        while ((pos = hay.find(needle, pos)) != std::string_view::npos) {
            ++cnt;
            pos += needle.size();
        }
        return cnt;
    };

    auto shared_body = Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::This, std::vector<Ast::ExprPtr>{});
    auto clone_body = Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::This, std::vector<Ast::ExprPtr>{});
    auto make_dup_struct = [&]() {
        Ast::StructVal sv;
        sv.size = 8;
        sv.align = 8;
        sv.fields.push_back(Ast::AstStructField{"p", 0, Ast::AstValue(Ast::AstProtoVal{shared_body}), 0});
        return Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(std::move(sv)));
    };
    auto dup_ast = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{shared_body})),
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{shared_body})),
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{clone_body})),
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
            Ast::IntrinsicVal{Ast::AstIntBinOp{Ast::IntBinKind::Add, 8, "lhs", "rhs"}})),
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
            Ast::IntrinsicVal{Ast::AstIntBinOp{Ast::IntBinKind::Add, 8, "lhs", "rhs"}})),
        make_dup_struct(),
        make_dup_struct(),
    });
    Backend::LlvmEmitResult dup_ir = Backend::emit_llvm(dup_ast, ir_opts);
    std::string dup_str(reinterpret_cast<const char*>(dup_ir.bytes.data()), dup_ir.bytes.size());
    assert(count_substr(dup_str, "define internal %LangVal @lang_proto_") == 1);
    assert(count_substr(dup_str, "define internal %LangVal @lang_intrinsic_") == 1);
    assert(dup_str.find("define internal void @lang_module_const_init(") != std::string::npos);
    assert(dup_str.find("@.lang_const_shapes") != std::string::npos);
    assert(dup_str.find("@.lang_const_data") != std::string::npos);
    assert(dup_str.find("@.lang_const_ctx") != std::string::npos);
}

static void test_capabilities_llvm_emit() {
    Runtime::RuntimeContext rt;
    Eval::install_all_capabilities(rt);
    Eval::Evaluator ev(rt);

    Runtime::PointerLayout caps_ptr = rt.current_frame()->field(rt.symbols.intern("capabilities"));
    Runtime::PointerLayout backends_ptr = rt.field(caps_ptr, rt.symbols.intern("backends"));
    Runtime::PointerLayout llvm_ptr = rt.field(backends_ptr, rt.symbols.intern("llvm"));

    if (!Backend::llvm_backend_available()) {
        assert(llvm_ptr.is_null());
        return;
    }

    assert(!llvm_ptr.is_null());

    Runtime::PointerLayout ast_mod = rt.field(caps_ptr, rt.symbols.intern("ast"));
    uint64_t new_arena_p = rt.as<uint64_t>(rt.deref(rt.field(ast_mod, rt.symbols.intern("new_arena"))));
    uint64_t word_p = rt.as<uint64_t>(rt.deref(rt.field(ast_mod, rt.symbols.intern("word"))));
    uint64_t destroy_arena_p = rt.as<uint64_t>(rt.deref(rt.field(ast_mod, rt.symbols.intern("destroy_arena"))));
    uint64_t emit_p = rt.as<uint64_t>(rt.deref(rt.field(llvm_ptr, rt.symbols.intern("emit"))));

    Runtime::ConstructingFrame* rf = rt.current_frame();
    Runtime::Value arena_val = ev.eval_proto_sync(new_arena_p);
    rf->bind(rt.symbols.intern("arena"), rt.allocate_val(arena_val, false)->pointer());
    rf->bind(
        rt.symbols.intern("sym"),
        rt.allocate_val(rt.make_symbol(rt.symbols.intern("hello_llvm")), false)->pointer());
    Runtime::Value ast_handle = ev.eval_proto_sync(word_p);
    rf->bind(rt.symbols.intern("ast"), rt.allocate_val(ast_handle, false)->pointer());

    auto make_opts_struct = [&](std::string_view kind, std::string_view opt_lvl) {
        rt.active_coro->push_frame();
        Runtime::ConstructingFrame* f = rt.current_frame();
        f->bind(rt.symbols.intern("kind"), rt.allocate_val(rt.make_symbol(rt.symbols.intern(kind)), false)->pointer());
        if (!opt_lvl.empty()) {
            f->bind(
                rt.symbols.intern("opt_level"),
                rt.allocate_val(rt.make_symbol(rt.symbols.intern(opt_lvl)), false)->pointer());
        }
        Runtime::FrameSlot* slot = f->close_into(*f->parent, rt.shapes, false);
        rt.active_coro->pop_frame();
        return rt.deref(slot->pointer());
    };

    // 1. kind = ir, opt_level = O2
    Runtime::FrameSlot* opt_slot = rt.allocate_val(make_opts_struct("ir", "O2"), false);
    rf->bind(rt.symbols.intern("options"), opt_slot->pointer());
    Runtime::Value art_ir = ev.eval_proto_sync(emit_p);
    rf->drop_in_chain(opt_slot->pointer());

    Runtime::PointerLayout ir_ptr = rt.allocate_val(art_ir, false)->pointer();
    Runtime::Value ir_kind = rt.deref(rt.field(ir_ptr, rt.symbols.intern("kind")));
    Runtime::Value ir_fmt = rt.deref(rt.field(ir_ptr, rt.symbols.intern("format")));
    Runtime::PointerLayout meta_ptr = rt.field(ir_ptr, rt.symbols.intern("meta"));
    Runtime::Value entry = rt.deref(rt.field(meta_ptr, rt.symbols.intern("entry")));
    Runtime::Value ir_bytes = rt.deref(rt.field(ir_ptr, rt.symbols.intern("bytes")));

    assert(rt.symbols.name(rt.as<Runtime::SymbolId>(ir_kind)) == "ir");
    assert(rt.symbols.name(rt.as<Runtime::SymbolId>(ir_fmt)) == "llvm_ir");
    assert(rt.symbols.name(rt.as<Runtime::SymbolId>(entry)) == "lang_user_main");
    auto ir_span = rt.bytes(ir_bytes);
    std::string_view ir_sv(reinterpret_cast<const char*>(ir_span.data()), ir_span.size());
    assert(ir_sv.find("@lang_user_main") != std::string_view::npos);
    assert(ir_sv.find("hello_llvm") != std::string_view::npos);

    // 2. kind = object
    Runtime::FrameSlot* opt_obj_slot = rt.allocate_val(make_opts_struct("object", ""), false);
    rf->bind(rt.symbols.intern("options"), opt_obj_slot->pointer());
    Runtime::Value art_obj = ev.eval_proto_sync(emit_p);
    rf->drop_in_chain(opt_obj_slot->pointer());

    Runtime::PointerLayout obj_ptr = rt.allocate_val(art_obj, false)->pointer();
    Runtime::Value obj_kind = rt.deref(rt.field(obj_ptr, rt.symbols.intern("kind")));
    Runtime::Value obj_bytes = rt.deref(rt.field(obj_ptr, rt.symbols.intern("bytes")));
    assert(rt.symbols.name(rt.as<Runtime::SymbolId>(obj_kind)) == "object");
    assert(!rt.bytes(obj_bytes).empty());

    (void)ev.eval_proto_sync(destroy_arena_p);
}

int main() {
    test_cpp_api();
    test_capabilities_llvm_emit();
    if (!Backend::llvm_backend_available()) {
        std::cout << "All LLVM backend tests passed (LLVM disabled build)." << std::endl;
    } else {
        std::cout << "All LLVM backend tests passed (LLVM " << Backend::llvm_backend_version() << ")." << std::endl;
    }
    return 0;
}
