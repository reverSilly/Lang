#include "../ast/Ast.h"
#include "../caps/Capabilities.h"
#include "../runtime/AstValueBridge.h"
#include "../eval/Evaluator.h"
#include "../parser/Layer0.h"
#include "../runtime/Runtime.h"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace reverSilly::Lang::Ast;
using namespace reverSilly::Lang::Parser;
using namespace reverSilly::Lang::Runtime;
using namespace reverSilly::Lang::Caps;
using namespace reverSilly::Lang::Eval;

static Value make_abi(RuntimeContext& rt, uint64_t args_s, uint64_t ret_s) {
    FrameDesc* tmp = rt.active_coro->push_frame();
    auto v_args = rt.make_pointer(PointerLayout{args_s, rt.shapes.shape_meta, 0});
    tmp->bind(rt.symbols.intern("args"), tmp->allocate_val(v_args.shape_addr, rt.bytes(v_args), false));
    auto v_ret = rt.make_pointer(PointerLayout{ret_s, rt.shapes.shape_meta, 0});
    tmp->bind(rt.symbols.intern("ret"), tmp->allocate_val(v_ret.shape_addr, rt.bytes(v_ret), false));
    auto v_cc = rt.make_symbol(rt.symbols.intern("c"));
    tmp->bind(rt.symbols.intern("cc"), tmp->allocate_val(v_cc.shape_addr, rt.bytes(v_cc), false));
    return rt.deref(rt.active_coro->close_current_frame(rt.shapes, false));
}

static void test_ffi_extern_symbol_named_and_positional() {
    RuntimeContext rt;
    install_runtime_with_ffi(rt);
    Evaluator ev(rt);
    Frontend fe;

    // Verify install_runtime_with_ffi mounts Tier 1 + Tier 2 (ffi) and excludes Tier 3
    FrameDesc* root = rt.current_frame();
    PointerLayout caps_ptr = root->field(rt.symbols.intern("capabilities"));
    assert(!rt.field(caps_ptr, rt.symbols.intern("ffi")).is_null());
    assert(rt.field(caps_ptr, rt.symbols.intern("syntax")).is_null());
    assert(rt.field(caps_ptr, rt.symbols.intern("ast")).is_null());

    const std::string empty_lib = "";
    const std::string sym_strlen = "strlen";
    const std::string sym_abs = "abs";
    const std::string hello_cstr = std::string("hello_ffi", 9) + '\0';

    uint64_t strlen_args = rt.shapes.intern_struct_auto({
        {rt.symbols.intern("s"), rt.shapes.raw8_shape, 0},
    });
    uint64_t abs_args = rt.shapes.intern_struct_auto({
        {rt.symbols.intern("0"), rt.shapes.raw4_shape, 0},
    });

    root = rt.current_frame();
    root->bind(rt.symbols.intern("empty_lib"),
               rt.allocate_val(rt.make_raw_bytes(empty_lib), false));
    root->bind(rt.symbols.intern("sym_strlen"),
               rt.allocate_val(rt.make_raw_bytes(sym_strlen), false));
    root->bind(rt.symbols.intern("sym_abs"),
               rt.allocate_val(rt.make_raw_bytes(sym_abs), false));
    Value v_abi_strlen = make_abi(rt, strlen_args, rt.shapes.raw8_shape);
    Value v_abi_abs = make_abi(rt, abs_args, rt.shapes.raw4_shape);
    root = rt.current_frame();
    root->bind(rt.symbols.intern("abi_strlen"), rt.allocate_val(v_abi_strlen, false));
    root->bind(rt.symbols.intern("abi_abs"), rt.allocate_val(v_abi_abs, false));
    root->bind(rt.symbols.intern("hello_bytes"),
               rt.allocate_val(rt.make_raw_bytes(hello_cstr), false));
    root->bind(rt.symbols.intern("neg42"),
               rt.allocate_val(rt.push<int32_t>(rt.shapes.raw4_shape, -42), false));

    // 1. Named argument call: strlen(s = .hello_bytes.addr) -> 9
    Value len_val = ev.run(fe.parse(R"(
        #bind(F, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), false)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #bind(lib, #allocate_val(#deref(#field(#this, empty_lib)), #deref(#field(#this, F)))) ;
        #bind(name, #allocate_val(#deref(#field(#this, sym_strlen)), #deref(#field(#this, F)))) ;
        #bind(abi, #allocate_val(#deref(#field(#this, abi_strlen)), #deref(#field(#this, F)))) ;
        #bind(c_strlen, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ffi), extern_symbol))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, name)) ; #drop(#field(#this, abi)) ;

        #bind(p_hello, #allocate_val(#field(#this, hello_bytes), #deref(#field(#this, F)))) ;
        #bind(s, #allocate_val(#deref(#field(#field(#this, p_hello), addr)), #deref(#field(#this, F)))) ;
        #evaluate(#proto(#deref(#field(#this, c_strlen))))
    )"));
    assert(len_val.shape_addr == rt.shapes.raw8_shape);
    assert(rt.as<uint64_t>(len_val) == 9);

    // Verify pure-data FfiExternDesc variant & stageability via reify_ast_value
    Value desc_v = rt.deref(root->field(rt.symbols.intern("c_strlen")));
    assert(desc_v.shape_addr == rt.shapes.proto_desc_shape);
    const ProtoDescObject* dobj = rt.proto_descs.get(rt.as<uint64_t>(desc_v));
    const auto* fp = std::get_if<FfiExternDesc>(&dobj->payload);
    assert(fp != nullptr);
    assert(fp->binding.lib_name.empty());
    assert(fp->binding.symbol_name == "strlen");
    assert(fp->binding.args_shape_addr == strlen_args);
    assert(fp->binding.ret_shape_addr == rt.shapes.raw8_shape);
    AstValue lifted = reify_ast_value(rt, desc_v);
    assert(std::holds_alternative<FfiExternVal>(lifted.data));

    // 2. Positional argument call with 32-bit int return: abs(0 = -42) -> 42
    Value abs_val = ev.run(fe.parse(R"(
        #bind(name, #allocate_val(#deref(#field(#this, sym_abs)), #deref(#field(#this, F)))) ;
        #bind(abi, #allocate_val(#deref(#field(#this, abi_abs)), #deref(#field(#this, F)))) ;
        #bind(c_abs, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ffi), extern_symbol))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, name)) ; #drop(#field(#this, abi)) ;

        #bind(0, #allocate_val(#deref(#field(#this, neg42)), #deref(#field(#this, F)))) ;
        #evaluate(#proto(#deref(#field(#this, c_abs))))
    )"));
    assert(abs_val.shape_addr == rt.shapes.raw4_shape);
    assert(rt.as<int32_t>(abs_val) == 42);
}

static void test_ffi_f64_tag_struct_by_value_and_layout_check() {
    RuntimeContext rt;
    install_runtime_with_ffi(rt);
    Evaluator ev(rt);
    Frontend fe;

    uint64_t f64_shape = rt.shapes.intern_struct_auto({
        {rt.symbols.intern("__raw"), rt.shapes.raw8_shape, 0},
        {rt.symbols.intern("__f64_tag"), rt.shapes.unit_shape, 0},
    });
    uint64_t div_t_shape = rt.shapes.intern_struct_auto({
        {rt.symbols.intern("quot"), rt.shapes.raw4_shape, 0},
        {rt.symbols.intern("rem"), rt.shapes.raw4_shape, 0},
    });
    // Manually packed struct (non-C-ABI offsets: 1B @0 + 4B @1, size=5) -> rejected eagerly by extern_symbol!
    uint64_t bad_packed_shape = rt.shapes.intern_struct(
        {
            FieldEntry{rt.symbols.intern("a"), static_cast<uint8_t>(SlotState::Live), {},
                       PointerLayout{0, rt.shapes.raw1_shape, 0}},
            FieldEntry{rt.symbols.intern("b"), static_cast<uint8_t>(SlotState::Live), {},
                       PointerLayout{1, rt.shapes.raw4_shape, 0}},
        },
        5, 1);

    uint64_t strtod_args = rt.shapes.intern_struct_auto({
        {rt.symbols.intern("nptr"), rt.shapes.raw8_shape, 0},
        {rt.symbols.intern("endptr"), rt.shapes.raw8_shape, 0},
    });
    uint64_t div_args = rt.shapes.intern_struct_auto({
        {rt.symbols.intern("numer"), rt.shapes.raw4_shape, 0},
        {rt.symbols.intern("denom"), rt.shapes.raw4_shape, 0},
    });

    const std::string empty_lib = "";
    const std::string sym_strtod = "strtod";
    const std::string sym_div = "div";
    const std::string pi_cstr = std::string("3.14159", 7) + '\0';

    FrameDesc* root = rt.current_frame();
    root->bind(rt.symbols.intern("empty_lib"),
               rt.allocate_val(rt.make_raw_bytes(empty_lib), false));
    root->bind(rt.symbols.intern("sym_strtod"),
               rt.allocate_val(rt.make_raw_bytes(sym_strtod), false));
    root->bind(rt.symbols.intern("sym_div"),
               rt.allocate_val(rt.make_raw_bytes(sym_div), false));
    Value v_abi_strtod = make_abi(rt, strtod_args, f64_shape);
    Value v_abi_div = make_abi(rt, div_args, div_t_shape);
    Value v_abi_bad = make_abi(rt, div_args, bad_packed_shape);
    root = rt.current_frame();
    root->bind(rt.symbols.intern("abi_strtod"), rt.allocate_val(v_abi_strtod, false));
    root->bind(rt.symbols.intern("abi_div"), rt.allocate_val(v_abi_div, false));
    root->bind(rt.symbols.intern("abi_bad_packed"), rt.allocate_val(v_abi_bad, false));
    root->bind(rt.symbols.intern("pi_bytes"),
               rt.allocate_val(rt.make_raw_bytes(pi_cstr), false));
    root->bind(rt.symbols.intern("v17"),
               rt.allocate_val(rt.push<int32_t>(rt.shapes.raw4_shape, 17), false));
    root->bind(rt.symbols.intern("v5"),
               rt.allocate_val(rt.push<int32_t>(rt.shapes.raw4_shape, 5), false));

    // 1. Float return via __f64_tag: strtod("3.14159", NULL) -> 3.14159
    Value pi_val = ev.run(fe.parse(R"(
        #bind(F, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), false)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #bind(Z, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), u64_zero)), #deref(#field(#this, F)))) ;
        #bind(lib, #allocate_val(#deref(#field(#this, empty_lib)), #deref(#field(#this, F)))) ;

        #bind(name, #allocate_val(#deref(#field(#this, sym_strtod)), #deref(#field(#this, F)))) ;
        #bind(abi, #allocate_val(#deref(#field(#this, abi_strtod)), #deref(#field(#this, F)))) ;
        #bind(c_strtod, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ffi), extern_symbol))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, name)) ; #drop(#field(#this, abi)) ;

        #bind(p_pi, #allocate_val(#field(#this, pi_bytes), #deref(#field(#this, F)))) ;
        #bind(nptr, #allocate_val(#deref(#field(#field(#this, p_pi), addr)), #deref(#field(#this, F)))) ;
        #bind(endptr, #allocate_val(#deref(#field(#this, Z)), #deref(#field(#this, F)))) ;
        #evaluate(#proto(#deref(#field(#this, c_strtod))))
    )"));
    assert(pi_val.shape_addr == f64_shape);
    assert(std::fabs(rt.as<double>(pi_val) - 3.14159) < 1e-9);

    // 2. Composite C struct return by value: div(17, 5) -> { quot = 3, rem = 2 }
    Value div_val = ev.run(fe.parse(R"(
        #bind(name, #allocate_val(#deref(#field(#this, sym_div)), #deref(#field(#this, F)))) ;
        #bind(abi, #allocate_val(#deref(#field(#this, abi_div)), #deref(#field(#this, F)))) ;
        #bind(c_div, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ffi), extern_symbol))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, name)) ; #drop(#field(#this, abi)) ;

        #bind(numer, #allocate_val(#deref(#field(#this, v17)), #deref(#field(#this, F)))) ;
        #bind(denom, #allocate_val(#deref(#field(#this, v5)), #deref(#field(#this, F)))) ;
        #evaluate(#proto(#deref(#field(#this, c_div))))
    )"));
    assert(div_val.shape_addr == div_t_shape);
    PointerLayout d_slot = rt.allocate_val(div_val, false);
    int32_t quot = rt.as<int32_t>(rt.deref(rt.field(d_slot, rt.symbols.intern("quot"))));
    int32_t rem = rt.as<int32_t>(rt.deref(rt.field(d_slot, rt.symbols.intern("rem"))));
    assert(quot == 3 && rem == 2);

    // 3. Shape mismatch on argument must throw with readable expected vs actual Shape
    bool arg_threw = false;
    try {
        (void)ev.run(fe.parse(R"(
            #drop(#field(#this, numer)) ;
            #bind(numer, #allocate_val(#deref(#field(#this, Z)), #deref(#field(#this, F)))) ;
            #evaluate(#proto(#deref(#field(#this, c_div))))
        )"));
    } catch (const std::runtime_error& e) {
        std::string msg = e.what();
        assert(msg.find("expected raw4") != std::string::npos);
        assert(msg.find("got raw8") != std::string::npos);
        arg_threw = true;
    }
    assert(arg_threw);

    // 3b. Passing a Pointer where raw4 is expected must report "got Pointer"
    bool ptr_arg_threw = false;
    try {
        (void)ev.run(fe.parse(R"(
            #drop(#field(#this, numer)) ;
            #bind(numer, #allocate_val(#field(#this, Z), #deref(#field(#this, F)))) ;
            #evaluate(#proto(#deref(#field(#this, c_div))))
        )"));
    } catch (const std::runtime_error& e) {
        std::string msg = e.what();
        assert(msg.find("expected raw4") != std::string::npos);
        assert(msg.find("got Pointer") != std::string::npos);
        ptr_arg_threw = true;
    }
    assert(ptr_arg_threw);

    // 4. Non-C-ABI packed struct layout must be rejected eagerly by extern_symbol
    bool layout_threw = false;
    try {
        (void)ev.run(fe.parse(R"(
            #bind(name, #allocate_val(#deref(#field(#this, sym_div)), #deref(#field(#this, F)))) ;
            #bind(abi, #allocate_val(#deref(#field(#this, abi_bad_packed)), #deref(#field(#this, F)))) ;
            #evaluate(#deref(#field(#field(#field(#this, capabilities), ffi), extern_symbol)))
        )"));
    } catch (const std::runtime_error&) {
        layout_threw = true;
    }
    assert(layout_threw);
}

static int32_t sample_add_i32(int32_t a, int32_t b) { return a + b; }

static void test_ffi_bind_ptr_two_stage_indirect_call() {
    RuntimeContext rt;
    install_runtime_with_ffi(rt);
    Evaluator ev(rt);
    Frontend fe;

    uint64_t add_args = rt.shapes.intern_struct_auto({
        {rt.symbols.intern("0"), rt.shapes.raw4_shape, 0},
        {rt.symbols.intern("1"), rt.shapes.raw4_shape, 0},
    });
    FrameDesc* tmp = rt.active_coro->push_frame();
    auto v_args = rt.make_pointer(PointerLayout{add_args, rt.shapes.shape_meta, 0});
    tmp->bind(rt.symbols.intern("args"), tmp->allocate_val(v_args.shape_addr, rt.bytes(v_args), false));
    auto v_ret = rt.make_pointer(PointerLayout{rt.shapes.raw4_shape, rt.shapes.shape_meta, 0});
    tmp->bind(rt.symbols.intern("ret"), tmp->allocate_val(v_ret.shape_addr, rt.bytes(v_ret), false));
    auto v_cc = rt.make_symbol(rt.symbols.intern("c"));
    tmp->bind(rt.symbols.intern("cc"), tmp->allocate_val(v_cc.shape_addr, rt.bytes(v_cc), false));
    Value abi_add = rt.deref(rt.active_coro->close_current_frame(rt.shapes, false));

    FrameDesc* root = rt.current_frame();
    root->bind(rt.symbols.intern("abi_add"), rt.allocate_val(abi_add, false));
    root->bind(rt.symbols.intern("raw_fn_ptr"),
               rt.allocate_val(rt.push<uint64_t>(
                   rt.shapes.raw8_shape, reinterpret_cast<uint64_t>(&sample_add_i32)), false));
    root->bind(rt.symbols.intern("v19"),
               rt.allocate_val(rt.push<int32_t>(rt.shapes.raw4_shape, 19), false));
    root->bind(rt.symbols.intern("v23"),
               rt.allocate_val(rt.push<int32_t>(rt.shapes.raw4_shape, 23), false));

    // Stage 1 (compile-time): bind_ptr({ fn := target_fn, abi }) -> FfiBindPtrProto (stageable)
    // Stage 2 (runtime): #evaluate(binder) reading `target_fn` -> NativeProto (non-stageable)
    // Stage 3 (runtime): #evaluate(bound) reading clean `0`, `1` args -> 42
    Value res = ev.run(fe.parse(R"(
        #bind(F, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), false)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #bind(fn, #allocate_val(target_fn, #deref(#field(#this, F)))) ;
        #bind(abi, #allocate_val(#deref(#field(#this, abi_add)), #deref(#field(#this, F)))) ;
        #bind(binder, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ffi), bind_ptr))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, fn)) ; #drop(#field(#this, abi)) ;

        #bind(target_fn, #allocate_val(#deref(#field(#this, raw_fn_ptr)), #deref(#field(#this, F)))) ;
        #bind(bound_fn, #allocate_val(#evaluate(#proto(#deref(#field(#this, binder)))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, target_fn)) ;

        #bind(0, #allocate_val(#deref(#field(#this, v19)), #deref(#field(#this, F)))) ;
        #bind(1, #allocate_val(#deref(#field(#this, v23)), #deref(#field(#this, F)))) ;
        #evaluate(#deref(#field(#this, bound_fn)))
    )"));
    assert(res.shape_addr == rt.shapes.raw4_shape);
    assert(rt.as<int32_t>(res) == 42);

    // Stage 1 binder IS stageable into AstValue; Stage 2 bound_fn MUST be rejected!
    Value binder_v = rt.deref(root->field(rt.symbols.intern("binder")));
    AstValue lifted_binder = reify_ast_value(rt, binder_v);
    assert(std::holds_alternative<FfiBindPtrVal>(lifted_binder.data));

    Value bound_v = rt.deref(root->field(rt.symbols.intern("bound_fn")));
    bool bound_rejected = false;
    try {
        (void)reify_ast_value(rt, bound_v);
    } catch (const std::runtime_error&) {
        bound_rejected = true;
    }
    assert(bound_rejected);
}

static void test_ffi_extern_load_time_materialization() {
    AstShape raw4{4, 4, {}};
    AstShape abs_args{4, 4, {AstField{"0", 0, raw4, 0}}};

    // 1. Valid symbol nested inside a StructVal + AstProtoVal -> materialized into NativeProto at load time.
    FfiExternVal abs_fv{"", "abs", abs_args, raw4, "c"};
    StructVal mod_sv{8, 8, {{"c_abs", 0, AstValue{abs_fv}, 0}}};
    ExprPtr mod_expr = make_expr<ValueExpr>(AstValue{mod_sv});

    int32_t neg77 = -77;
    std::vector<uint8_t> neg77_bytes(4);
    std::memcpy(neg77_bytes.data(), &neg77, 4);

    ExprPtr body = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_expr<BuiltinExpr>(BuiltinKind::Bind, std::vector<ExprPtr>{
            make_expr<ValueExpr>(AstValue{SymbolVal{"0"}}),
            make_expr<BuiltinExpr>(BuiltinKind::AllocateVal, std::vector<ExprPtr>{
                make_expr<ValueExpr>(AstValue{RawBytes{4, neg77_bytes}}),
                make_expr<ValueExpr>(AstValue{RawBytes{1, {0}}}),
            }),
        }),
        make_expr<BuiltinExpr>(BuiltinKind::Bind, std::vector<ExprPtr>{
            make_expr<ValueExpr>(AstValue{SymbolVal{"m"}}),
            make_expr<BuiltinExpr>(BuiltinKind::AllocateVal, std::vector<ExprPtr>{
                mod_expr,
                make_expr<ValueExpr>(AstValue{RawBytes{1, {0}}}),
            }),
        }),
        make_expr<BuiltinExpr>(BuiltinKind::Evaluate, std::vector<ExprPtr>{
            make_expr<BuiltinExpr>(BuiltinKind::Proto, std::vector<ExprPtr>{
                make_expr<BuiltinExpr>(BuiltinKind::Deref, std::vector<ExprPtr>{
                    make_expr<BuiltinExpr>(BuiltinKind::Field, std::vector<ExprPtr>{
                        make_expr<BuiltinExpr>(BuiltinKind::Field, std::vector<ExprPtr>{
                            make_expr<BuiltinExpr>(BuiltinKind::This, std::vector<ExprPtr>{}),
                            make_expr<ValueExpr>(AstValue{SymbolVal{"m"}}),
                        }),
                        make_expr<ValueExpr>(AstValue{SymbolVal{"c_abs"}}),
                    }),
                }),
            }),
        }),
    });
    ExprPtr root = make_expr<BuiltinExpr>(BuiltinKind::Evaluate, std::vector<ExprPtr>{
        make_expr<BuiltinExpr>(BuiltinKind::Proto, std::vector<ExprPtr>{
            make_expr<ValueExpr>(AstValue{AstProtoVal{body}}),
        }),
    });

    {
        RuntimeContext rt;
        Evaluator ev(rt);
        Value res = ev.run(root);
        assert(res.shape_addr == rt.shapes.raw4_shape);
        assert(rt.as<int32_t>(res) == 77);

        // Confirm the lifted slot holds a pure ProtoDesc (FfiExternDesc), and #proto() caches a NativeProto.
        PointerLayout m_ptr = rt.current_frame()->field(rt.symbols.intern("m"));
        Value desc_val = rt.deref(rt.field(m_ptr, rt.symbols.intern("c_abs")));
        assert(desc_val.shape_addr == rt.shapes.proto_desc_shape);
        auto cached_p = rt.proto_descs.cached_proto(rt.as<uint64_t>(desc_val));
        assert(cached_p.has_value());
        const PrototypeObject* pobj = rt.prototypes.get(*cached_p);
        assert(std::holds_alternative<NativeProto>(pobj->payload));
        bool reify_rejected = false;
        try {
            (void)reify_ast_value(rt, rt.make_proto(*cached_p));
        } catch (const std::runtime_error&) {
            reify_rejected = true;
        }
        assert(reify_rejected);
    }

    // 2. Missing symbol MUST fail when instantiated via #proto(desc).
    {
        FfiExternVal bad_fv{"", "__lang_nonexistent_ffi_symbol_12345", abs_args, raw4, "c"};
        ExprPtr bad_inst = make_expr<BuiltinExpr>(BuiltinKind::Proto, std::vector<ExprPtr>{
            make_expr<ValueExpr>(AstValue{bad_fv}),
        });

        RuntimeContext rt;
        Evaluator ev(rt);
        bool failed_at_proto = false;
        try {
            (void)ev.run(bad_inst);
        } catch (const std::runtime_error&) {
            failed_at_proto = true;
        }
        assert(failed_at_proto);
    }
}

int main() {
    test_ffi_extern_symbol_named_and_positional();
    test_ffi_f64_tag_struct_by_value_and_layout_check();
    test_ffi_bind_ptr_two_stage_indirect_call();
    test_ffi_extern_load_time_materialization();
    std::cout << "All FFI C++ tests passed!" << std::endl;
    return 0;
}
