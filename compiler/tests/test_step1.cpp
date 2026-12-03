#include "../ast/Ast.h"
#include "../runtime/Runtime.h"

#include <cassert>
#include <cstdint>
#include <iostream>
#include <string>

using namespace reverSilly::Lang::Runtime;
using namespace reverSilly::Lang::Ast;

static void test_symbol_pool() {
    SymbolPool pool;
    SymbolId a1 = pool.intern("alpha");
    SymbolId b1 = pool.intern("beta");
    SymbolId a2 = pool.intern("alpha");
    assert(a1 == a2);
    // Deterministic 64-bit content hash: independent pools agree on SymbolId
    SymbolPool pool2;
    assert(pool2.intern("alpha") == a1);
    assert(pool2.intern("beta") == b1);
    assert(a1 != b1);
    assert(pool.name(a1) == "alpha");
    assert(pool.name(b1) == "beta");
    assert(pool.size() == 2);
}

static void test_field_map_small_and_large_open_addressing() {
    RuntimeContext rt;
    auto& fm = rt.shapes.field_maps;

    FieldMapInline m = FieldMapArena::empty();
    assert(FieldMapArena::is_empty(m));
    assert(FieldMapArena::count(m) == 0);
    assert(FieldMapArena::get(m, rt.symbols.intern("x")).is_null());

    for (uint32_t i = 0; i < 20; ++i) {
        SymbolId sym = rt.symbols.intern("f_" + std::to_string(i));
        m = fm.insert(m, sym, PointerLayout{i * 8ULL, rt.shapes.raw8_shape, static_cast<uint8_t>(i % 2)});
    }
    assert(!FieldMapArena::is_empty(m));
    assert(FieldMapArena::count(m) == 20);
    assert(m.buckets_ptr != 0);
    assert(m.bucket_mask == 63);

    for (uint32_t i = 0; i < 20; ++i) {
        SymbolId sym = rt.symbols.intern("f_" + std::to_string(i));
        PointerLayout p = FieldMapArena::get(m, sym);
        assert(!p.is_null() && p.addr == i * 8ULL && p.shape_ptr == rt.shapes.raw8_shape);
        FieldEntry fe = FieldMapArena::at(m, i);
        assert(fe.sym == sym && fe.slot_state() == SlotState::Live && fe.offset() == i * 8ULL);
    }
    assert(FieldMapArena::get(m, rt.symbols.intern("missing")).is_null());
}

static void test_shape_bootstrap_and_interning() {
    RuntimeContext rt;
    auto& s = rt.shapes;

    const auto* shape_meta = reinterpret_cast<const ShapeLayout*>(s.shape_meta);
    assert(shape_meta->size == sizeof(ShapeLayout)); // 40B
    assert(shape_meta->align == 8);
    assert(!shape_meta->is_leaf());
    assert(shape_meta->fields.count == 4);
    assert(shape_meta->fields.buckets_ptr == 0);

    const auto* ptr_shape = reinterpret_cast<const ShapeLayout*>(s.pointer_shape);
    assert(ptr_shape->size == sizeof(PointerLayout)); // 24B

    const auto* fe_shape = reinterpret_cast<const ShapeLayout*>(s.field_entry_shape);
    assert(fe_shape->size == sizeof(FieldEntry)); // 40B (sym @0, state @8, ptr @16)
    assert(fe_shape->fields.count == 3);

    uint64_t leaf4_a = s.intern_leaf(4, 4);
    assert(leaf4_a == s.raw4_shape);
    assert(reinterpret_cast<const ShapeLayout*>(leaf4_a)->is_leaf());

    uint64_t i32_shape = s.intern_struct_auto({
        {rt.symbols.intern("__raw"), s.raw4_shape, 0},
        {rt.symbols.intern("__i32_tag"), s.unit_shape, 0},
    });
    uint64_t u32_shape = s.intern_struct_auto({
        {rt.symbols.intern("__raw"), s.raw4_shape, 0},
        {rt.symbols.intern("__u32_tag"), s.unit_shape, 0},
    });
    assert(i32_shape != u32_shape);
    assert(reinterpret_cast<const ShapeLayout*>(i32_shape)->size == 4);

    PointerLayout z_ptr{0, s.pointer_shape, 1};
    PointerLayout rel_shape_ptr = s.field_of(z_ptr, rt.symbols.intern("shape_ptr"));
    assert(rel_shape_ptr.addr == 8 && rel_shape_ptr.shape_ptr == s.raw8_shape);
}

static void test_unified_open_frame_shape_and_flatten() {
    RuntimeContext rt;
    ConstructingFrame* frame = rt.current_frame();

    SymbolId sym_x = rt.symbols.intern("x");
    SymbolId sym_y = rt.symbols.intern("y");
    SymbolId sym_tmp = rt.symbols.intern("tmp");
    SymbolId sym_uninit = rt.symbols.intern("uninit_slot");

    FrameSlot* slot_x = frame->allocate(rt.shapes.raw4_shape, false);
    bool ok_x = frame->bind(sym_x, slot_x->pointer());
    assert(ok_x);
    (void)ok_x;

    // Unified #field on open frame pointer (hashmap indexes all bound slots, including Uninitialized):
    // Uninitialized bound slot IS addressable via #field for deferred #write(.x, val),
    // while #deref still rejects reading it until initialized.
    PointerLayout px_uninit = rt.field(frame->frame_pointer(), sym_x);
    assert(!px_uninit.is_null() && px_uninit.addr == slot_x->data_addr());
    bool deref_uninit_threw = false;
    try { (void)rt.deref(px_uninit); } catch (...) { deref_uninit_threw = true; }
    assert(deref_uninit_threw);

    uint32_t v42 = 42;
    rt.write(px_uninit, rt.push(rt.shapes.raw4_shape, v42));
    PointerLayout px = rt.field(frame->frame_pointer(), sym_x);
    assert(!px.is_null() && rt.as<uint32_t>(rt.deref(px)) == 42);

    bool threw = false;
    try { rt.write(px, rt.push(rt.shapes.raw4_shape, v42)); } catch (...) { threw = true; }
    assert(threw);

    // Unbound anonymous slot appears in frame->live_shape.fields with sym == 0 && state == Live
    uint64_t v99 = 99;
    FrameSlot* slot_tmp = rt.allocate_val(rt.push(rt.shapes.raw8_shape, v99), false);
    const FieldEntry& last_fe = FieldMapArena::at(frame->live_shape.fields, frame->live_shape.fields.count - 1);
    assert(last_fe.sym == 0 && last_fe.slot_state() == SlotState::Live);
    assert(frame->frame_addr() + last_fe.offset() == slot_tmp->data_addr());

    bool ok_tmp = frame->bind(sym_tmp, slot_tmp->pointer());
    assert(ok_tmp);
    (void)ok_tmp;
    frame->drop_in_chain(slot_tmp->pointer());
    assert(rt.field(frame->frame_pointer(), sym_tmp).is_null());

    FrameSlot* slot_u = frame->allocate(rt.shapes.raw8_shape, false);
    bool ok_uninit = frame->bind(sym_uninit, slot_u->pointer());
    assert(ok_uninit);
    (void)ok_uninit;

    uint64_t v777 = 777;
    FrameSlot* slot_y = rt.allocate_val(rt.push(rt.shapes.raw8_shape, v777), true);
    bool ok_y = frame->bind(sym_y, slot_y->pointer());
    assert(ok_y);
    (void)ok_y;

    FrameSlot* closed_slot = frame->close_into(*frame, rt.shapes, true);
    const auto* cs = reinterpret_cast<const ShapeLayout*>(closed_slot->shape_addr);
    assert(cs->size == 16 && cs->align == 8 && cs->fields.count == 2);
    PointerLayout p_closed = closed_slot->pointer();
    PointerLayout p_x = rt.field(p_closed, sym_x);
    PointerLayout p_y = rt.field(p_closed, sym_y);
    assert(rt.as<uint32_t>(rt.deref(p_x)) == 42);
    assert(rt.as<uint64_t>(rt.deref(p_y)) == 777);

    uint64_t v888 = 888;
    rt.write(p_y, rt.push(rt.shapes.raw8_shape, v888));
    assert(rt.as<uint64_t>(rt.deref(p_y)) == 888);

    threw = false;
    try { rt.write(p_x, rt.push(rt.shapes.raw4_shape, v42)); } catch (...) { threw = true; }
    assert(threw);
}

int main() {
    test_symbol_pool();
    test_field_map_small_and_large_open_addressing();
    test_shape_bootstrap_and_interning();
    test_unified_open_frame_shape_and_flatten();
    std::cout << "All Step 1 tests passed!" << std::endl;
    return 0;
}
