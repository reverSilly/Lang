#include "../ast/Ast.h"
#include "../caps/Capabilities.h"
#include "../runtime/AstValueBridge.h"
#include "../eval/Evaluator.h"
#include "../parser/Layer0.h"
#include "../runtime/Runtime.h"

#include <cassert>
#include <cstdint>
#include <iostream>
#include <string>

using namespace reverSilly::Lang::Ast;
using namespace reverSilly::Lang::Parser;
using namespace reverSilly::Lang::Runtime;
using namespace reverSilly::Lang::Caps;
using namespace reverSilly::Lang::Eval;

static void test_pure_layer0_slots_and_intrinsics() {
    RuntimeContext rt;
    install_all_capabilities(rt);
    Evaluator ev(rt);
    Frontend fe;

    auto root_frame = rt.current_frame();
    PointerLayout s_10 = rt.allocate_val(rt.push<int64_t>(rt.shapes.raw8_shape, 10), false);
    root_frame->bind(rt.symbols.intern("v10"), s_10);
    PointerLayout s_32 = rt.allocate_val(rt.push<int64_t>(rt.shapes.raw8_shape, 32), false);
    root_frame->bind(rt.symbols.intern("v32"), s_32);

    const char* src = R"(
        #bind(F, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), false)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #bind(width, #allocate_val(#deref(#field(#deref(#field(#field(#field(#this, capabilities), constants), raw8_shape)), size)), #deref(#field(#this, F)))) ;
        #bind(lhs, #allocate_val(a, #deref(#field(#this, F)))) ;
        #bind(rhs, #allocate_val(b, #deref(#field(#this, F)))) ;
        #bind(add8, #allocate_val(#evaluate(#deref(#field(#field(#field(#this, capabilities), intrinsics), add_int))), #deref(#field(#this, F)))) ;
        #bind(a, #allocate_val(#deref(#field(#this, v10)), #deref(#field(#this, F)))) ;
        #bind(b, #allocate_val(#deref(#field(#this, v32)), #deref(#field(#this, F)))) ;
        #evaluate(#proto(#deref(#field(#this, add8))))
    )";

    Value res = ev.run(fe.parse(src));
    assert(res.shape_addr == rt.shapes.raw8_shape);
    assert(rt.as<int64_t>(res) == 42);
}

static void test_block_flatten_break_and_branch() {
    RuntimeContext rt;
    install_all_capabilities(rt);
    Evaluator ev(rt);
    Frontend fe;

    ExprPtr blk_body = fe.parse(R"(
        #bind(x, #allocate_val(hello, #deref(#field(#field(#field(#deref(#field(#this, __parent)), capabilities), constants), false)))) ;
        #bind(y, #allocate_val(world, #deref(#field(#field(#field(#deref(#field(#this, __parent)), capabilities), constants), false)))) ;
        #drop(#field(#this, y)) ;
        #drop(#field(#this, __parent))
    )");
    uint64_t blk_proto = rt.prototypes.create_ast(blk_body);
    PointerLayout p_slot = rt.allocate_val(rt.make_proto(blk_proto), false);
    rt.current_frame()->bind(rt.symbols.intern("blk_p"), p_slot);

    Value closed_ptr_val = ev.run(fe.parse(
        "#block(#deref(#field(#this, blk_p)), #deref(#field(#field(#field(#this, capabilities), constants), false)), "
        "__parent, #this, #deref(#field(#field(#field(#this, capabilities), constants), false)))"));
    assert(closed_ptr_val.shape_addr == rt.shapes.pointer_shape);
    PointerLayout closed_ptr = rt.as<PointerLayout>(closed_ptr_val);
    assert(!closed_ptr.is_null() && closed_ptr.mutability == 0);
    const ShapeLayout* cs = reinterpret_cast<const ShapeLayout*>(closed_ptr.shape_ptr);
    assert(cs->fields.count == 1);
    assert(cs->fields.entries_begin()[0].sym == rt.symbols.intern("x"));

    // Direct zero-copy #bind of unbound slot R_B returned by #block
    bool bound_ok = rt.current_frame()->bind(rt.symbols.intern("closed_obj"), closed_ptr);
    assert(bound_ok);
    (void)bound_ok;

    Value count_val = ev.run(fe.parse(R"(
        #bind(s, #allocate_val(#shape(#deref(#field(#this, closed_obj))), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #bind(map, #allocate_val(#deref(#field(#deref(#field(#this, s)), fields)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #evaluate(#proto(#deref(#field(#field(#field(#this, capabilities), field_map), count))))
    )"));
    assert(rt.as<uint64_t>(count_val) == 1);

    ExprPtr brk_body = fe.parse("#break(early_exit) ; unreachable");
    uint64_t brk_proto = rt.prototypes.create_ast(brk_body);
    PointerLayout bp_slot = rt.allocate_val(rt.make_proto(brk_proto), false);
    rt.current_frame()->bind(rt.symbols.intern("brk_p"), bp_slot);

    Value brk_ptr_val = ev.run(fe.parse(
        "#block(#deref(#field(#this, brk_p)), #deref(#field(#field(#field(#this, capabilities), constants), true)))"));
    assert(brk_ptr_val.shape_addr == rt.shapes.pointer_shape);
    PointerLayout brk_ptr = rt.as<PointerLayout>(brk_ptr_val);
    assert(!brk_ptr.is_null() && brk_ptr.mutability == 1 && brk_ptr.shape_ptr == rt.shapes.symbol_shape);
    Value brk_res = rt.deref(brk_ptr);
    assert(rt.symbols.name(rt.as<SymbolId>(brk_res)) == "early_exit");
    // Mutable R_B returned by #block(p, true) can be overwritten directly
    rt.write(brk_ptr, rt.make_symbol(rt.symbols.intern("mutated_exit")));
    assert(rt.symbols.name(rt.as<SymbolId>(rt.deref(brk_ptr))) == "mutated_exit");

    uint64_t p_yes = rt.prototypes.create_ast(fe.parse("yes_branch"));
    uint64_t p_no = rt.prototypes.create_ast(fe.parse("no_branch"));
    rt.current_frame()->bind(rt.symbols.intern("p_yes"), rt.allocate_val(rt.make_proto(p_yes), false));
    rt.current_frame()->bind(rt.symbols.intern("p_no"), rt.allocate_val(rt.make_proto(p_no), false));

    Value b_true = ev.run(fe.parse(
        "#branch(#deref(#field(#field(#field(#this, capabilities), constants), true)), "
        "#deref(#field(#this, p_yes)), #deref(#field(#this, p_no)))"));
    assert(rt.symbols.name(rt.as<SymbolId>(b_true)) == "yes_branch");

    // Multi-level seeded __parent chain + direct field lookup returns null on root/unit
    uint64_t inner2_p = rt.prototypes.create_ast(fe.parse(
        "#break(#deref(#field(#deref(#field(#deref(#field(#this, __parent)), __parent)), outer_tag)))"));
    uint64_t mid_p = rt.prototypes.create_ast(make_expr<BuiltinExpr>(
        BuiltinKind::Break,
        std::vector<ExprPtr>{make_expr<BuiltinExpr>(
            BuiltinKind::Deref,
            std::vector<ExprPtr>{make_expr<BuiltinExpr>(
                BuiltinKind::Block,
                std::vector<ExprPtr>{
                    make_expr<BuiltinExpr>(BuiltinKind::Proto, std::vector<ExprPtr>{make_expr<ValueExpr>(reify_ast_value(rt, rt.make_proto_desc(rt.proto_descs.intern_ast(rt.prototypes.get(inner2_p)->payload.index() == 0 ? std::get<AstProto>(rt.prototypes.get(inner2_p)->payload).ast : nullptr))))}),
                    make_expr<ValueExpr>(reify_ast_value(rt, rt.push<uint8_t>(rt.shapes.raw1_shape, 0))),
                    make_symbol_expr("__parent"),
                    make_expr<BuiltinExpr>(BuiltinKind::This, std::vector<ExprPtr>{}),
                    make_expr<ValueExpr>(reify_ast_value(rt, rt.push<uint8_t>(rt.shapes.raw1_shape, 0))),
                })})}));
    rt.current_frame()->bind(
        rt.symbols.intern("outer_tag"),
        rt.allocate_val(rt.make_symbol(rt.symbols.intern("grandparent_ok")), false));
    rt.current_frame()->bind(
        rt.symbols.intern("mid_p"),
        rt.allocate_val(rt.make_proto(mid_p), false));

    Value gp_ptr_val = ev.run(fe.parse(
        "#block(#deref(#field(#this, mid_p)), #deref(#field(#field(#field(#this, capabilities), constants), false)), "
        "__parent, #this, #deref(#field(#field(#field(#this, capabilities), constants), false)))"));
    assert(gp_ptr_val.shape_addr == rt.shapes.pointer_shape);
    Value gp_res = rt.deref(rt.as<PointerLayout>(gp_ptr_val));
    assert(gp_res.shape_addr == rt.shapes.symbol_shape);
    assert(rt.symbols.name(rt.as<SymbolId>(gp_res)) == "grandparent_ok");

    Value root_par = ev.run(fe.parse("#field(#this, __parent)"));
    assert(rt.as<PointerLayout>(root_par).is_null());

    // Empty closed unit struct has no __parent field
    rt.current_frame()->bind(
        rt.symbols.intern("u_slot"),
        rt.allocate_val(rt.make_unit(), false));
    Value non_frame_par = ev.run(fe.parse("#field(#field(#this, u_slot), __parent)"));
    assert(rt.as<PointerLayout>(non_frame_par).is_null());
}

static void test_coroutines_unified_frame_reflection_and_destroy() {
    RuntimeContext rt;
    install_all_capabilities(rt);
    Evaluator ev(rt);
    Frontend fe;

    assert(rt.coroutines.live_count() == 1);

    // Worker coroutine:
    // 1. Binds `secret` in its root frame
    // 2. Enters a nested #block, binds `nested_var`, then yields `first_reply` back to #caller
    // 3. Upon second resume, exits via root #break(#deref(#in))
    ExprPtr inner_body = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_expr<BuiltinExpr>(
            BuiltinKind::Bind,
            std::vector<ExprPtr>{
                make_symbol_expr("nested_var"),
                make_expr<BuiltinExpr>(
                    BuiltinKind::AllocateVal,
                    std::vector<ExprPtr>{make_symbol_expr("inner_val"), make_expr<ValueExpr>(reify_ast_value(rt, rt.push<uint8_t>(rt.shapes.raw1_shape, 0)))}),
            }),
        fe.parse("#resume(#caller, first_reply)"),
    });
    uint64_t inner_proto = rt.prototypes.create_ast(inner_body);

    ExprPtr worker_ast = make_expr<SequenceExpr>(std::vector<ExprPtr>{
        make_expr<BuiltinExpr>(
            BuiltinKind::Bind,
            std::vector<ExprPtr>{
                make_symbol_expr("secret"),
                make_expr<BuiltinExpr>(
                    BuiltinKind::AllocateVal,
                    std::vector<ExprPtr>{make_symbol_expr("root_val"), make_expr<ValueExpr>(reify_ast_value(rt, rt.push<uint8_t>(rt.shapes.raw1_shape, 0)))}),
            }),
        make_expr<BuiltinExpr>(
            BuiltinKind::Block,
            std::vector<ExprPtr>{
                make_expr<BuiltinExpr>(BuiltinKind::Proto, std::vector<ExprPtr>{make_expr<ValueExpr>(reify_ast_value(rt, rt.make_proto_desc(rt.proto_descs.intern_ast(std::get<AstProto>(rt.prototypes.get(inner_proto)->payload).ast))))}),
                make_expr<ValueExpr>(reify_ast_value(rt, rt.push<uint8_t>(rt.shapes.raw1_shape, 0))),
            }),
        fe.parse("#break(#deref(#in))"),
    });

    uint64_t worker_proto = rt.prototypes.create_ast(worker_ast);
    rt.current_frame()->bind(
        rt.symbols.intern("worker_p"),
        rt.allocate_val(rt.make_proto(worker_proto), false));
    rt.current_frame()->bind(
        rt.symbols.intern("stack_sz"),
        rt.allocate_val(rt.push<uint64_t>(rt.shapes.raw8_shape, 1024ULL * 1024ULL), false));

    // Resume #1: worker suspends INSIDE nested #block!
    // Verify #coro_root_frame(coro) exposes unified ShapeLayout containing:
    //   slot 0: `secret` (sym != 0, Live)
    //   slot 1: active child open frame (sym == 0, Live, sub_shape.size > 0) containing `nested_var`!
    Value root_ptr_val = ev.run(fe.parse(R"(
        #bind(coro, #allocate_val(#new(#deref(#field(#this, worker_p)), #deref(#field(#this, stack_sz)), #deref(#field(#this, stack_sz))), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #resume(#deref(#field(#this, coro)), first_in) ;
        #bind(r1, #allocate_val(#deref(#in), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #coro_root_frame(#deref(#field(#this, coro)))
    )"));

    PointerLayout root_fp = rt.as<PointerLayout>(root_ptr_val);
    assert(!root_fp.is_null() && root_fp.shape_ptr != 0);
    const auto* root_shape = reinterpret_cast<const ShapeLayout*>(root_fp.shape_ptr);
    assert(root_shape->size > 0); // open frame real byte span on frame_stack
    assert(root_shape->fields.count == 2); // `secret` + active child open frame!

    // Access `secret` directly via unified #field on #coro_root_frame!
    PointerLayout p_secret = rt.field(root_fp, rt.symbols.intern("secret"));
    assert(rt.symbols.name(rt.as<SymbolId>(rt.deref(p_secret))) == "root_val");

    // Descend into active child frame (slot 1: sym == 0, Live, sub_shape->size > 0) -> compute top_frame!
    FieldEntry child_fe = root_shape->fields.at(1);
    assert(child_fe.sym == 0 && child_fe.slot_state() == SlotState::Live);
    PointerLayout child_fp{root_fp.addr + child_fe.offset(), child_fe.sub_shape_addr(), child_fe.mutability()};
    const auto* child_shape = reinterpret_cast<const ShapeLayout*>(child_fp.shape_ptr);
    assert(child_shape->size > 0 && child_shape->fields.count == 1);
    PointerLayout p_nested = rt.field(child_fp, rt.symbols.intern("nested_var"));
    assert(rt.symbols.name(rt.as<SymbolId>(rt.deref(p_nested))) == "inner_val");

    // Resume #2 -> worker finishes via root #break(#deref(#in)) and is automatically reclaimed!
    Value final_val = ev.run(fe.parse(R"(
        #resume(#deref(#field(#this, coro)), second_in) ;
        #deref(#in)
    )"));
    assert(rt.symbols.name(rt.as<SymbolId>(final_val)) == "second_in");
    assert(rt.coroutines.live_count() == 1);

    // Core #destroy(coro) on an abandoned suspended coroutine
    Value destroyed = ev.run(fe.parse(R"(
        #bind(abandoned, #allocate_val(#new(#deref(#field(#this, worker_p)), #deref(#field(#this, stack_sz)), #deref(#field(#this, stack_sz))), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
        #destroy(#deref(#field(#this, abandoned)))
    )"));
    assert(rt.as<uint8_t>(destroyed) == 1);
    assert(rt.coroutines.live_count() == 1);

    // #new rejects 0 for frame_bytes or scratch_bytes
    bool zero_threw = false;
    try {
        (void)ev.run(fe.parse(
            "#new(#deref(#field(#this, worker_p)), "
            "#deref(#field(#field(#field(#this, capabilities), constants), u64_zero)), "
            "#deref(#field(#this, stack_sz)))"));
    } catch (const std::runtime_error&) {
        zero_threw = true;
    }
    assert(zero_threw);
}

static void test_runtime_error_diagnostics() {
    RuntimeContext rt;
    Evaluator ev(rt);
    Frontend fe;
    install_all_capabilities(rt);

    // #deref on missing field reports missing field name and current #this fields
    bool threw = false;
    try {
        ev.run(fe.parse(R"(
            #bind(F, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), false)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
            #bind(alpha, #allocate_val(hello, #deref(#field(#this, F)))) ;
            #deref(#field(#this, missing_slot))
        )"));
    } catch (const std::runtime_error& e) {
        threw = true;
        std::string msg = e.what();
        assert(msg.find("field 'missing_slot' not found") != std::string::npos);
        assert(msg.find("#this has {size=") != std::string::npos);
        assert(msg.find("fields=[") != std::string::npos);
        assert(msg.find("alpha") != std::string::npos);
    }
    assert(threw);

    // #write shape mismatch reports destination vs value shape
    threw = false;
    try {
        ev.run(fe.parse(R"(
            #bind(T, #allocate_val(#deref(#field(#field(#field(#this, capabilities), constants), true)), #deref(#field(#field(#field(#this, capabilities), constants), false)))) ;
            #bind(x, #allocate_val(sym_a, #deref(#field(#this, T)))) ;
            #write(#field(#this, x), #deref(#field(#this, T)))
        )"));
    } catch (const std::runtime_error& e) {
        threw = true;
        std::string msg = e.what();
        assert(msg.find("#write: shape mismatch") != std::string::npos);
        assert(msg.find("destination expects") != std::string::npos);
        assert(msg.find("got raw1") != std::string::npos);
    }
    assert(threw);
}

static void test_two_pass_unaligned_in_place_close() {
    RuntimeContext rt;
    FrameDesc* root = rt.current_frame();

    // Intentionally misalign frame_stack by 1 byte (e.g. 0x...1) before pushing child frame!
    (void)root->allocate_val(rt.shapes.raw1_shape, rt.bytes(rt.push<uint8_t>(rt.shapes.raw1_shape, 0xAA)), false);
    uint8_t* dst_ptr = rt.active_coro->frame_stack.mark();
    assert((reinterpret_cast<uintptr_t>(dst_ptr) & 7ULL) == 1ULL);

    FrameDesc* child = rt.active_coro->push_frame();
    // Populate child with the exact counterexample layout: raw1 (src_off=0), raw8 (src_off=7), raw1 (src_off=15)
    // plus an unbound temp slot and a ZST slot to verify compaction, alignment, and padding zeroing.
    PointerLayout p_a = child->allocate_val(rt.shapes.raw1_shape, rt.bytes(rt.push<uint8_t>(rt.shapes.raw1_shape, 0x11)), false);
    assert(child->bind(rt.symbols.intern("a"), p_a));
    (void)child->allocate_val(rt.shapes.raw1_shape, rt.bytes(rt.push<uint8_t>(rt.shapes.raw1_shape, 0xFF)), false); // unbound garbage
    PointerLayout p_b = child->allocate_val(rt.shapes.raw8_shape, rt.bytes(rt.push<uint64_t>(rt.shapes.raw8_shape, 0x1122334455667788ULL)), false);
    assert(child->bind(rt.symbols.intern("b"), p_b));
    PointerLayout p_c = child->allocate_val(rt.shapes.raw1_shape, rt.bytes(rt.push<uint8_t>(rt.shapes.raw1_shape, 0x22)), false);
    assert(child->bind(rt.symbols.intern("c"), p_c));
    PointerLayout p_z = child->allocate_val(rt.shapes.unit_shape, {}, false);
    assert(child->bind(rt.symbols.intern("z"), p_z));

    Value placed = rt.active_coro->finish_frame_close(rt.shapes, dst_ptr);
    PointerLayout closed_slot = rt.current_frame()->register_live_slot(placed.ptr, placed.shape_addr, false);

    assert((closed_slot.addr & 7ULL) == 0ULL); // aligned to max_align (8)
    const auto* cs = reinterpret_cast<const ShapeLayout*>(closed_slot.shape_ptr);
    assert(cs->size == 24 && cs->align == 8 && cs->fields.count == 4);
    assert(rt.as<uint8_t>(rt.deref(rt.field(closed_slot, rt.symbols.intern("a")))) == 0x11);
    assert(rt.as<uint64_t>(rt.deref(rt.field(closed_slot, rt.symbols.intern("b")))) == 0x1122334455667788ULL);
    assert(rt.as<uint8_t>(rt.deref(rt.field(closed_slot, rt.symbols.intern("c")))) == 0x22);
    // Verify padding bytes [1..7] and [17..23] are zeroed
    const uint8_t* raw = reinterpret_cast<const uint8_t*>(closed_slot.addr);
    for (size_t i = 1; i < 8; ++i) assert(raw[i] == 0);
    for (size_t i = 17; i < 24; ++i) assert(raw[i] == 0);

    // ZST child close: child does NOT bump +1, dynamic parent register_live_slot handles +1 step
    uint8_t* z_dst1 = rt.active_coro->frame_stack.mark();
    (void)rt.active_coro->push_frame();
    Value z1_placed = rt.active_coro->finish_frame_close(rt.shapes, z_dst1);
    assert(rt.active_coro->frame_stack.mark() == z_dst1); // child close did not pollute ZST +1
    PointerLayout z1_slot = rt.current_frame()->register_live_slot(z1_placed.ptr, z1_placed.shape_addr, false);
    assert(rt.active_coro->frame_stack.mark() == z_dst1 + 1); // parent did +1 step
    uint8_t* z_dst2 = rt.active_coro->frame_stack.mark();
    (void)rt.active_coro->push_frame();
    Value z2_placed = rt.active_coro->finish_frame_close(rt.shapes, z_dst2);
    PointerLayout z2_slot = rt.current_frame()->register_live_slot(z2_placed.ptr, z2_placed.shape_addr, false);
    assert(z1_slot.addr != z2_slot.addr);
}

int main() {
    test_pure_layer0_slots_and_intrinsics();
    test_two_pass_unaligned_in_place_close();
    test_block_flatten_break_and_branch();
    test_coroutines_unified_frame_reflection_and_destroy();
    test_runtime_error_diagnostics();
    std::cout << "All Step 3 tests passed!" << std::endl;
    return 0;
}
