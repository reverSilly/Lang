#include "../backend/LlvmBackend.h"
#include "../analysis/StaticAnalysis.h"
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
            auto ast = Ast::make_symbol_expr("hello");
            (void)Backend::emit_llvm(ast);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        assert(threw);
        return;
    }

    assert(!Backend::llvm_backend_version().empty());

    // 1a. Pure constant sequence: dropped literal emits zero scratch_reset
    auto pure_seq_ast = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        Ast::make_symbol_expr("ignored"),
        make_raw8_expr(42),
    });

    Backend::LlvmEmitOptions ir_opts;
    ir_opts.kind = Backend::LlvmEmitKind::Ir;
    ir_opts.opt_level = 0;
    Backend::LlvmEmitResult pure_res = Backend::emit_llvm(pure_seq_ast, ir_opts);
    assert(pure_res.kind == Backend::LlvmEmitKind::Ir);
    assert(pure_res.format == "llvm_ir");
    std::string pure_ir(reinterpret_cast<const char*>(pure_res.bytes.data()), pure_res.bytes.size());
    assert(pure_ir.find("@lang_user_main") != std::string::npos);
    assert(pure_ir.find("@lang_root_frame_bytes = constant i64 67108864") != std::string::npos);
    assert(pure_ir.find("@lang_root_scratch_bytes = constant i64 67108864") != std::string::npos);
    {
        Backend::LlvmEmitOptions custom_opts = ir_opts;
        custom_opts.frame_bytes = 2ULL * 1024 * 1024;
        custom_opts.scratch_bytes = 4ULL * 1024 * 1024;
        Backend::LlvmEmitResult custom_res = Backend::emit_llvm(pure_seq_ast, custom_opts);
        std::string custom_ir(reinterpret_cast<const char*>(custom_res.bytes.data()), custom_res.bytes.size());
        assert(custom_ir.find("@lang_root_frame_bytes = constant i64 2097152") != std::string::npos);
        assert(custom_ir.find("@lang_root_scratch_bytes = constant i64 4194304") != std::string::npos);
    }
    assert(pure_ir.find("@lang_rt_scratch_reset") == std::string::npos);
    assert(pure_ir.find("@lang_rt_scratch_base") == std::string::npos);
    assert(pure_ir.find("@lang_rt_scratch_push") == std::string::npos);
    assert(pure_ir.find("@lang_rt_scratch_commit") != std::string::npos);
    assert(pure_ir.find("@lang_builtin_shape_raw8 = available_externally constant") != std::string::npos);
    assert(pure_ir.find("@lang_rt_shape_") == std::string::npos);

    // 1b. Dynamic sequence: dropped scratch-allocating statement emits mark + reset
    auto seq_ast = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::This, std::vector<Ast::ExprPtr>{}),
        make_raw8_expr(42),
    });
    Backend::LlvmEmitResult ir_res = Backend::emit_llvm(seq_ast, ir_opts);
    std::string ir_str(reinterpret_cast<const char*>(ir_res.bytes.data()), ir_res.bytes.size());
    assert(ir_str.find("@lang_rt_scratch_mark") != std::string::npos);
    assert(ir_str.find("@lang_rt_scratch_reset") != std::string::npos);
    assert(ir_str.find("@lang_rt_scratch_base") == std::string::npos);
    assert(ir_str.find("@lang_rt_scratch_push") == std::string::npos);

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
    auto keep_val = [](Ast::ExprPtr v) {
        return Ast::make_expr<Ast::BuiltinExpr>(
            Ast::BuiltinKind::AllocateVal, std::vector<Ast::ExprPtr>{std::move(v), make_raw1_expr(0)});
    };
    auto full_ast = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        keep_val(add_intrinsic),
        keep_val(slt_intrinsic),
        keep_val(ffi_malloc),
        keep_val(ffi_free),
        Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::Deref, std::vector<Ast::ExprPtr>{block_expr}),
    });

    Backend::LlvmEmitResult hybrid_ir = Backend::emit_llvm(full_ast, ir_opts);
    std::string hybrid_str(reinterpret_cast<const char*>(hybrid_ir.bytes.data()), hybrid_ir.bytes.size());
    assert(hybrid_str.find("add i64") != std::string::npos);
    assert(hybrid_str.find("icmp slt i64") != std::string::npos);
    assert(hybrid_str.find("@lang_rt_make_ffi_extern") != std::string::npos);
    assert(hybrid_str.find("br i1") != std::string::npos);
    if (Analysis::static_analysis_available()) {
        assert(hybrid_str.find("call %LangVal @lang_rt_eval_proto") == std::string::npos);
        assert(hybrid_str.find("@lang_sf_proto_") != std::string::npos);
    } else {
        assert(hybrid_str.find("@lang_rt_block") != std::string::npos);
        assert(hybrid_str.find("@lang_rt_eval_proto") != std::string::npos);
    }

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
        keep_val(Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{shared_body}))),
        keep_val(Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{shared_body}))),
        keep_val(Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{clone_body}))),
        keep_val(Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
            Ast::IntrinsicVal{Ast::AstIntBinOp{Ast::IntBinKind::Add, 8, "lhs", "rhs"}}))),
        keep_val(Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
            Ast::IntrinsicVal{Ast::AstIntBinOp{Ast::IntBinKind::Add, 8, "lhs", "rhs"}}))),
        keep_val(make_dup_struct()),
        make_dup_struct(),
    });
    Backend::LlvmEmitResult dup_ir = Backend::emit_llvm(dup_ast, ir_opts);
    std::string dup_str(reinterpret_cast<const char*>(dup_ir.bytes.data()), dup_ir.bytes.size());
    // shared_body (referenced 4x via shared_ptr) deduplicates to 1 fn; explicit clone_body (distinct Expr*) gets its own canonical AstIndex ValueId.
    assert(count_substr(dup_str, "define internal %LangVal @lang_proto_") == 2);
    auto dup_idx = Ast::AstIndex::build(dup_ast);
    auto shared_pid = dup_idx->ast_proto_id(shared_body.get());
    auto clone_pid = dup_idx->ast_proto_id(clone_body.get());
    assert(shared_pid && clone_pid && *shared_pid != *clone_pid);
    assert(dup_str.find("define internal %LangVal @lang_proto_" + std::to_string(*shared_pid) + "(") != std::string::npos);
    assert(dup_str.find("define internal %LangVal @lang_proto_" + std::to_string(*clone_pid) + "(") != std::string::npos);
    assert(count_substr(dup_str, "define internal %LangVal @lang_intrinsic_") == 1);
    assert(dup_str.find("define internal void @lang_module_const_init(") != std::string::npos);
    assert(dup_str.find("@.lang_const_shapes") == std::string::npos);
    assert(count_substr(dup_str, "linkonce_odr unnamed_addr constant %LangShapeLayout") == 1);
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

    Runtime::FrameDesc* rf = rt.current_frame();
    Runtime::Value arena_val = ev.eval_proto_sync(new_arena_p);
    rf->bind(rt.symbols.intern("arena"), rt.allocate_val(arena_val, false));
    rf->bind(
        rt.symbols.intern("sym"),
        rt.allocate_val(rt.make_symbol(rt.symbols.intern("hello_llvm")), false));
    Runtime::Value ast_handle = ev.eval_proto_sync(word_p);
    rf->bind(rt.symbols.intern("ast"), rt.allocate_val(ast_handle, false));

    auto make_opts_struct = [&](std::string_view kind, std::string_view opt_lvl) {
        Runtime::FrameDesc* f = rt.active_coro->push_frame();
        f->bind(rt.symbols.intern("kind"), rt.allocate_val(rt.make_symbol(rt.symbols.intern(kind)), false));
        if (!opt_lvl.empty()) {
            f->bind(
                rt.symbols.intern("opt_level"),
                rt.allocate_val(rt.make_symbol(rt.symbols.intern(opt_lvl)), false));
        }
        Runtime::PointerLayout slot = rt.active_coro->close_current_frame(rt.shapes, false);
        return rt.deref(slot);
    };

    // 1. kind = ir, opt_level = O2
    Runtime::PointerLayout opt_slot = rt.allocate_val(make_opts_struct("ir", "O2"), false);
    rt.current_frame()->bind(rt.symbols.intern("options"), opt_slot);
    Runtime::Value art_ir = ev.eval_proto_sync(emit_p);
    rt.active_coro->drop_in_chain(opt_slot);

    Runtime::PointerLayout ir_ptr = rt.allocate_val(art_ir, false);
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
    Runtime::PointerLayout opt_obj_slot = rt.allocate_val(make_opts_struct("object", ""), false);
    rt.current_frame()->bind(rt.symbols.intern("options"), opt_obj_slot);
    Runtime::Value art_obj = ev.eval_proto_sync(emit_p);
    rt.active_coro->drop_in_chain(opt_obj_slot);

    Runtime::PointerLayout obj_ptr = rt.allocate_val(art_obj, false);
    Runtime::Value obj_kind = rt.deref(rt.field(obj_ptr, rt.symbols.intern("kind")));
    Runtime::Value obj_bytes = rt.deref(rt.field(obj_ptr, rt.symbols.intern("bytes")));
    assert(rt.symbols.name(rt.as<Runtime::SymbolId>(obj_kind)) == "object");
    assert(!rt.bytes(obj_bytes).empty());

    (void)ev.eval_proto_sync(destroy_arena_p);
}


static void test_monomorphic_direct_calls_ir() {
    if (!Backend::llvm_backend_available() || !Analysis::static_analysis_available()) {
        return;
    }
    using K = Ast::BuiltinKind;
    auto make_raw1 = [](uint8_t v) {
        return Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::RawBytes{1, {v}}));
    };
    auto make_raw8 = [](uint64_t v) {
        Ast::RawBytes rb{8, std::vector<uint8_t>(8)};
        std::memcpy(rb.bytes.data(), &v, 8);
        return Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(std::move(rb)));
    };
    auto make_bind = [&](std::string name, Ast::ExprPtr val) {
        auto alloc = Ast::make_expr<Ast::BuiltinExpr>(
            K::AllocateVal, std::vector<Ast::ExprPtr>{std::move(val), make_raw1(0)});
        return Ast::make_expr<Ast::BuiltinExpr>(
            K::Bind, std::vector<Ast::ExprPtr>{Ast::make_symbol_expr(std::move(name)), std::move(alloc)});
    };
    auto make_field = [&](std::string name) {
        return Ast::make_expr<Ast::BuiltinExpr>(
            K::Field, std::vector<Ast::ExprPtr>{
                Ast::make_expr<Ast::BuiltinExpr>(K::This, std::vector<Ast::ExprPtr>{}),
                Ast::make_symbol_expr(std::move(name)),
            });
    };

    auto ev = Ast::make_expr<Ast::BuiltinExpr>(
        K::Evaluate, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{make_field("fn_p")}),
        });
    auto br = Ast::make_expr<Ast::BuiltinExpr>(
        K::Branch, std::vector<Ast::ExprPtr>{
            make_raw1(1),
            Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{make_field("t_p")}),
            Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{make_field("e_p")}),
        });
    auto blk_body = Ast::make_expr<Ast::BuiltinExpr>(K::Break, std::vector<Ast::ExprPtr>{make_raw8(42)});
    auto blk = Ast::make_expr<Ast::BuiltinExpr>(
        K::Block, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{blk_body})),
            make_raw1(0),
        });
    auto root = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("fn_p", Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{make_raw8(10)}))),
        make_bind("t_p",  Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{make_raw8(20)}))),
        make_bind("e_p",  Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{make_raw8(30)}))),
        ev,
        br,
        blk,
    });

    Backend::LlvmEmitOptions opts;
    opts.kind = Backend::LlvmEmitKind::Ir;
    opts.opt_level = 2;
    Backend::LlvmEmitResult res = Backend::emit_llvm(root, opts);
    assert(res.format == "llvm_ir");
    std::string ir(reinterpret_cast<const char*>(res.bytes.data()), res.bytes.size());
    assert(ir.find("call %LangVal @lang_rt_eval_proto") == std::string::npos);
    assert(ir.find("call %LangVal @lang_rt_block(") == std::string::npos);
    assert(ir.find("call %LangVal @lang_rt_block_fn") == std::string::npos);

    auto rec_body = Ast::make_expr<Ast::BuiltinExpr>(
        K::Branch, std::vector<Ast::ExprPtr>{
            make_raw1(0),
            Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{make_field("rec")}),
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{make_raw8(7)})),
        });
    auto rec_root = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("rec", Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{rec_body}))),
        Ast::make_expr<Ast::BuiltinExpr>(
            K::Evaluate, std::vector<Ast::ExprPtr>{
                Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{make_field("rec")}),
            }),
    });
    Backend::LlvmEmitResult rec_res = Backend::emit_llvm(rec_root, opts);
    assert(rec_res.format == "llvm_ir");
    std::string rec_ir(reinterpret_cast<const char*>(rec_res.bytes.data()), rec_res.bytes.size());
    assert(rec_ir.find("call %LangVal @lang_rt_eval_proto") == std::string::npos);
}

static void test_static_frame_elimination_ir() {
    if (!Backend::llvm_backend_available() || !Analysis::static_analysis_available()) {
        return;
    }
    using K = Ast::BuiltinKind;
    auto make_raw1 = [](uint8_t v) { return make_raw1_expr(v); };
    auto make_raw8 = [](uint64_t v) { return make_raw8_expr(v); };
    auto make_bind = [&](const char* name, Ast::ExprPtr val, uint8_t is_mut = 0) {
        auto alloc = Ast::make_expr<Ast::BuiltinExpr>(
            K::AllocateVal, std::vector<Ast::ExprPtr>{std::move(val), make_raw1(is_mut)});
        return Ast::make_expr<Ast::BuiltinExpr>(
            K::Bind, std::vector<Ast::ExprPtr>{Ast::make_symbol_expr(name), std::move(alloc)});
    };
    auto make_this_field = [](const char* name) {
        auto th = Ast::make_expr<Ast::BuiltinExpr>(K::This, std::vector<Ast::ExprPtr>{});
        return Ast::make_expr<Ast::BuiltinExpr>(
            K::Field, std::vector<Ast::ExprPtr>{std::move(th), Ast::make_symbol_expr(name)});
    };

    auto add_intr = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
        Ast::IntrinsicVal{Ast::AstIntBinOp{Ast::IntBinKind::Add, 8, "x", "y"}}));
    auto blk_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("x", make_raw8(10), 1),
        make_bind("y", make_raw8(32), 0),
        Ast::make_expr<Ast::BuiltinExpr>(K::Write, std::vector<Ast::ExprPtr>{make_this_field("x"), make_raw8(20)}),
        Ast::make_expr<Ast::BuiltinExpr>(
            K::Break, std::vector<Ast::ExprPtr>{
                Ast::make_expr<Ast::BuiltinExpr>(K::Evaluate, std::vector<Ast::ExprPtr>{add_intr}),
            }),
    });
    auto deref_blk = Ast::make_expr<Ast::BuiltinExpr>(
        K::Deref, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(
                K::Block, std::vector<Ast::ExprPtr>{
                    Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{blk_body})),
                    make_raw1(0),
                }),
        });

    Backend::LlvmEmitOptions opts;
    opts.kind = Backend::LlvmEmitKind::Ir;
    opts.opt_level = 2;
    Backend::LlvmEmitResult res = Backend::emit_llvm(deref_blk, opts);
    std::string ir(reinterpret_cast<const char*>(res.bytes.data()), res.bytes.size());
    assert(ir.find("call %LangVal @lang_rt_block") == std::string::npos);
    assert(ir.find("call %LangVal @lang_rt_bind") == std::string::npos);
    assert(ir.find("call %LangVal @lang_rt_field") == std::string::npos);
    // RFC-002: #deref(#block) special case removed; root dynamic-parent #deref calls lang_rt_deref once.
    assert(ir.find("call void @lang_rt_write") == std::string::npos);
    assert(ir.find("call %LangVal @lang_rt_alloc_val") == std::string::npos);

    auto ft_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("a", make_raw8(1), 0),
        make_bind("b", make_raw8(2), 0),
    });
    auto ft_deref_blk = Ast::make_expr<Ast::BuiltinExpr>(
        K::Deref, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(
                K::Block, std::vector<Ast::ExprPtr>{
                    Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{ft_body})),
                    make_raw1(0),
                }),
        });
    Backend::LlvmEmitResult ft_res = Backend::emit_llvm(ft_deref_blk, opts);
    std::string ft_ir(reinterpret_cast<const char*>(ft_res.bytes.data()), ft_res.bytes.size());
    assert(ft_ir.find("call %LangVal @lang_rt_block") == std::string::npos);
    assert(ft_ir.find("call %LangVal @lang_rt_bind") == std::string::npos);

    auto lt_intr = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
        Ast::IntrinsicVal{Ast::AstCmpOp{Ast::CmpKind::SLt, 8, "i", "lim"}}));
    auto inc_intr = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
        Ast::IntrinsicVal{Ast::AstIntBinOp{Ast::IntBinKind::Add, 8, "i", "one"}}));
    auto deref_field = [&](const char* name) {
        return Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{make_this_field(name)});
    };
    auto loop_step = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(K::Write, std::vector<Ast::ExprPtr>{
            make_this_field("i"),
            Ast::make_expr<Ast::BuiltinExpr>(K::Evaluate, std::vector<Ast::ExprPtr>{inc_intr}),
        }),
        Ast::make_expr<Ast::BuiltinExpr>(K::Evaluate, std::vector<Ast::ExprPtr>{deref_field("loop_p")}),
    });
    auto loop_done = Ast::make_expr<Ast::BuiltinExpr>(K::Break, std::vector<Ast::ExprPtr>{deref_field("i")});
    auto loop_body = Ast::make_expr<Ast::BuiltinExpr>(K::Branch, std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(K::Evaluate, std::vector<Ast::ExprPtr>{lt_intr}),
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{loop_step})),
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{loop_done})),
    });
    auto rec_blk_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("i", make_raw8(0), 1),
        make_bind("lim", make_raw8(5), 0),
        make_bind("one", make_raw8(1), 0),
        make_bind("loop_p", Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{loop_body})), 0),
        Ast::make_expr<Ast::BuiltinExpr>(K::Evaluate, std::vector<Ast::ExprPtr>{deref_field("loop_p")}),
    });
    auto rec_deref_blk = Ast::make_expr<Ast::BuiltinExpr>(
        K::Deref, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(
                K::Block, std::vector<Ast::ExprPtr>{
                    Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{rec_blk_body})),
                    make_raw1(0),
                }),
        });
    Backend::LlvmEmitOptions o0_opts;
    o0_opts.kind = Backend::LlvmEmitKind::Ir;
    o0_opts.opt_level = 0;
    Backend::LlvmEmitResult rec_o0 = Backend::emit_llvm(rec_deref_blk, o0_opts);
    std::string rec_o0_ir(reinterpret_cast<const char*>(rec_o0.bytes.data()), rec_o0.bytes.size());
    assert(rec_o0_ir.find("define internal void @lang_sf_proto_") != std::string::npos);
    assert(rec_o0_ir.find("call %LangVal @lang_rt_block") == std::string::npos);
    assert(rec_o0_ir.find("call %LangVal @lang_rt_bind") == std::string::npos);

    auto extract_fn_ir = [](const std::string& ir_text, std::string_view fn_sig) -> std::string {
        size_t pos = ir_text.find(fn_sig);
        assert(pos != std::string::npos);
        size_t fn_end = ir_text.find("\n}\n", pos);
        assert(fn_end != std::string::npos);
        return ir_text.substr(pos, fn_end - pos + 3);
    };
    std::string sf_proto_ir = extract_fn_ir(rec_o0_ir, "define internal void @lang_sf_proto_");
    assert(sf_proto_ir.find("@lang_rt_write") == std::string::npos);
    assert(sf_proto_ir.find("@lang_rt_field") == std::string::npos);
    assert(sf_proto_ir.find("@lang_rt_deref") == std::string::npos);
    assert(sf_proto_ir.find("@lang_rt_block") == std::string::npos);
    assert(sf_proto_ir.find("@lang_rt_scratch_mark") == std::string::npos);
    assert(sf_proto_ir.find("@lang_rt_scratch_commit") == std::string::npos);
    assert(sf_proto_ir.find("@lang_rt_scratch_reset") == std::string::npos);
    assert(sf_proto_ir.find("@lang_rt_scratch_alloc") == std::string::npos);

    Backend::LlvmEmitResult rec_o2 = Backend::emit_llvm(rec_deref_blk, opts);
    std::string rec_o2_ir(reinterpret_cast<const char*>(rec_o2.bytes.data()), rec_o2.bytes.size());
    std::string main_o2_ir = extract_fn_ir(rec_o2_ir, "@lang_user_main(");
    assert(main_o2_ir.find("@lang_rt_block") == std::string::npos);
    assert(main_o2_ir.find("@lang_rt_bind") == std::string::npos);
    assert(main_o2_ir.find("@lang_rt_write") == std::string::npos);
    assert(main_o2_ir.find("@lang_rt_scratch_reset") == std::string::npos);
}

static void test_lowered_val_boundary_and_zst_ir() {
    if (!Backend::llvm_backend_available() || !Analysis::static_analysis_available()) {
        return;
    }
    using K = Ast::BuiltinKind;
    auto make_raw1 = [](uint8_t v) { return make_raw1_expr(v); };
    auto make_raw8 = [](uint64_t v) { return make_raw8_expr(v); };
    auto make_bind = [&](const char* name, Ast::ExprPtr val, uint8_t is_mut) {
        return Ast::make_expr<Ast::BuiltinExpr>(K::Bind, std::vector<Ast::ExprPtr>{
            Ast::make_symbol_expr(name),
            Ast::make_expr<Ast::BuiltinExpr>(K::AllocateVal, std::vector<Ast::ExprPtr>{std::move(val), make_raw1(is_mut)}),
        });
    };
    auto field_this = [](const char* name) {
        return Ast::make_expr<Ast::BuiltinExpr>(K::Field, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(K::This, std::vector<Ast::ExprPtr>{}),
            Ast::make_symbol_expr(name),
        });
    };
    auto deref_field = [&](const char* name) {
        return Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{field_this(name)});
    };
    auto extract_fn_ir = [](const std::string& ir_text, std::string_view fn_sig) -> std::string {
        size_t pos = ir_text.find(fn_sig);
        assert(pos != std::string::npos);
        size_t fn_end = ir_text.find("\n}\n", pos);
        assert(fn_end != std::string::npos);
        return ir_text.substr(pos, fn_end - pos + 3);
    };

    Backend::LlvmEmitOptions o0_opts;
    o0_opts.kind = Backend::LlvmEmitKind::Ir;
    o0_opts.opt_level = 0;

    // 1. Non-unit ZST slot in a static fallthrough struct preserves its distinct ZST tag shape.
    Ast::StructVal zst_tag_val;
    zst_tag_val.size = 0;
    zst_tag_val.align = 1;
    zst_tag_val.fields.push_back(Ast::AstStructField{"__custom_zst_tag", 0, Ast::AstValue(Ast::RawBytes{1, {}}), 0});
    auto zst_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("tag", Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(zst_tag_val)), 0),
        make_bind("x", make_raw8(7), 0),
    });
    auto zst_blk = Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(K::Block, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{zst_body})),
            make_raw1(0),
        }),
    });
    Backend::LlvmEmitResult zst_res = Backend::emit_llvm(zst_blk, o0_opts);
    std::string zst_ir(reinterpret_cast<const char*>(zst_res.bytes.data()), zst_res.bytes.size());
    assert(zst_ir.find("__custom_zst_tag") != std::string::npos);
    assert(zst_ir.find("call %LangVal @lang_rt_block") == std::string::npos);
    assert(zst_ir.find("%sf.frame.") != std::string::npos);
    assert(zst_ir.find("@lang_sf_proto_") != std::string::npos);

    // 2. Homogeneous static #branch (both arms Raw8): merges via typed alloca, zero scratch_alloc in arms.
    auto hom_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("c", make_raw1(1), 0),
        make_bind("r", Ast::make_expr<Ast::BuiltinExpr>(K::Branch, std::vector<Ast::ExprPtr>{
            deref_field("c"),
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{make_raw8(10)})),
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{make_raw8(20)})),
        }), 0),
        Ast::make_expr<Ast::BuiltinExpr>(K::Break, std::vector<Ast::ExprPtr>{deref_field("r")}),
    });
    auto hom_blk = Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(K::Block, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{hom_body})),
            make_raw1(0),
        }),
    });
    Backend::LlvmEmitResult hom_res = Backend::emit_llvm(hom_blk, o0_opts);
    std::string hom_ir(reinterpret_cast<const char*>(hom_res.bytes.data()), hom_res.bytes.size());
    assert(hom_ir.find("call %LangVal @lang_rt_block") == std::string::npos);
    assert(hom_ir.find("@lang_rt_scratch_reset") == std::string::npos);
    assert(hom_ir.find("define internal void @lang_sf_proto_") != std::string::npos);
    assert(hom_ir.find("%br.res = alloca i64") != std::string::npos);

    // 3. Heterogeneous StaticPlace merge (cond ? &a : &b): cleanly falls back to DynVal PointerLayout at boundary.
    auto het_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("c", make_raw1(1), 0),
        make_bind("a", make_raw8(111), 0),
        make_bind("b", make_raw8(222), 0),
        Ast::make_expr<Ast::BuiltinExpr>(K::Break, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{
                Ast::make_expr<Ast::BuiltinExpr>(K::Branch, std::vector<Ast::ExprPtr>{
                    deref_field("c"),
                    Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{field_this("a")})),
                    Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{field_this("b")})),
                }),
            }),
        }),
    });
    auto het_blk = Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(K::Block, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{het_body})),
            make_raw1(0),
        }),
    });
    Backend::LlvmEmitResult het_res = Backend::emit_llvm(het_blk, o0_opts);
    std::string het_ir(reinterpret_cast<const char*>(het_res.bytes.data()), het_res.bytes.size());
    assert(het_ir.find("call %LangVal @lang_rt_block") == std::string::npos);
    assert(het_ir.find("call %LangVal @lang_rt_bind") == std::string::npos);
    assert(het_ir.find("@lang_builtin_shape_pointer = available_externally constant") != std::string::npos);
    assert(het_ir.find("%br.res = phi %LangVal") != std::string::npos);
    (void)extract_fn_ir;
}

static void test_nested_static_block_sret_ir() {
    if (!Backend::llvm_backend_available() || !Analysis::static_analysis_available()) {
        return;
    }
    using K = Ast::BuiltinKind;
    auto make_raw1 = [](uint8_t v) { return make_raw1_expr(v); };
    auto make_raw8 = [](uint64_t v) { return make_raw8_expr(v); };
    auto make_bind = [&](const char* name, Ast::ExprPtr val, uint8_t is_mut) {
        return Ast::make_expr<Ast::BuiltinExpr>(K::Bind, std::vector<Ast::ExprPtr>{
            Ast::make_symbol_expr(name),
            Ast::make_expr<Ast::BuiltinExpr>(K::AllocateVal, std::vector<Ast::ExprPtr>{std::move(val), make_raw1(is_mut)}),
        });
    };
    auto field_this = [](const char* name) {
        return Ast::make_expr<Ast::BuiltinExpr>(K::Field, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(K::This, std::vector<Ast::ExprPtr>{}),
            Ast::make_symbol_expr(name),
        });
    };
    auto deref_field = [&](const char* name) {
        return Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{field_this(name)});
    };

    auto inner_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("k", make_raw8(42), 0),
        Ast::make_expr<Ast::BuiltinExpr>(K::Break, std::vector<Ast::ExprPtr>{deref_field("k")}),
    });
    auto inner_proto = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{inner_body}));
    auto outer_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("x", make_raw8(10), 0),
        make_bind("y", Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(K::Block, std::vector<Ast::ExprPtr>{inner_proto, make_raw1(0)}),
        }), 0),
        Ast::make_expr<Ast::BuiltinExpr>(K::Break, std::vector<Ast::ExprPtr>{deref_field("y")}),
    });
    auto root = Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(K::Block, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{outer_body})),
            make_raw1(0),
        }),
    });

    Backend::LlvmEmitOptions o0_opts;
    o0_opts.kind = Backend::LlvmEmitKind::Ir;
    o0_opts.opt_level = 0;
    Backend::LlvmEmitResult res_o0 = Backend::emit_llvm(root, o0_opts);
    std::string ir_o0(reinterpret_cast<const char*>(res_o0.bytes.data()), res_o0.bytes.size());
    assert(ir_o0.find("define internal void @lang_sf_proto_") != std::string::npos);
    assert(ir_o0.find("call %LangVal @lang_rt_block") == std::string::npos);
    assert(ir_o0.find("call %LangVal @lang_rt_bind") == std::string::npos);
    size_t sf_count = 0;
    size_t pos = 0;
    while ((pos = ir_o0.find("define internal void @lang_sf_proto_", pos)) != std::string::npos) {
        size_t fn_end = ir_o0.find("\n}\n", pos);
        assert(fn_end != std::string::npos);
        std::string fn_ir = ir_o0.substr(pos, fn_end - pos + 3);
        assert(fn_ir.find("@lang_rt_scratch_mark") == std::string::npos);
        assert(fn_ir.find("@lang_rt_scratch_reset") == std::string::npos);
        assert(fn_ir.find("@lang_rt_scratch_commit") == std::string::npos);
        assert(fn_ir.find("@lang_rt_scratch_alloc") == std::string::npos);
        ++sf_count;
        pos = fn_end + 3;
    }
    assert(sf_count >= 2);

    Backend::LlvmEmitOptions o2_opts;
    o2_opts.kind = Backend::LlvmEmitKind::Ir;
    o2_opts.opt_level = 2;
    Backend::LlvmEmitResult res_o2 = Backend::emit_llvm(root, o2_opts);
    std::string ir_o2(reinterpret_cast<const char*>(res_o2.bytes.data()), res_o2.bytes.size());
    assert(ir_o2.find("call %LangVal @lang_rt_block") == std::string::npos);
    assert(ir_o2.find("call %LangVal @lang_rt_bind") == std::string::npos);
}

static void test_phase_b_unified_static_frame_abi() {
    if (!Backend::llvm_backend_available() || !Analysis::static_analysis_available()) return;
    using K = Ast::BuiltinKind;
    auto make_raw1 = [](uint8_t v) {
        return Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::RawBytes{1, {v}}));
    };
    auto make_raw8 = [](uint64_t v) {
        std::vector<uint8_t> b(8);
        std::memcpy(b.data(), &v, 8);
        return Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::RawBytes{8, std::move(b)}));
    };
    auto make_sym = [](std::string s) {
        return Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::SymbolVal{std::move(s)}));
    };
    auto make_bind = [&](std::string name, Ast::ExprPtr val, uint8_t is_mut) {
        return Ast::make_expr<Ast::BuiltinExpr>(K::Bind, std::vector<Ast::ExprPtr>{
            make_sym(std::move(name)),
            Ast::make_expr<Ast::BuiltinExpr>(K::AllocateVal, std::vector<Ast::ExprPtr>{std::move(val), make_raw1(is_mut)}),
        });
    };
    auto this_expr = [&]() { return Ast::make_expr<Ast::BuiltinExpr>(K::This, std::vector<Ast::ExprPtr>{}); };
    auto field_of = [&](Ast::ExprPtr base, std::string name) {
        return Ast::make_expr<Ast::BuiltinExpr>(K::Field, std::vector<Ast::ExprPtr>{std::move(base), make_sym(std::move(name))});
    };
    auto deref_of = [&](Ast::ExprPtr p) {
        return Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{std::move(p)});
    };
    auto parent_of = [&](Ast::ExprPtr e) {
        return deref_of(field_of(std::move(e), "__parent"));
    };

    // 1. Bare #this stored into slot `self_p`, then accessed via #field(#deref(#field(#deref(#field(#this, self_p)), __parent)), outer_x)
    auto inner_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("self_p", this_expr(), 0),
        Ast::make_expr<Ast::BuiltinExpr>(K::Break, std::vector<Ast::ExprPtr>{
            deref_of(field_of(parent_of(deref_of(field_of(this_expr(), "self_p"))), "outer_x")),
        }),
    });
    auto inner_blk = Ast::make_expr<Ast::BuiltinExpr>(K::Block, std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{inner_body})),
        make_raw1(0),
        make_sym("__parent"),
        this_expr(),
        make_raw1(0),
    });
    auto outer_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("outer_x", make_raw8(42), 0),
        Ast::make_expr<Ast::BuiltinExpr>(K::Break, std::vector<Ast::ExprPtr>{deref_of(inner_blk)}),
    });
    auto outer_blk = Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(K::Block, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{outer_body})),
            make_raw1(0),
        }),
    });

    Backend::LlvmEmitOptions ir_opts;
    ir_opts.kind = Backend::LlvmEmitKind::Ir;
    ir_opts.opt_level = 0;
    Backend::LlvmEmitResult res = Backend::emit_llvm(outer_blk, ir_opts);
    std::string ir(reinterpret_cast<const char*>(res.bytes.data()), res.bytes.size());
    assert(ir.find("call %LangVal @lang_rt_block") == std::string::npos);
    assert(ir.find("@lang_rt_make_sf_shape") == std::string::npos);
    assert(ir.find("@lang_rt_parent") == std::string::npos);
    assert(ir.find("@lang_sf_proto_") != std::string::npos);

    // 2. Deterministic fallthrough with temporary #bind + #drop
    auto ft_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind("tmp", make_raw8(999), 1),
        Ast::make_expr<Ast::BuiltinExpr>(K::Drop, std::vector<Ast::ExprPtr>{field_of(this_expr(), "tmp")}),
        make_bind("kept", make_raw8(123), 0),
    });
    auto ft_blk = Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(K::Block, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{ft_body})),
            make_raw1(0),
        }),
    });
    Backend::LlvmEmitResult ft_res = Backend::emit_llvm(ft_blk, ir_opts);
    std::string ft_ir(reinterpret_cast<const char*>(ft_res.bytes.data()), ft_res.bytes.size());
    assert(ft_ir.find("call %LangVal @lang_rt_block") == std::string::npos);
    assert(ft_ir.find("@lang_sf_proto_") != std::string::npos);
    // ADR-0003 PR 3A: Closed static-frame fallthrough struct shape is emitted as a
    // linkonce_odr unnamed_addr constant .rodata ShapeLayout with COMDAT and registered
    // non-owningly via @lang_rt_register_static_shape (zero @lang_rt_make_shape_struct).
    assert(ft_ir.find("@.lang.shape.") != std::string::npos);
    assert(ft_ir.find("linkonce_odr unnamed_addr constant %LangShapeLayout") != std::string::npos);
    assert(ft_ir.find("@lang_rt_register_static_shape") != std::string::npos);
    assert(ft_ir.find("@lang_rt_make_shape_struct") == std::string::npos);
    assert(ft_ir.find("@lang_rt_make_sf_shape") == std::string::npos);
}


static void test_embedded_pure_ops_and_runtime_op_lowering_ir() {
    if (!Backend::llvm_backend_available()) return;
    using K = Ast::BuiltinKind;
    auto make_raw1 = [](uint8_t v) { return make_raw1_expr(v); };
    auto make_raw8 = [](uint64_t v) { return make_raw8_expr(v); };
    auto keep_val = [&](Ast::ExprPtr v) {
        return Ast::make_expr<Ast::BuiltinExpr>(
            K::AllocateVal, std::vector<Ast::ExprPtr>{std::move(v), make_raw1(0)});
    };

    auto add_op = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
        Ast::IntrinsicVal{Ast::AstIntBinOp{Ast::IntBinKind::Add, 8, "lhs", "rhs"}}));
    auto eq_bytes_12 = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
        Ast::IntrinsicVal{Ast::AstCmpOp{Ast::CmpKind::EqBytes, 12, "lhs", "rhs"}}));
    auto fm_count = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
        Ast::IntrinsicVal{Ast::AstRuntimeOp{Ast::RuntimeIntrinsicKind::FieldMapCount}}));
    auto fm_at = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
        Ast::IntrinsicVal{Ast::AstRuntimeOp{Ast::RuntimeIntrinsicKind::FieldMapAt}}));
    auto fm_insert = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
        Ast::IntrinsicVal{Ast::AstRuntimeOp{Ast::RuntimeIntrinsicKind::FieldMapInsert}}));
    auto sym_len = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
        Ast::IntrinsicVal{Ast::AstRuntimeOp{Ast::RuntimeIntrinsicKind::SymbolByteLen}}));
    auto bytes_concat = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(
        Ast::IntrinsicVal{Ast::AstRuntimeOp{Ast::RuntimeIntrinsicKind::BytesConcat}}));

    auto ast = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        keep_val(add_op),
        keep_val(eq_bytes_12),
        keep_val(fm_count),
        keep_val(fm_at),
        keep_val(fm_insert),
        keep_val(sym_len),
        keep_val(bytes_concat),
        make_raw8(0),
    });

    // At O0: embedded_ops.bc definitions are linked as internal @lang_bc_*; scalar ops emit direct LLVM IR.
    Backend::LlvmEmitOptions o0_opts;
    o0_opts.kind = Backend::LlvmEmitKind::Ir;
    o0_opts.opt_level = 0;
    Backend::LlvmEmitResult r0 = Backend::emit_llvm(ast, o0_opts);
    std::string ir0(reinterpret_cast<const char*>(r0.bytes.data()), r0.bytes.size());
    assert(ir0.find("define internal ") != std::string::npos);
    assert(ir0.find("@lang_bc_add_i64") != std::string::npos);
    assert(ir0.find("add i64") != std::string::npos);
    assert(ir0.find("@lang_bc_eq_bytes") != std::string::npos);
    assert(ir0.find("@lang_bc_field_map_count") != std::string::npos);
    assert(ir0.find("@lang_bc_field_map_at") != std::string::npos);
    assert(ir0.find("@lang_rt_field_map_insert") != std::string::npos);
    assert(ir0.find("@lang_rt_symbol_byte_len") != std::string::npos);
    assert(ir0.find("@lang_rt_bytes_concat") != std::string::npos);
    assert(ir0.find("@lang_rt_make_runtime_intrinsic") == std::string::npos);

    // At O2: internal @lang_bc_* pure helpers are inlined & DCE'd away.
    Backend::LlvmEmitOptions o2_opts;
    o2_opts.kind = Backend::LlvmEmitKind::Ir;
    o2_opts.opt_level = 2;
    Backend::LlvmEmitResult r2 = Backend::emit_llvm(ast, o2_opts);
    std::string ir2(reinterpret_cast<const char*>(r2.bytes.data()), r2.bytes.size());
    assert(ir2.find("@lang_bc_add_i64") == std::string::npos);
    assert(ir2.find("@lang_bc_eq_bytes") == std::string::npos);
    assert(ir2.find("@lang_bc_field_map_count") == std::string::npos);
    assert(ir2.find("@lang_rt_make_runtime_intrinsic") == std::string::npos);

    // #field and #shape lower directly to @lang_bc_shape_field_of / @lang_bc_make_shape_ptr (zero @lang_rt_field/@lang_rt_shape).
    auto dyn_field_expr = Ast::make_expr<Ast::BuiltinExpr>(K::Field, std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(K::This, std::vector<Ast::ExprPtr>{}),
        Ast::make_symbol_expr("missing_dyn_field"),
    });
    auto shape_expr = Ast::make_expr<Ast::BuiltinExpr>(K::Shape, std::vector<Ast::ExprPtr>{
        make_raw8(123),
    });
    auto fs_ast = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        keep_val(dyn_field_expr),
        keep_val(shape_expr),
        make_raw8(0),
    });
    Backend::LlvmEmitResult fs_r0 = Backend::emit_llvm(fs_ast, o0_opts);
    std::string fs_ir0(reinterpret_cast<const char*>(fs_r0.bytes.data()), fs_r0.bytes.size());
    assert(fs_ir0.find("@lang_bc_shape_field_of") != std::string::npos);
    assert(fs_ir0.find("@lang_bc_make_shape_ptr") != std::string::npos);
    assert(fs_ir0.find("@lang_rt_field(") == std::string::npos);
    assert(fs_ir0.find("@lang_rt_shape(") == std::string::npos);

    Backend::LlvmEmitResult fs_r2 = Backend::emit_llvm(fs_ast, o2_opts);
    std::string fs_ir2(reinterpret_cast<const char*>(fs_r2.bytes.data()), fs_r2.bytes.size());
    assert(fs_ir2.find("@lang_bc_shape_field_of") == std::string::npos);
    assert(fs_ir2.find("@lang_bc_make_shape_ptr") == std::string::npos);
    assert(fs_ir2.find("@lang_rt_field(") == std::string::npos);
    assert(fs_ir2.find("@lang_rt_shape(") == std::string::npos);
}


static void test_pr3_unified_frame_stack_and_orthogonality() {
    if (!Backend::llvm_backend_available() || !Analysis::static_analysis_available()) {
        return;
    }
    using K = Ast::BuiltinKind;
    auto make_raw1 = [](uint8_t v) { return make_raw1_expr(v); };
    auto make_raw8 = [](uint64_t v) { return make_raw8_expr(v); };
    auto make_bind = [&](const char* name, Ast::ExprPtr val, uint8_t is_mut) {
        return Ast::make_expr<Ast::BuiltinExpr>(K::Bind, std::vector<Ast::ExprPtr>{
            Ast::make_symbol_expr(name),
            Ast::make_expr<Ast::BuiltinExpr>(K::AllocateVal, std::vector<Ast::ExprPtr>{std::move(val), make_raw1(is_mut)}),
        });
    };
    auto field_this = [](const char* name) {
        return Ast::make_expr<Ast::BuiltinExpr>(K::Field, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(K::This, std::vector<Ast::ExprPtr>{}),
            Ast::make_symbol_expr(name),
        });
    };
    auto deref_field = [&](const char* name) {
        return Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{field_this(name)});
    };

    // Case A: Static parent + dynamic child (#touch(#this()) inside child) with #break ->
    // parent remains a StaticFrame (transitive_from_child removed), child places into parent's static slot.
    auto dyn_child_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(K::Touch, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(K::This, std::vector<Ast::ExprPtr>{}),
        }),
        Ast::make_expr<Ast::BuiltinExpr>(K::Break, std::vector<Ast::ExprPtr>{make_raw8(123)}),
    });
    auto dyn_child_blk = Ast::make_expr<Ast::BuiltinExpr>(K::Block, std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{dyn_child_body})),
        make_raw1(0),
    });
    auto static_parent_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        // Standalone anonymous #allocate_val in static frame
        Ast::make_expr<Ast::BuiltinExpr>(K::AllocateVal, std::vector<Ast::ExprPtr>{make_raw8(55), make_raw1(0)}),
        // Direct #bind(sym, #block) of dynamic child into static parent slot
        Ast::make_expr<Ast::BuiltinExpr>(K::Bind, std::vector<Ast::ExprPtr>{
            Ast::make_symbol_expr("r"),
            dyn_child_blk,
        }),
        Ast::make_expr<Ast::BuiltinExpr>(K::Break, std::vector<Ast::ExprPtr>{deref_field("r")}),
    });
    auto root = Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(K::Block, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{static_parent_body})),
            make_raw1(0),
        }),
    });

    Backend::LlvmEmitOptions o0_opts;
    o0_opts.kind = Backend::LlvmEmitKind::Ir;
    o0_opts.opt_level = 0;
    Backend::LlvmEmitResult r0 = Backend::emit_llvm(root, o0_opts);
    std::string ir0(reinterpret_cast<const char*>(r0.bytes.data()), r0.bytes.size());
    // Static parent MUST be emitted as @lang_sf_proto_ and use @lang_rt_push_static_frame!
    assert(ir0.find("define internal void @lang_sf_proto_") != std::string::npos);
    assert(ir0.find("@lang_rt_push_static_frame") != std::string::npos);
    // Dynamic child inside static parent MUST call @lang_rt_block_fn (direct) and MUST NOT call @lang_rt_register_live_slot inside parent!
    size_t sf_pos = ir0.find("define internal void @lang_sf_proto_");
    size_t sf_end = ir0.find("\n}\n", sf_pos);
    std::string sf_ir = ir0.substr(sf_pos, sf_end - sf_pos + 3);
    assert(sf_ir.find("@lang_rt_block_fn") != std::string::npos);
    assert(sf_ir.find("@lang_rt_register_live_slot") == std::string::npos);
    assert(sf_ir.find("@lang_rt_alloc_val") == std::string::npos);
}

int main() {
    test_pr3_unified_frame_stack_and_orthogonality();
    test_monomorphic_direct_calls_ir();
    test_static_frame_elimination_ir();
    test_lowered_val_boundary_and_zst_ir();
    test_nested_static_block_sret_ir();
    test_phase_b_unified_static_frame_abi();
    test_embedded_pure_ops_and_runtime_op_lowering_ir();
    test_cpp_api();
    test_capabilities_llvm_emit();
    if (!Backend::llvm_backend_available()) {
        std::cout << "All LLVM backend tests passed (LLVM disabled build)." << std::endl;
    } else {
        std::cout << "All LLVM backend tests passed (LLVM " << Backend::llvm_backend_version() << ")." << std::endl;
    }
    return 0;
}
