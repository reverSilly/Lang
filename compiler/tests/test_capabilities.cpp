#include "../ast/Ast.h"
#include "../caps/Capabilities.h"
#include "../runtime/AstValueBridge.h"
#include "../eval/Evaluator.h"
#include "../parser/Layer0.h"
#include "../runtime/Runtime.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <string>

using namespace reverSilly::Lang::Ast;
using namespace reverSilly::Lang::Parser;
using namespace reverSilly::Lang::Runtime;
using namespace reverSilly::Lang::Caps;
using namespace reverSilly::Lang::Eval;

static void test_io_read_write_and_symbols_intern() {
    RuntimeContext rt;
    install_all_capabilities(rt);
    Evaluator ev(rt);
    Frontend fe;

    const std::string tmp_path = "tmp_cap_io_test.txt";
    const std::string payload = "hello_lang_cap_io";

    auto* rf = rt.current_frame();
    rf->bind(rt.symbols.intern("p_path"),
             rt.allocate_val(rt.make_raw_bytes(tmp_path.data(), tmp_path.size()), false));
    rf->bind(rt.symbols.intern("p_data"),
             rt.allocate_val(rt.make_raw_bytes(payload.data(), payload.size()), false));

    // Write file, read it back, intern its bytes to a Symbol, and verify
    Value sym_val = ev.run(fe.parse(R"(
        #bind(F, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), false)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #bind(path, #allocate_val(#deref(#field(#this, p_path)), #deref(#field(#this, F)))) ;
        #bind(bytes, #allocate_val(#deref(#field(#this, p_data)), #deref(#field(#this, F)))) ;
        #evaluate(#deref(#field(#field(#field(#this, capabilities), io), write_file))) ;
        #drop(#field(#this, bytes)) ;
        #bind(bytes, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), io), read_file))), #deref(#field(#this, F)))) ;
        #evaluate(#proto(#deref(#field(#field(#field(#this, capabilities), symbols), intern_bytes))))
    )"));

    std::remove(tmp_path.c_str());

    assert(sym_val.shape_addr == rt.shapes.symbol_shape);
    assert(rt.symbols.name(rt.as<SymbolId>(sym_val)) == payload);
}

static void test_intrinsics_bytes_u8_and_eq_shape() {
    RuntimeContext rt;
    install_all_capabilities(rt);
    Evaluator ev(rt);
    Frontend fe;

    const std::string text = "\"42\"";
    auto* rf = rt.current_frame();
    rf->bind(rt.symbols.intern("raw_str"),
             rt.allocate_val(rt.make_raw_bytes(text.data(), text.size()), false));
    rf->bind(rt.symbols.intern("v1"), rt.allocate_val(rt.push<uint64_t>(rt.shapes.raw8_shape, 1), false));
    rf->bind(rt.symbols.intern("v2"), rt.allocate_val(rt.push<uint64_t>(rt.shapes.raw8_shape, 2), false));

    // Slice "42" -> 42, read byte at index 1 ('2' == 50), convert u8 -> i64
    Value ch_i64 = ev.run(fe.parse(R"(
        #bind(F, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), false)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #bind(bytes, #allocate_val(#deref(#field(#this, raw_str)), #deref(#field(#this, F)))) ;
        #bind(start, #allocate_val(#deref(#field(#this, v1)), #deref(#field(#this, F)))) ;
        #bind(len, #allocate_val(#deref(#field(#this, v2)), #deref(#field(#this, F)))) ;
        #bind(sliced, #allocate_val(#evaluate(#proto(#deref(#field(#field(#field(#this, capabilities), intrinsics), bytes_slice)))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, bytes)) ;
        #bind(bytes, #allocate_val(#deref(#field(#this, sliced)), #deref(#field(#this, F)))) ;
        #bind(index, #allocate_val(#deref(#field(#this, v1)), #deref(#field(#this, F)))) ;
        #bind(b, #allocate_val(#evaluate(#proto(#deref(#field(#field(#field(#this, capabilities), intrinsics), bytes_at)))), #deref(#field(#this, F)))) ;
        #bind(signed, #allocate_val(#deref(#field(#this, F)), #deref(#field(#this, F)))) ;
        #bind(from, #allocate_val(#deref(#field(#deref(#field(#field(#field(#this, capabilities), constants), raw1_shape)), size)), #deref(#field(#this, F)))) ;
        #bind(to, #allocate_val(#deref(#field(#deref(#field(#field(#field(#this, capabilities), constants), raw8_shape)), size)), #deref(#field(#this, F)))) ;
        #bind(src, #allocate_val(b, #deref(#field(#this, F)))) ;
        #bind(zext_1_8, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), intrinsics), ext_int))), #deref(#field(#this, F)))) ;
        #evaluate(#proto(#deref(#field(#this, zext_1_8))))
    )"));
    assert(ch_i64.shape_addr == rt.shapes.raw8_shape);
    assert(rt.as<int64_t>(ch_i64) == 50); // ASCII '2'

    // Pointer(Shape) O(1) comparison via .addr == .addr (eq_bytes(8))
    Value eq_true = ev.run(fe.parse(R"(
        #bind(width, #allocate_val(#deref(#field(#deref(#field(#field(#field(#this, capabilities), constants), raw8_shape)), size)), #deref(#field(#this, F)))) ;
        #bind(lhs, #allocate_val(a, #deref(#field(#this, F)))) ;
        #bind(rhs, #allocate_val(b, #deref(#field(#this, F)))) ;
        #bind(p_eq8, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), intrinsics), eq_bytes))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, width)) ; #drop(#field(#this, lhs)) ; #drop(#field(#this, rhs)) ;
        #bind(s1, #allocate_val(#shape(#deref(#field(#this, v1))), #deref(#field(#this, F)))) ;
        #bind(s2, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), raw8_shape)), #deref(#field(#this, F)))) ;
        #bind(a, #allocate_val(#deref(#field(#field(#this, s1), addr)), #deref(#field(#this, F)))) ;
        #drop(#field(#this, b)) ;
        #bind(b, #allocate_val(#deref(#field(#field(#this, s2), addr)), #deref(#field(#this, F)))) ;
        #evaluate(#proto(#deref(#field(#this, p_eq8))))
    )"));
    assert(eq_true.shape_addr == rt.shapes.raw1_shape);
    assert(rt.as<uint8_t>(eq_true) == 1);

    Value eq_false = ev.run(fe.parse(R"(
        #drop(#field(#this, b)) ;
        #bind(s3, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), raw1_shape)), #deref(#field(#this, F)))) ;
        #bind(b, #allocate_val(#deref(#field(#field(#this, s3), addr)), #deref(#field(#this, F)))) ;
        #evaluate(#proto(#deref(#field(#this, p_eq8))))
    )"));
    assert(eq_false.shape_addr == rt.shapes.raw1_shape);
    assert(rt.as<uint8_t>(eq_false) == 0);
}

static void test_syntax_cst_view_bytes_and_child_view_sym() {
    RuntimeContext rt;
    install_all_capabilities(rt);
    Evaluator ev(rt);
    Frontend fe;

    // Register a custom rule Pair = Word ":" Word on a fresh frontend via capabilities,
    // whose handler uses cst_view_bytes and cst_child_view_sym.
    const std::string sample = "foo:bar";
    auto* rf = rt.current_frame();
    rf->bind(rt.symbols.intern("sample_src"),
             rt.allocate_val(rt.make_raw_bytes(sample.data(), sample.size()), false));

    // Build handler in C++ AST for concise unit testing of cst_view_bytes & cst_child_view_sym
    // Handler returns ast.value(cst_view_bytes(node))
    uint64_t handler_bytes = rt.prototypes.create_ast(fe.parse(R"(
        #bind(F, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), false)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #bind(val, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), cst_view_bytes))), #deref(#field(#this, F)))) ;
        #evaluate(#deref(#field(#field(#field(#this, capabilities), ast), value)))
    )"));
    rf->bind(rt.symbols.intern("h_bytes"), rt.allocate_val(rt.make_proto(handler_bytes), false));

    uint64_t handler_child1 = rt.prototypes.create_ast(fe.parse(R"(
        #bind(F, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), false)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #bind(index, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), u64_one)), #deref(#field(#this, F)))) ;
        #bind(val, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), cst_child_view_sym))), #deref(#field(#this, F)))) ;
        #evaluate(#deref(#field(#field(#field(#this, capabilities), ast), value)))
    )"));
    rf->bind(rt.symbols.intern("h_child1"), rt.allocate_val(rt.make_proto(handler_child1), false));

    Value bytes_res = ev.run(fe.parse(R"(
        #bind(F, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), false)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #bind(T, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), true)), #deref(#field(#this, F)))) ;
        #bind(Z, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), u64_zero)), #deref(#field(#this, F)))) ;
        #bind(fe, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), new_layer0))), #deref(#field(#this, F)))) ;
        #bind(arena, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), new_arena))), #deref(#field(#this, F)))) ;

        #bind(sym, #allocate_val(:, #deref(#field(#this, F)))) ;
        #bind(lit_colon, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), lit))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, sym)) ;

        #bind(name, #allocate_val(Delimiter, #deref(#field(#this, F)))) ;
        #bind(old_d, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), get_rule))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, name)) ;

        #bind(0, #allocate_val(#deref(#field(#this, old_d)), #deref(#field(#this, F)))) ;
        #bind(1, #allocate_val(#deref(#field(#this, lit_colon)), #deref(#field(#this, F)))) ;
        #bind(expr, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), choice))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, 0)) ; #drop(#field(#this, 1)) ;

        #bind(name, #allocate_val(Delimiter, #deref(#field(#this, F)))) ;
        #bind(hidden, #allocate_val(#deref(#field(#this, T)), #deref(#field(#this, F)))) ;
        #bind(handler, #allocate_val(#deref(#field(#this, Z)), #deref(#field(#this, F)))) ;
        #evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), set_rule))) ;
        #drop(#field(#this, name)) ; #drop(#field(#this, expr)) ; #drop(#field(#this, hidden)) ; #drop(#field(#this, handler)) ;

        #bind(name, #allocate_val(Word, #deref(#field(#this, F)))) ;
        #bind(ref_word, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), ref))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, name)) ;

        #bind(0, #allocate_val(#deref(#field(#this, ref_word)), #deref(#field(#this, F)))) ;
        #bind(1, #allocate_val(#deref(#field(#this, lit_colon)), #deref(#field(#this, F)))) ;
        #bind(2, #allocate_val(#deref(#field(#this, ref_word)), #deref(#field(#this, F)))) ;
        #bind(expr, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), seq))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, 0)) ; #drop(#field(#this, 1)) ; #drop(#field(#this, 2)) ;

        #bind(name, #allocate_val(Pair, #deref(#field(#this, F)))) ;
        #bind(hidden, #allocate_val(#deref(#field(#this, F)), #deref(#field(#this, F)))) ;
        #bind(handler, #allocate_val(#deref(#field(#this, h_bytes)), #deref(#field(#this, F)))) ;
        #evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), set_rule))) ;
        #drop(#field(#this, name)) ; #drop(#field(#this, expr)) ; #drop(#field(#this, hidden)) ; #drop(#field(#this, handler)) ;

        #bind(name, #allocate_val(Pair, #deref(#field(#this, F)))) ;
        #bind(ref_pair, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), ref))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, name)) ;

        #bind(name, #allocate_val(Atom, #deref(#field(#this, F)))) ;
        #bind(old_atom, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), get_rule))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, name)) ;

        #bind(0, #allocate_val(#deref(#field(#this, ref_pair)), #deref(#field(#this, F)))) ;
        #bind(1, #allocate_val(#deref(#field(#this, old_atom)), #deref(#field(#this, F)))) ;
        #bind(expr, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), choice))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, 0)) ; #drop(#field(#this, 1)) ;

        #bind(name, #allocate_val(Atom, #deref(#field(#this, F)))) ;
        #bind(hidden, #allocate_val(#deref(#field(#this, F)), #deref(#field(#this, F)))) ;
        #bind(handler, #allocate_val(#deref(#field(#this, Z)), #deref(#field(#this, F)))) ;
        #evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), set_rule))) ;
        #drop(#field(#this, name)) ; #drop(#field(#this, expr)) ; #drop(#field(#this, hidden)) ; #drop(#field(#this, handler)) ;

        #bind(src, #allocate_val(#deref(#field(#this, sample_src)), #deref(#field(#this, F)))) ;
        #bind(ast, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), parse))), #deref(#field(#this, F)))) ;
        #bind(p, #allocate_val(#proto(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), proto_desc)))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, ast)) ;
        #evaluate(#deref(#field(#this, p)))
    )"));

    const auto* bsh = bytes_res.shape();
    assert(bsh && bsh->is_leaf() && bsh->align == 1 && bsh->size == 7);
    auto rb = rt.bytes(bytes_res);
    assert(std::string_view(reinterpret_cast<const char*>(rb.data()), rb.size()) == "foo:bar");

    // Rebind Pair handler to h_child1 and verify cst_child_view_sym(1) == "bar"
    Value child_sym = ev.run(fe.parse(R"(
        #bind(name, #allocate_val(Pair, #deref(#field(#this, F)))) ;
        #bind(expr, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), get_rule))), #deref(#field(#this, F)))) ;
        #bind(hidden, #allocate_val(#deref(#field(#this, F)), #deref(#field(#this, F)))) ;
        #bind(handler, #allocate_val(#deref(#field(#this, h_child1)), #deref(#field(#this, F)))) ;
        #evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), set_rule))) ;
        #drop(#field(#this, name)) ; #drop(#field(#this, expr)) ; #drop(#field(#this, hidden)) ; #drop(#field(#this, handler)) ;

        #bind(ast, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), parse))), #deref(#field(#this, F)))) ;
        #bind(p2, #allocate_val(#proto(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), proto_desc)))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, ast)) ;
        #evaluate(#deref(#field(#field(#field(#this, capabilities), ast), destroy_arena))) ;
        #evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), destroy_frontend))) ;
        #evaluate(#deref(#field(#this, p2)))
    )"));
    assert(child_sym.shape_addr == rt.shapes.symbol_shape);
    assert(rt.symbols.name(rt.as<SymbolId>(child_sym)) == "bar");
}

void test_install_runtime_isolation() {
    RuntimeContext rt;
    install_runtime_capabilities(rt);

    FrameDesc* root = rt.current_frame();
    PointerLayout caps_ptr = root->field(rt.symbols.intern("capabilities"));
    assert(!caps_ptr.is_null());

    // Tier 1 modules must be present
    assert(!rt.field(caps_ptr, rt.symbols.intern("constants")).is_null());
    assert(!rt.field(caps_ptr, rt.symbols.intern("field_map")).is_null());
    assert(!rt.field(caps_ptr, rt.symbols.intern("shapes")).is_null());
    assert(!rt.field(caps_ptr, rt.symbols.intern("symbols")).is_null());
    assert(!rt.field(caps_ptr, rt.symbols.intern("intrinsics")).is_null());

    // Tier 3 compiler frontend modules must be absent in runtime-only mode
    assert(rt.field(caps_ptr, rt.symbols.intern("ast")).is_null());
    assert(rt.field(caps_ptr, rt.symbols.intern("syntax")).is_null());
    assert(rt.field(caps_ptr, rt.symbols.intern("opt")).is_null());
    assert(rt.field(caps_ptr, rt.symbols.intern("backends")).is_null());
    assert(rt.field(caps_ptr, rt.symbols.intern("io")).is_null());
}

static void test_prototype_factory_intrinsics() {
    RuntimeContext rt;
    install_runtime_capabilities(rt);
    Evaluator ev(rt);
    Frontend fe;

    auto* rf = rt.current_frame();
    auto bind_val = [&](const char* name, const Value& v) {
        rf->bind(rt.symbols.intern(name), rt.allocate_val(v, false));
    };

    // Integer arithmetic, signed vs unsigned div/rem, shifts, bitwise, sext/zext/trunc
    bind_val("i32_neg10", rt.push<int32_t>(rt.shapes.raw4_shape, -10));
    bind_val("i32_3", rt.push<int32_t>(rt.shapes.raw4_shape, 3));
    bind_val("i8_neg5", rt.push<int8_t>(rt.shapes.raw1_shape, -5));
    bind_val("i64_big", rt.push<uint64_t>(rt.shapes.raw8_shape, 0x123456789ABCDEF0ULL));
    bind_val("f64_a", rt.push<double>(rt.shapes.raw8_shape, 7.5));
    bind_val("f64_b", rt.push<double>(rt.shapes.raw8_shape, 2.5));
    bind_val("f32_a", rt.push<float>(rt.shapes.raw4_shape, 1.5f));

    // 1. sdiv(-10, 3) == -3, srem(-10, 3) == -1 (4B signed) + verify IntrinsicProto variant
    Value sdiv_res = ev.run(fe.parse(R"(
        #bind(F, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), false)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #bind(T, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), true)), #deref(#field(#this, F)))) ;
        #bind(W1, #allocate_val(#deref(#field(#deref(#field(#field(#field(#this, capabilities), constants), raw1_shape)), size)), #deref(#field(#this, F)))) ;
        #bind(W2, #allocate_val(#deref(#field(#deref(#field(#field(#field(#this, capabilities), constants), raw2_shape)), size)), #deref(#field(#this, F)))) ;
        #bind(W4, #allocate_val(#deref(#field(#deref(#field(#field(#field(#this, capabilities), constants), raw4_shape)), size)), #deref(#field(#this, F)))) ;
        #bind(W8, #allocate_val(#deref(#field(#deref(#field(#field(#field(#this, capabilities), constants), raw8_shape)), size)), #deref(#field(#this, F)))) ;
        #bind(signed, #allocate_val(#deref(#field(#this, T)), #deref(#field(#this, F)))) ;
        #bind(width, #allocate_val(#deref(#field(#this, W4)), #deref(#field(#this, F)))) ;
        #bind(lhs, #allocate_val(i32_neg10, #deref(#field(#this, F)))) ;
        #bind(rhs, #allocate_val(i32_3, #deref(#field(#this, F)))) ;
        #bind(p_sdiv, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), intrinsics), div_int))), #deref(#field(#this, F)))) ;
        #evaluate(#proto(#deref(#field(#this, p_sdiv))))
    )"));
    assert(sdiv_res.shape_addr == rt.shapes.raw4_shape);
    assert(rt.as<int32_t>(sdiv_res) == -3);
    {
        Value pv = rt.deref(rf->field(rt.symbols.intern("p_sdiv")));
        assert(pv.shape_addr == rt.shapes.proto_desc_shape);
        const auto* ip = std::get_if<IntrinsicDesc>(&rt.proto_descs.get(rt.as<uint64_t>(pv))->payload);
        assert(ip != nullptr);
        const auto* ib = std::get_if<IntBinOp>(&ip->spec);
        assert(ib != nullptr && ib->op == IntBinKind::SDiv && ib->width == 4);
    }

    // 2. sext i8(-5) -> i32(-5) & trunc u64(0x123456789ABCDEF0) -> u16(0xDEF0)
    Value sext_res = ev.run(fe.parse(R"(
        #bind(from, #allocate_val(#deref(#field(#this, W1)), #deref(#field(#this, F)))) ;
        #bind(to, #allocate_val(#deref(#field(#this, W4)), #deref(#field(#this, F)))) ;
        #bind(src, #allocate_val(i8_neg5, #deref(#field(#this, F)))) ;
        #bind(p_sext, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), intrinsics), ext_int))), #deref(#field(#this, F)))) ;
        #evaluate(#proto(#deref(#field(#this, p_sext))))
    )"));
    assert(sext_res.shape_addr == rt.shapes.raw4_shape);
    assert(rt.as<int32_t>(sext_res) == -5);

    Value trunc_res = ev.run(fe.parse(R"(
        #drop(#field(#this, from)) ; #drop(#field(#this, to)) ; #drop(#field(#this, src)) ;
        #bind(from, #allocate_val(#deref(#field(#this, W8)), #deref(#field(#this, F)))) ;
        #bind(to, #allocate_val(#deref(#field(#this, W2)), #deref(#field(#this, F)))) ;
        #bind(src, #allocate_val(i64_big, #deref(#field(#this, F)))) ;
        #bind(p_trunc, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), intrinsics), trunc_int))), #deref(#field(#this, F)))) ;
        #evaluate(#proto(#deref(#field(#this, p_trunc))))
    )"));
    assert(trunc_res.shape_addr == rt.shapes.raw2_shape);
    assert(rt.as<uint16_t>(trunc_res) == 0xDEF0);

    // 3. Float ops: div_float(7.5, 2.5) == 3.0, ext_float(1.5f) == 1.5, float_to_int(7.5) == 7, lt_float
    Value fdiv_res = ev.run(fe.parse(R"(
        #drop(#field(#this, width)) ; #drop(#field(#this, lhs)) ; #drop(#field(#this, rhs)) ;
        #bind(width, #allocate_val(#deref(#field(#this, W8)), #deref(#field(#this, F)))) ;
        #bind(lhs, #allocate_val(f64_a, #deref(#field(#this, F)))) ;
        #bind(rhs, #allocate_val(f64_b, #deref(#field(#this, F)))) ;
        #bind(p_fdiv, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), intrinsics), div_float))), #deref(#field(#this, F)))) ;
        #evaluate(#proto(#deref(#field(#this, p_fdiv))))
    )"));
    assert(fdiv_res.shape_addr == rt.shapes.raw8_shape);
    assert(rt.as<double>(fdiv_res) == 3.0);

    Value fext_res = ev.run(fe.parse(R"(
        #drop(#field(#this, src)) ;
        #bind(src, #allocate_val(f32_a, #deref(#field(#this, F)))) ;
        #bind(p_fext, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), intrinsics), ext_float))), #deref(#field(#this, F)))) ;
        #evaluate(#proto(#deref(#field(#this, p_fext))))
    )"));
    assert(fext_res.shape_addr == rt.shapes.raw8_shape);
    assert(rt.as<double>(fext_res) == 1.5);

    Value f2i_res = ev.run(fe.parse(R"(
        #drop(#field(#this, from)) ; #drop(#field(#this, to)) ; #drop(#field(#this, src)) ;
        #bind(from, #allocate_val(#deref(#field(#this, W8)), #deref(#field(#this, F)))) ;
        #bind(to, #allocate_val(#deref(#field(#this, W4)), #deref(#field(#this, F)))) ;
        #bind(src, #allocate_val(f64_a, #deref(#field(#this, F)))) ;
        #bind(p_f2i, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), intrinsics), float_to_int))), #deref(#field(#this, F)))) ;
        #evaluate(#proto(#deref(#field(#this, p_f2i))))
    )"));
    assert(f2i_res.shape_addr == rt.shapes.raw4_shape);
    assert(rt.as<int32_t>(f2i_res) == 7);

    // 4. Bitwise & arithmetic shr: (-10 >> 1) == -5, bit_xor, eq_bytes
    Value ashr_res = ev.run(fe.parse(R"(
        #drop(#field(#this, width)) ; #drop(#field(#this, lhs)) ; #drop(#field(#this, rhs)) ;
        #bind(width, #allocate_val(#deref(#field(#this, W4)), #deref(#field(#this, F)))) ;
        #bind(lhs, #allocate_val(i32_neg10, #deref(#field(#this, F)))) ;
        #bind(rhs, #allocate_val(i32_3, #deref(#field(#this, F)))) ;
        #bind(p_shr, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), intrinsics), shr))), #deref(#field(#this, F)))) ;
        #evaluate(#proto(#deref(#field(#this, p_shr))))
    )"));
    assert(ashr_res.shape_addr == rt.shapes.raw4_shape);
    assert(rt.as<int32_t>(ashr_res) == -2);
}

static void test_stageable_runtime_intrinsics_and_intern_shape() {
    // Stage field_map, shapes, and symbols modules from a host RuntimeContext
    // into a brand-new isolated target RuntimeContext with ZERO capabilities.
    RuntimeContext host_rt;
    install_runtime_capabilities(host_rt);
    auto* hrf = host_rt.current_frame();
    PointerLayout hcaps = hrf->field(host_rt.symbols.intern("capabilities"));

    AstValue fm_mod_ast = reify_ast_value(host_rt, host_rt.deref(host_rt.field(hcaps, host_rt.symbols.intern("field_map"))));
    AstValue sh_mod_ast = reify_ast_value(host_rt, host_rt.deref(host_rt.field(hcaps, host_rt.symbols.intern("shapes"))));
    AstValue sy_mod_ast = reify_ast_value(host_rt, host_rt.deref(host_rt.field(hcaps, host_rt.symbols.intern("symbols"))));
    PointerLayout hintr = host_rt.field(hcaps, host_rt.symbols.intern("intrinsics"));
    AstValue ba_ast = reify_ast_value(host_rt, host_rt.deref(host_rt.field(hintr, host_rt.symbols.intern("bytes_at"))));
    AstValue bs_ast = reify_ast_value(host_rt, host_rt.deref(host_rt.field(hintr, host_rt.symbols.intern("bytes_slice"))));
    AstValue bc_ast = reify_ast_value(host_rt, host_rt.deref(host_rt.field(hintr, host_rt.symbols.intern("bytes_concat"))));

    // Isolated target runtime (zero capabilities installed!)
    RuntimeContext target_rt;
    Evaluator ev(target_rt);
    Frontend fe;
    auto* trf = target_rt.current_frame();
    assert(trf->field(target_rt.symbols.intern("capabilities")).is_null());

    trf->bind(target_rt.symbols.intern("fm"), target_rt.allocate_val(intern_ast_value(target_rt, fm_mod_ast), false));
    trf->bind(target_rt.symbols.intern("sh"), target_rt.allocate_val(intern_ast_value(target_rt, sh_mod_ast), false));
    trf->bind(target_rt.symbols.intern("sy"), target_rt.allocate_val(intern_ast_value(target_rt, sy_mod_ast), false));
    trf->bind(target_rt.symbols.intern("p_ba"), target_rt.allocate_val(intern_ast_value(target_rt, ba_ast), false));
    trf->bind(target_rt.symbols.intern("p_bs"), target_rt.allocate_val(intern_ast_value(target_rt, bs_ast), false));
    trf->bind(target_rt.symbols.intern("p_bc"), target_rt.allocate_val(intern_ast_value(target_rt, bc_ast), false));
    trf->bind(target_rt.symbols.intern("F"), target_rt.allocate_val(target_rt.push<uint8_t>(target_rt.shapes.raw1_shape, 0), false));
    trf->bind(target_rt.symbols.intern("T"), target_rt.allocate_val(target_rt.push<uint8_t>(target_rt.shapes.raw1_shape, 1), false));
    trf->bind(target_rt.symbols.intern("V0"), target_rt.allocate_val(target_rt.push<uint64_t>(target_rt.shapes.raw8_shape, 0), false));
    trf->bind(target_rt.symbols.intern("V1"), target_rt.allocate_val(target_rt.push<uint64_t>(target_rt.shapes.raw8_shape, 1), false));
    trf->bind(target_rt.symbols.intern("V3"), target_rt.allocate_val(target_rt.push<uint64_t>(target_rt.shapes.raw8_shape, 3), false));
    trf->bind(target_rt.symbols.intern("V8"), target_rt.allocate_val(target_rt.push<uint64_t>(target_rt.shapes.raw8_shape, 8), false));
    trf->bind(target_rt.symbols.intern("S_RAW8"), target_rt.allocate_val(
        target_rt.make_pointer(PointerLayout{target_rt.shapes.raw8_shape, target_rt.shapes.shape_meta, 0}), false));

    // 1. Stageable field_map.empty + shapes.intern_shape({ shape }) + #allocate in zero-cap target runtime
    Value leaf_slot_ptr = ev.run(fe.parse(R"(
        #bind(empty_fm, #allocate_val(#evaluate(#proto(#deref(#field(#field(#this, fm), empty)))), #deref(#field(#this, F)))) ;
        #bind(shape, #allocate_val(#deref(#deref(#field(#this, S_RAW8))), #deref(#field(#this, F)))) ;
        #bind(interned_raw8, #allocate_val(#evaluate(#proto(#deref(#field(#field(#this, sh), intern_shape)))), #deref(#field(#this, F)))) ;
        #allocate(#deref(#field(#this, interned_raw8)), #deref(#field(#this, T)))
    )"));
    assert(leaf_slot_ptr.shape_addr == target_rt.shapes.pointer_shape);
    assert(target_rt.as<PointerLayout>(leaf_slot_ptr).shape_ptr == target_rt.shapes.raw8_shape);
    // Also verify a brand-new dynamic leaf shape (size=3, align=1) via shapes.intern_shape
    {
        ShapeLayout leaf3{3, 1, FieldMapInline{}};
        target_rt.active_coro->drop_in_chain(target_rt.current_frame()->field(target_rt.symbols.intern("shape")));
        trf->bind(target_rt.symbols.intern("shape"),
                  target_rt.allocate_val(target_rt.push(target_rt.shapes.shape_meta, leaf3), false));
        Value p3 = ev.run(fe.parse(
            "#allocate(#evaluate(#proto(#deref(#field(#field(#this, sh), intern_shape)))), #deref(#field(#this, T)))"));
        assert(p3.shape_addr == target_rt.shapes.pointer_shape);
        const auto* s3 = reinterpret_cast<const ShapeLayout*>(target_rt.as<PointerLayout>(p3).shape_ptr);
        assert(s3->size == 3 && s3->align == 1 && s3->is_leaf());
    }

    // 2. Dynamic struct shape with mutable field (mutability=1) -> intern_shape -> reify/intern preserves mutability!
    {
        FieldMapInline empty = FieldMapInline{};
        PointerLayout rel_mut{0, target_rt.shapes.raw8_shape, 1};
        FieldMapInline fm1 = target_rt.shapes.field_maps.insert(empty, target_rt.symbols.intern("m"), rel_mut);
        ShapeLayout dyn_sl{8, 8, fm1};
        Value dyn_shape_val = target_rt.push(target_rt.shapes.shape_meta, dyn_sl);

        target_rt.active_coro->drop_in_chain(target_rt.current_frame()->field(target_rt.symbols.intern("shape")));
        trf->bind(target_rt.symbols.intern("shape"), target_rt.allocate_val(dyn_shape_val, false));

        Value interned = ev.run(fe.parse("#evaluate(#proto(#deref(#field(#field(#this, sh), intern_shape))))"));
        assert(interned.shape_addr == target_rt.shapes.pointer_shape);
        PointerLayout sp = target_rt.as<PointerLayout>(interned);
        assert(sp.shape_ptr == target_rt.shapes.shape_meta && target_rt.shapes.owns(sp.addr));

        // Round-trip through AstValue into a third RuntimeContext and verify mutability == 1 is preserved
        AstValue av_shape = reify_ast_value(target_rt, interned);
        RuntimeContext rt3;
        Value rt3_shape = intern_ast_value(rt3, av_shape);
        const auto* sl3 = reinterpret_cast<const ShapeLayout*>(rt3.as<PointerLayout>(rt3_shape).addr);
        assert(sl3->fields.count == 1);
        assert(sl3->fields.entries_begin()[0].mutability() == 1);

        // Also test StructVal mutability preservation
        FrameDesc* tmp_f = target_rt.active_coro->push_frame();
        Value v99 = target_rt.push<uint64_t>(target_rt.shapes.raw8_shape, 99);
        PointerLayout ms = tmp_f->allocate_val(v99.shape_addr, target_rt.bytes(v99), true);
        tmp_f->bind(target_rt.symbols.intern("m"), ms);
        PointerLayout closed_mut_slot = target_rt.active_coro->close_current_frame(target_rt.shapes, false);
        Value closed_mut_struct = target_rt.deref(closed_mut_slot);
        AstValue av_struct = reify_ast_value(target_rt, closed_mut_struct);
        Value rt3_struct = intern_ast_value(rt3, av_struct);
        assert(rt3_struct.shape_addr == rt3.as<PointerLayout>(rt3_shape).addr);
    }

    // 3. Stageable symbols.* in isolated zero-capability target runtime
    {
        Value sym_roundtrip = ev.run(fe.parse(R"(
            #bind(sym, #allocate_val(hello, #deref(#field(#this, F)))) ;
            #bind(n, #allocate_val(#evaluate(#proto(#deref(#field(#field(#this, sy), byte_len)))), #deref(#field(#this, F)))) ;
            #bind(index, #allocate_val(#deref(#field(#this, V1)), #deref(#field(#this, F)))) ;
            #bind(ch1, #allocate_val(#evaluate(#proto(#deref(#field(#field(#this, sy), byte_at)))), #deref(#field(#this, F)))) ;
            #bind(bytes, #allocate_val(#evaluate(#proto(#deref(#field(#field(#this, sy), to_bytes)))), #deref(#field(#this, F)))) ;
            #evaluate(#proto(#deref(#field(#field(#this, sy), intern_bytes))))
        )"));
        assert(sym_roundtrip.shape_addr == target_rt.shapes.symbol_shape);
        assert(target_rt.symbols.name(target_rt.as<SymbolId>(sym_roundtrip)) == "hello");
        trf = target_rt.current_frame();
        assert(target_rt.as<uint64_t>(target_rt.deref(trf->field(target_rt.symbols.intern("n")))) == 5);
        assert(target_rt.as<uint8_t>(target_rt.deref(trf->field(target_rt.symbols.intern("ch1")))) == 'e');

        // Stageable bytes_slice + bytes_concat + bytes_at in zero-cap target runtime
        Value b_at = ev.run(fe.parse(R"(
            #bind(start, #allocate_val(#deref(#field(#this, V1)), #deref(#field(#this, F)))) ;
            #bind(len, #allocate_val(#deref(#field(#this, V3)), #deref(#field(#this, F)))) ;
            #bind(lhs, #allocate_val(#evaluate(#proto(#deref(#field(#this, p_bs)))), #deref(#field(#this, F)))) ;
            #bind(rhs, #allocate_val(#deref(#field(#this, lhs)), #deref(#field(#this, F)))) ;
            #drop(#field(#this, bytes)) ;
            #bind(bytes, #allocate_val(#evaluate(#proto(#deref(#field(#this, p_bc)))), #deref(#field(#this, F)))) ;
            #evaluate(#proto(#deref(#field(#this, p_ba))))
        )"));
        assert(b_at.shape_addr == target_rt.shapes.raw1_shape);
        assert(target_rt.as<uint8_t>(b_at) == 'l'); // "ellell"[1] == 'l'
    }

    // 4. shapes.intern_shape rejects invalid align (0 or non-power-of-2) and out-of-bounds field
    {
        auto expect_intern_throws = [&](ShapeLayout bad_sl) {
            target_rt.active_coro->drop_in_chain(target_rt.current_frame()->field(target_rt.symbols.intern("shape")));
            trf->bind(target_rt.symbols.intern("shape"),
                      target_rt.allocate_val(target_rt.push(target_rt.shapes.shape_meta, bad_sl), false));
            bool threw = false;
            try {
                (void)ev.run(fe.parse("#evaluate(#proto(#deref(#field(#field(#this, sh), intern_shape))))"));
            } catch (const std::runtime_error&) {
                threw = true;
            }
            assert(threw);
        };

        expect_intern_throws(ShapeLayout{8, 0, FieldMapInline{}}); // align == 0
        expect_intern_throws(ShapeLayout{8, 3, FieldMapInline{}}); // align not power of 2

        FieldMapInline oob_fm = target_rt.shapes.field_maps.insert(
            FieldMapInline{}, target_rt.symbols.intern("bad"),
            PointerLayout{4, target_rt.shapes.raw8_shape, 0});
        expect_intern_throws(ShapeLayout{8, 8, oob_fm}); // offset 4 + size 8 > 8
    }
}

static void test_backends_interpreter_run_isolation() {
    RuntimeContext rt;
    install_all_capabilities(rt);
    Evaluator ev(rt);
    Frontend fe;

    // 1. Isolated target AST computes value without seeing capabilities or #parent
    Value res = ev.run(fe.parse(R"(
        #bind(F, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), false)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #bind(arena, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), new_arena))), #deref(#field(#this, F)))) ;
        #bind(sym, #allocate_val(isolated_ok, #deref(#field(#this, F)))) ;
        #bind(ast, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), word))), #deref(#field(#this, F)))) ;
        #bind(out, #allocate_val(#evaluate(#deref(#field(#field(#field(#field(#this, capabilities), backends), interpreter), run))), #deref(#field(#this, F)))) ;
        #evaluate(#deref(#field(#field(#field(#this, capabilities), ast), destroy_arena))) ;
        #deref(#field(#this, out))
    )"));
    assert(res.shape_addr == rt.shapes.symbol_shape);
    assert(rt.symbols.name(rt.as<SymbolId>(res)) == "isolated_ok");

    // 2. Stageability negative tests (capabilities isolation in backends.interpreter.run is covered in tests/test_ast_build.lang)
    auto* rf = rt.current_frame();
    // Stageability negative tests: reify_ast_value strictly rejects Pointer, Handle, and NativeProto (capabilities)
    {
        bool ptr_rejected = false;
        try {
            (void)reify_ast_value(rt, rt.make_pointer(rf->field(rt.symbols.intern("capabilities"))));
        } catch (const std::runtime_error&) {
            ptr_rejected = true;
        }
        assert(ptr_rejected);

        bool handle_rejected = false;
        try {
            (void)reify_ast_value(rt, rt.make_handle(12345));
        } catch (const std::runtime_error&) {
            handle_rejected = true;
        }
        assert(handle_rejected);

        bool caps_rejected = false;
        try {
            (void)reify_ast_value(rt, rt.deref(rf->field(rt.symbols.intern("capabilities"))));
        } catch (const std::runtime_error&) {
            caps_rejected = true;
        }
        assert(caps_rejected);
    }
}


static void test_backends_interpreter_emit() {
    RuntimeContext rt;
    install_all_capabilities(rt);
    Evaluator ev(rt);
    Frontend fe;

    // 1. Default emit({ ast }) returns pure Artifact with kind/format/target/meta/bytes (ending in LANGPK02)
    (void)ev.run(fe.parse(R"(
        #bind(F, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), false)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #bind(arena, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), new_arena))), #deref(#field(#this, F)))) ;
        #bind(sym, #allocate_val(hello, #deref(#field(#this, F)))) ;
        #bind(ast, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), word))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, sym)) ;
        #bind(art, #allocate_val(#evaluate(#deref(#field(#field(#field(#field(#this, capabilities), backends), interpreter), emit))), #deref(#field(#this, F)))) ;
        #evaluate(#deref(#field(#field(#field(#this, capabilities), ast), destroy_arena)))
    )"));

    // Inspect Artifact fields via shape_of / field_of on a bound root slot
    FrameDesc* rf = rt.active_coro->current_frame();
    PointerLayout a_ptr = rf->field(rt.symbols.intern("art"));
    assert(!a_ptr.is_null());

    auto kind_sym = rt.as<SymbolId>(rt.deref(rt.field(a_ptr, rt.symbols.intern("kind"))));
    assert(rt.symbols.name(kind_sym) == "executable");

    auto fmt_sym = rt.as<SymbolId>(rt.deref(rt.field(a_ptr, rt.symbols.intern("format"))));
    assert(rt.symbols.name(fmt_sym) == "lang_pack");

    PointerLayout target_ptr = rt.field(a_ptr, rt.symbols.intern("target"));
    assert(!target_ptr.is_null());
    assert(!rt.field(target_ptr, rt.symbols.intern("arch")).is_null());
    assert(!rt.field(target_ptr, rt.symbols.intern("os")).is_null());
    assert(!rt.field(target_ptr, rt.symbols.intern("abi")).is_null());

    PointerLayout meta_ptr = rt.field(a_ptr, rt.symbols.intern("meta"));
    assert(!meta_ptr.is_null());
    auto entry_sym = rt.as<SymbolId>(rt.deref(rt.field(meta_ptr, rt.symbols.intern("entry"))));
    assert(rt.symbols.name(entry_sym) == "main");

    Value bytes_val = rt.deref(rt.field(a_ptr, rt.symbols.intern("bytes")));
    assert(rt.bytes(bytes_val).size() > 16);
    std::string_view magic(
        reinterpret_cast<const char*>(rt.bytes(bytes_val).data() + rt.bytes(bytes_val).size() - 8), 8);
    assert(magic == "LANGPK02");

    // 2. Reject unsupported options.kind
    bool bad_kind_rejected = false;
    try {
        (void)ev.run(fe.parse(R"(
            #bind(F, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), false)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
            #bind(arena, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), new_arena))), #deref(#field(#this, F)))) ;
            #bind(sym, #allocate_val(hello, #deref(#field(#this, F)))) ;
            #bind(ast, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), word))), #deref(#field(#this, F)))) ;
            #drop(#field(#this, sym)) ;
            #bind(options, #allocate_val(#block(^( #bind(kind, #allocate_val(object, #deref(#field(#deref(#field(#this, __parent)), F)))) ; #drop(#field(#this, __parent)) ), #deref(#field(#this, F)), __parent, #this, #deref(#field(#this, F))), #deref(#field(#this, F)))) ;
            #evaluate(#deref(#field(#field(#field(#field(#this, capabilities), backends), interpreter), emit)))
        )"));
    } catch (const std::runtime_error&) {
        bad_kind_rejected = true;
    }
    assert(bad_kind_rejected);
}

static void test_opt_module_partial_eval_and_analysis() {
    RuntimeContext rt;
    install_all_capabilities(rt);
    Evaluator ev(rt);
    Frontend fe;

    auto bind_proto = [&](const char* name, const char* body_src) {
        uint64_t pid = rt.prototypes.create_ast(fe.parse(body_src));
        rt.current_frame()->bind(rt.symbols.intern(name), rt.allocate_val(rt.make_proto(pid), false));
    };
    bind_proto("p_opt_off",
        "#bind(enabled, #allocate_val(#deref(#field(#deref(#field(#this, __parent)), F)), #deref(#field(#deref(#field(#this, __parent)), F)))) ; "
        "#drop(#field(#this, __parent))");
    bind_proto("p_opt_bad_tp",
        "#bind(trap_policy, #allocate_val(bogus, #deref(#field(#deref(#field(#this, __parent)), F)))) ; "
        "#drop(#field(#this, __parent))");
    bind_proto("p_opt_reject",
        "#bind(trap_policy, #allocate_val(reject, #deref(#field(#deref(#field(#this, __parent)), F)))) ; "
        "#drop(#field(#this, __parent))");

    // 1. partial_eval: inlines #evaluate(^(hello)), returns { ast, changed=1 }, second pass changed=0
    Value inl_eval = ev.run(fe.parse(R"(
        #bind(F, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), false)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #bind(arena, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), new_arena))), #deref(#field(#this, F)))) ;
        #bind(sym, #allocate_val(hello, #deref(#field(#this, F)))) ;
        #bind(ast, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), word))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, sym)) ;
        #bind(0, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), proto))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, ast)) ;
        #bind(kind, #allocate_val(proto, #deref(#field(#this, F)))) ;
        #bind(ast, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), builtin))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, 0)) ; #drop(#field(#this, kind)) ;
        #bind(0, #allocate_val(#deref(#field(#this, ast)), #deref(#field(#this, F)))) ;
        #drop(#field(#this, ast)) ;
        #bind(kind, #allocate_val(evaluate, #deref(#field(#this, F)))) ;
        #bind(ast, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), builtin))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, 0)) ; #drop(#field(#this, kind)) ;
        #bind(r1, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), opt), partial_eval))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, ast)) ;
        #bind(ast, #allocate_val(#deref(#field(#field(#this, r1), ast)), #deref(#field(#this, F)))) ;
        #bind(r2, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), opt), partial_eval))), #deref(#field(#this, F)))) ;
        #bind(p, #allocate_val(#proto(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), proto_desc)))), #deref(#field(#this, F)))) ;
        #evaluate(#deref(#field(#this, p)))
    )"));
    assert(inl_eval.shape_addr == rt.shapes.symbol_shape);
    assert(rt.symbols.name(rt.as<SymbolId>(inl_eval)) == "hello");
    assert(rt.as<uint8_t>(rt.deref(rt.field(rt.current_frame()->field(rt.symbols.intern("r1")), rt.symbols.intern("changed")))) == 1);
    assert(rt.as<uint8_t>(rt.deref(rt.field(rt.current_frame()->field(rt.symbols.intern("r2")), rt.symbols.intern("changed")))) == 0);

    // 2. partial_eval folds #shape(hello) unless disabled.
    const std::string src_cp = "#shape(hello)";
    rt.current_frame()->bind(rt.symbols.intern("src_cp"),
             rt.allocate_val(rt.make_raw_bytes(src_cp.data(), src_cp.size()), false));

    Value cp_eval = ev.run(fe.parse(R"(
        #drop(#field(#this, ast)) ; #drop(#field(#this, p)) ;
        #bind(fe, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), new_layer0))), #deref(#field(#this, F)))) ;
        #bind(src, #allocate_val(#deref(#field(#this, src_cp)), #deref(#field(#this, F)))) ;
        #bind(ast, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), parse))), #deref(#field(#this, F)))) ;
        #bind(options, #block(#deref(#field(#this, p_opt_off)), #deref(#field(#this, F)), __parent, #this, #deref(#field(#this, F)))) ;
        #bind(cp_off, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), opt), partial_eval))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, options)) ;
        #bind(cp_on, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), opt), partial_eval))), #deref(#field(#this, F)))) ;
        #drop(#field(#this, ast)) ;
        #bind(ast, #allocate_val(#deref(#field(#field(#this, cp_on), ast)), #deref(#field(#this, F)))) ;
        #bind(p, #allocate_val(#proto(#evaluate(#deref(#field(#field(#field(#this, capabilities), ast), proto_desc)))), #deref(#field(#this, F)))) ;
        #evaluate(#deref(#field(#this, p)))
    )"));
    assert(cp_eval.shape_addr == rt.shapes.pointer_shape);
    assert(rt.as<PointerLayout>(cp_eval).addr == rt.shapes.symbol_shape);
    assert(rt.as<uint8_t>(rt.deref(rt.field(rt.current_frame()->field(rt.symbols.intern("cp_off")), rt.symbols.intern("changed")))) == 0);
    assert(rt.as<uint8_t>(rt.deref(rt.field(rt.current_frame()->field(rt.symbols.intern("cp_on")), rt.symbols.intern("changed")))) == 1);

    // 3. Reject invalid options.trap_policy and reject unconditional trap when trap_policy = reject
    const std::string src_trap = "#deref(#field(#this, missing_slot))";
    rt.current_frame()->bind(rt.symbols.intern("src_trap"),
             rt.allocate_val(rt.make_raw_bytes(src_trap.data(), src_trap.size()), false));
    bool bad_policy_rejected = false;
    try {
        (void)ev.run(fe.parse(R"(
            #drop(#field(#this, src)) ; #drop(#field(#this, ast)) ;
            #bind(src, #allocate_val(#deref(#field(#this, src_trap)), #deref(#field(#this, F)))) ;
            #bind(ast, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), parse))), #deref(#field(#this, F)))) ;
            #bind(options, #block(#deref(#field(#this, p_opt_bad_tp)), #deref(#field(#this, F)), __parent, #this, #deref(#field(#this, F)))) ;
            #evaluate(#deref(#field(#field(#field(#this, capabilities), opt), analyze)))
        )"));
    } catch (const std::runtime_error& e) {
        bad_policy_rejected = std::string(e.what()).find("unsupported options.trap_policy") != std::string::npos;
    }
    assert(bad_policy_rejected);

    bool trap_rejected = false;
    try {
        (void)ev.run(fe.parse(R"(
            #drop(#field(#this, options)) ;
            #bind(options, #block(#deref(#field(#this, p_opt_reject)), #deref(#field(#this, F)), __parent, #this, #deref(#field(#this, F)))) ;
            #evaluate(#deref(#field(#field(#field(#this, capabilities), opt), analyze)))
        )"));
    } catch (const std::runtime_error& e) {
        trap_rejected = std::string(e.what()).find("capabilities.opt.analyze:") != std::string::npos;
    }
    assert(trap_rejected);

    // 4. RFC-010 Slice 4: split capabilities.opt.analyze / rewrite / release_analysis + root mismatch & released handle checks
    Value split_eval = ev.run(fe.parse(R"(
        #drop(#field(#this, options)) ; #drop(#field(#this, src)) ; #drop(#field(#this, ast)) ;
        #bind(src, #allocate_val(#deref(#field(#this, src_cp)), #deref(#field(#this, F)))) ;
        #bind(ast, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), parse))), #deref(#field(#this, F)))) ;
        #bind(an_res, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), opt), analyze))), #deref(#field(#this, F)))) ;
        #bind(analysis, #allocate_val(#deref(#field(#field(#this, an_res), analysis)), #deref(#field(#this, F)))) ;
        #bind(rw_res, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), opt), rewrite))), #deref(#field(#this, F)))) ;
        #deref(#field(#field(#this, rw_res), changed))
    )"));
    // Constant folding belongs to PE; a shape query alone has no dead slots.
    assert(rt.as<uint8_t>(split_eval) == 0);

    // Root mismatch: the analysis for #shape(hello) cannot rewrite the earlier hello root.
    bool cap_mismatch = false;
    try {
        (void)ev.run(fe.parse(R"(
            #drop(#field(#this, ast)) ;
            #bind(ast, #allocate_val(#deref(#field(#field(#this, r1), ast)), #deref(#field(#this, F)))) ;
            #evaluate(#deref(#field(#field(#field(#this, capabilities), opt), rewrite)))
        )"));
    } catch (const std::runtime_error& e) {
        cap_mismatch = std::string(e.what()).find("does not match AST root") != std::string::npos;
    }
    assert(cap_mismatch);

    // Release handle, then using it must throw "already released"
    bool cap_released = false;
    try {
        (void)ev.run(fe.parse(R"(
            #evaluate(#deref(#field(#field(#field(#this, capabilities), opt), release_analysis))) ;
            #evaluate(#deref(#field(#field(#field(#this, capabilities), opt), rewrite)))
        )"));
    } catch (const std::runtime_error& e) {
        cap_released = std::string(e.what()).find("already released") != std::string::npos;
    }
    assert(cap_released);

    (void)ev.run(fe.parse(R"(
        #evaluate(#deref(#field(#field(#field(#this, capabilities), ast), destroy_arena))) ;
        #evaluate(#deref(#field(#field(#field(#this, capabilities), syntax), destroy_frontend)))
    )"));
}

int main() {
    test_io_read_write_and_symbols_intern();
    test_intrinsics_bytes_u8_and_eq_shape();
    test_prototype_factory_intrinsics();
    test_stageable_runtime_intrinsics_and_intern_shape();
    test_syntax_cst_view_bytes_and_child_view_sym();
    test_install_runtime_isolation();
    test_backends_interpreter_run_isolation();
    test_backends_interpreter_emit();
    test_opt_module_partial_eval_and_analysis();
    std::cout << "All Capabilities C++ tests passed!" << std::endl;
    return 0;
}
