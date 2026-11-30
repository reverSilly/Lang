#include "../backend/LlvmBackend.h"
#include "../eval/Capabilities.h"
#include "../eval/Evaluator.h"
#include "../parser/Layer0.h"
#include "../runtime/Runtime.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>

using namespace reverSilly::Lang;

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

    // Build AST: `ignored ; raw8(42)`
    Ast::RawBytes r42;
    r42.align = 8;
    r42.bytes.resize(8);
    uint64_t v42 = 42;
    std::memcpy(r42.bytes.data(), &v42, 8);

    auto ast = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::WordExpr>("ignored"),
        Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(std::move(r42))),
    });

    // 1. Emit verified LLVM IR text
    Backend::LlvmEmitOptions ir_opts;
    ir_opts.kind = Backend::LlvmEmitKind::Ir;
    ir_opts.opt_level = 0;
    Backend::LlvmEmitResult ir_res = Backend::emit_llvm(ast, ir_opts);
    assert(ir_res.kind == Backend::LlvmEmitKind::Ir);
    assert(ir_res.format == "llvm_ir");
    std::string ir_str(reinterpret_cast<const char*>(ir_res.bytes.data()), ir_res.bytes.size());
    assert(ir_str.find("@lang_user_main") != std::string::npos);
    assert(ir_str.find("@lang_rt_make_sym") != std::string::npos);
    assert(ir_str.find("@lang_rt_val_free") != std::string::npos);
    assert(ir_str.find("@lang_rt_make_raw8") != std::string::npos);
    assert(ir_str.find("i64 42") != std::string::npos);

    // 2. Emit relocatable object file (.o) at O0 and O2
    for (uint8_t lvl : {uint8_t{0}, uint8_t{2}}) {
        Backend::LlvmEmitOptions obj_opts;
        obj_opts.kind = Backend::LlvmEmitKind::Object;
        obj_opts.opt_level = lvl;
        Backend::LlvmEmitResult obj_res = Backend::emit_llvm(ast, obj_opts);
        assert(obj_res.kind == Backend::LlvmEmitKind::Object);
        assert(!obj_res.bytes.empty());
        if (obj_res.format == "elf") {
            assert(obj_res.bytes.size() >= 4);
            assert(obj_res.bytes[0] == 0x7f && obj_res.bytes[1] == 'E' &&
                   obj_res.bytes[2] == 'L'  && obj_res.bytes[3] == 'F');
        }
    }
}

static void test_capabilities_llvm_emit() {
    Runtime::RuntimeContext rt;
    Eval::install_all_capabilities(rt);
    Eval::Evaluator ev(rt);
    Parser::Frontend fe;

    Runtime::PointerLayout caps_ptr = rt.current_frame()->field(rt.symbols.intern("capabilities"));
    Runtime::PointerLayout backends_ptr = rt.field(caps_ptr, rt.symbols.intern("backends"));
    Runtime::PointerLayout llvm_ptr = rt.field(backends_ptr, rt.symbols.intern("llvm"));

    if (!Backend::llvm_backend_available()) {
        assert(llvm_ptr.is_null());
        return;
    }

    assert(!llvm_ptr.is_null());

    // Register two small Layer 0 option-builder prototypes into root frame
    uint64_t p_opts_ir = rt.prototypes.create_ast(fe.parse(R"(
        #bind(kind, #allocate_val(ir, #deref(#field(#parent(#this), F)))) ;
        #bind(opt_level, #allocate_val(O2, #deref(#field(#parent(#this), F))))
    )"));
    uint64_t p_opts_obj = rt.prototypes.create_ast(fe.parse(R"(
        #bind(kind, #allocate_val(object, #deref(#field(#parent(#this), F))))
    )"));

    Runtime::ConstructingFrame* rf = rt.current_frame();
    rf->bind(rt.symbols.intern("p_opts_ir"), rf->allocate_val(rt.make_proto(p_opts_ir), false)->pointer());
    rf->bind(rt.symbols.intern("p_opts_obj"), rf->allocate_val(rt.make_proto(p_opts_obj), false)->pointer());

    // Invoke capabilities.backends.llvm.emit({ ast, options: { kind: ir, opt_level: O2 } }) and { kind: object }
    Runtime::Value res = ev.run(fe.parse(R"(
        #bind(F, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), false)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #bind(arena, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), new_arena))), #deref(#field(#this, F)))) ;
        #bind(sym, #allocate_val(hello_llvm, #deref(#field(#this, F)))) ;
        #bind(ast, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), word))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, sym)) ;

        #bind(options, #block(#deref(#field(#this, p_opts_ir)), #deref(#field(#this, F)))) ;
        #bind(art_ir, #allocate_val(#evaluate(#deref(#field(#field(#field(#field(#this, capabilities), backends), llvm), emit))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, options)) ;

        #bind(options, #block(#deref(#field(#this, p_opts_obj)), #deref(#field(#this, F)))) ;
        #bind(art_obj, #allocate_val(#evaluate(#deref(#field(#field(#field(#field(#this, capabilities), backends), llvm), emit))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, options)) ;

        #evaluate(#deref(#field(#field(#field(#this, capabilities), ast), destroy_arena))) ;
        #deref(#field(#this, art_ir))
    )"));

    Runtime::PointerLayout res_ptr = rt.current_frame()->allocate_val(res, false)->pointer();
    Runtime::Value ir_kind = rt.deref(rt.field(res_ptr, rt.symbols.intern("kind")));
    Runtime::Value ir_fmt = rt.deref(rt.field(res_ptr, rt.symbols.intern("format")));
    Runtime::PointerLayout meta_ptr = rt.field(res_ptr, rt.symbols.intern("meta"));
    Runtime::Value entry = rt.deref(rt.field(meta_ptr, rt.symbols.intern("entry")));
    Runtime::Value ir_bytes = rt.deref(rt.field(res_ptr, rt.symbols.intern("bytes")));

    assert(rt.symbols.name(ir_kind.as_pod<Runtime::SymbolId>()) == "ir");
    assert(rt.symbols.name(ir_fmt.as_pod<Runtime::SymbolId>()) == "llvm_ir");
    assert(rt.symbols.name(entry.as_pod<Runtime::SymbolId>()) == "lang_user_main");
    std::string_view ir_sv(reinterpret_cast<const char*>(ir_bytes.bytes.data()), ir_bytes.bytes.size());
    assert(ir_sv.find("@lang_user_main") != std::string_view::npos);
    assert(ir_sv.find("hello_llvm") != std::string_view::npos);

    // Also verify art_obj from root frame
    Runtime::PointerLayout art_obj_ptr = rt.current_frame()->field(rt.symbols.intern("art_obj"));
    Runtime::Value obj_kind = rt.deref(rt.field(art_obj_ptr, rt.symbols.intern("kind")));
    Runtime::Value obj_bytes = rt.deref(rt.field(art_obj_ptr, rt.symbols.intern("bytes")));
    assert(rt.symbols.name(obj_kind.as_pod<Runtime::SymbolId>()) == "object");
    assert(!obj_bytes.bytes.empty());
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
