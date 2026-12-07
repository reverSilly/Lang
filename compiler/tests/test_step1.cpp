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
}

static void test_field_map_small_and_large_open_addressing() {
    RuntimeContext rt;
    auto& fm = rt.shapes.field_maps;

    FieldMapInline m{};
    assert(m.is_empty());
    assert(m.count == 0);
    assert(m.get(rt.symbols.intern("x")).is_null());

    for (uint32_t i = 0; i < 20; ++i) {
        SymbolId sym = rt.symbols.intern("f_" + std::to_string(i));
        m = fm.insert(m, sym, PointerLayout{i * 8ULL, rt.shapes.raw8_shape, static_cast<uint8_t>(i % 2)});
    }
    assert(!m.is_empty());
    assert(m.count == 20);
    assert(m.buckets_ptr != 0);
    assert(m.bucket_mask == 63);

    for (uint32_t i = 0; i < 20; ++i) {
        SymbolId sym = rt.symbols.intern("f_" + std::to_string(i));
        PointerLayout p = m.get(sym);
        assert(!p.is_null() && p.addr == i * 8ULL && p.shape_ptr == rt.shapes.raw8_shape);
        FieldEntry fe = m.at(i);
        assert(fe.sym == sym && fe.slot_state() == SlotState::Live && fe.offset() == i * 8ULL);
    }
    assert(m.get(rt.symbols.intern("missing")).is_null());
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
    FrameDesc* frame = rt.active_coro->push_frame();

    SymbolId sym_x = rt.symbols.intern("x");
    SymbolId sym_y = rt.symbols.intern("y");
    SymbolId sym_tmp = rt.symbols.intern("tmp");
    SymbolId sym_uninit = rt.symbols.intern("uninit_slot");

    PointerLayout slot_x = frame->allocate(rt.shapes.raw4_shape, false);
    bool ok_x = frame->bind(sym_x, slot_x);
    assert(ok_x);
    (void)ok_x;

    // Unified #field on open frame pointer (indexes all bound slots, including Uninitialized):
    // Uninitialized bound slot IS addressable via #field for deferred #write(.x, val),
    // while #deref still rejects reading it until initialized.
    PointerLayout px_uninit = rt.field(frame->frame_pointer(rt.shapes), sym_x);
    assert(!px_uninit.is_null() && px_uninit.addr == slot_x.addr);
    bool deref_uninit_threw = false;
    try { (void)rt.deref(px_uninit); } catch (...) { deref_uninit_threw = true; }
    assert(deref_uninit_threw);

    uint32_t v42 = 42;
    rt.write(px_uninit, rt.push(rt.shapes.raw4_shape, v42));
    PointerLayout px = rt.field(frame->frame_pointer(rt.shapes), sym_x);
    assert(!px.is_null() && rt.as<uint32_t>(rt.deref(px)) == 42);

    bool threw = false;
    try { rt.write(px, rt.push(rt.shapes.raw4_shape, v42)); } catch (...) { threw = true; }
    assert(threw);

    // Unbound anonymous slot appears in interned open_shape().fields with sym == 0 && state == Live
    uint64_t v99 = 99;
    PointerLayout slot_tmp = rt.allocate_val(rt.push(rt.shapes.raw8_shape, v99), false);
    const auto* lsh = reinterpret_cast<const ShapeLayout*>(frame->open_shape());
    assert(lsh != nullptr && lsh->size > 0);
    const FieldEntry& last_fe = lsh->fields.at(lsh->fields.count - 1);
    assert(last_fe.sym == 0 && last_fe.slot_state() == SlotState::Live);
    assert(frame->frame_addr() + last_fe.offset() == slot_tmp.addr);

    bool ok_tmp = frame->bind(sym_tmp, slot_tmp);
    assert(ok_tmp);
    (void)ok_tmp;
    rt.active_coro->drop_in_chain(slot_tmp);
    assert(rt.field(frame->frame_pointer(rt.shapes), sym_tmp).is_null());

    PointerLayout slot_u = frame->allocate(rt.shapes.raw8_shape, false);
    bool ok_uninit = frame->bind(sym_uninit, slot_u);
    assert(ok_uninit);
    (void)ok_uninit;

    uint64_t v777 = 777;
    PointerLayout slot_y = rt.allocate_val(rt.push(rt.shapes.raw8_shape, v777), true);
    bool ok_y = frame->bind(sym_y, slot_y);
    assert(ok_y);
    (void)ok_y;

    PointerLayout p_closed = rt.active_coro->close_current_frame(rt.shapes, true);
    const auto* cs = reinterpret_cast<const ShapeLayout*>(p_closed.shape_ptr);
    assert(cs->size == 16 && cs->align == 8 && cs->fields.count == 2);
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

static void test_frame_stack_zst_large_frame_and_loop_reclaim() {
    RuntimeContext rt;

    // 1. Multiple ZST slots in an open frame get unique addresses, support #bind/#touch/#drop,
    //    and collapse to 0 bytes upon close_current_frame.
    {
        FrameDesc* f = rt.active_coro->push_frame();
        PointerLayout z1 = f->allocate(rt.shapes.unit_shape, false);
        PointerLayout z2 = f->allocate(rt.shapes.unit_shape, false);
        PointerLayout z3 = f->allocate_val(rt.shapes.unit_shape, {}, false);
        assert(z1.addr != 0 && z2.addr != 0 && z3.addr != 0);
        assert(z1.addr != z2.addr && z2.addr != z3.addr && z1.addr != z3.addr);

        f->touch(z1);
        assert(f->bind(rt.symbols.intern("z1"), z1));
        assert(f->bind(rt.symbols.intern("z2"), z2)); // uninitialized -> omitted on close
        assert(f->bind(rt.symbols.intern("z3"), z3));
        rt.active_coro->drop_in_chain(z2);
        assert(f->field(rt.symbols.intern("z2")).is_null());

        PointerLayout closed = rt.active_coro->close_current_frame(rt.shapes, false);
        const auto* cs = reinterpret_cast<const ShapeLayout*>(closed.shape_ptr);
        assert(cs->size == 0 && cs->fields.count == 2);
    }

    // 2. Large frame (>8 slots) interns open shape with hash buckets and supports #field + #drop + close
    {
        FrameDesc* f = rt.active_coro->push_frame();
        for (int i = 0; i < 20; ++i) {
            uint64_t v = static_cast<uint64_t>(i * 10);
            PointerLayout p = f->allocate_val(rt.shapes.raw8_shape, rt.bytes(rt.push(rt.shapes.raw8_shape, v)), false);
            assert(f->bind(rt.symbols.intern("k_" + std::to_string(i)), p));
        }
        PointerLayout fp = f->frame_pointer(rt.shapes);
        assert(fp.shape_ptr != 0 && reinterpret_cast<const ShapeLayout*>(fp.shape_ptr)->fields.buckets_ptr != 0);
        for (int i = 0; i < 20; ++i) {
            PointerLayout p = rt.field(fp, rt.symbols.intern("k_" + std::to_string(i)));
            assert(!p.is_null() && rt.as<uint64_t>(rt.deref(p)) == static_cast<uint64_t>(i * 10));
        }
        rt.active_coro->drop_in_chain(f->field(rt.symbols.intern("k_7")));
        assert(rt.field(f->frame_pointer(rt.shapes), rt.symbols.intern("k_7")).is_null());
        PointerLayout closed = rt.active_coro->close_current_frame(rt.shapes, false);
        const auto* cs = reinterpret_cast<const ShapeLayout*>(closed.shape_ptr);
        assert(cs->fields.count == 19 && cs->size == 19 * 8);
        rt.scratch().clear();
    }

    // 3. Repeated #block push/pop loop keeps frame_stack.used() strictly constant
    {
        const size_t before = rt.active_coro->frame_stack.used();
        for (int iter = 0; iter < 1000; ++iter) {
            FrameDesc* f = rt.active_coro->push_frame();
            uint64_t v = static_cast<uint64_t>(iter);
            PointerLayout p = f->allocate_val(rt.shapes.raw8_shape, rt.bytes(rt.push(rt.shapes.raw8_shape, v)), false);
            (void)f->bind(rt.symbols.intern("tmp"), p);
            rt.active_coro->pop_frame();
            rt.scratch().clear();
        }
        assert(rt.active_coro->frame_stack.used() == before);
    }
}


static void test_o1_drop_backward_shift_parent_drop_and_alloc_order_close() {
    RuntimeContext rt;

    // 1. Large frame (>8 slots): repeated named #drop + rebind exercises backward-shift deletion & swap-with-last.
    {
        FrameDesc* f = rt.active_coro->push_frame();
        constexpr int kCount = 40;
        for (int i = 0; i < kCount; ++i) {
            uint64_t v = static_cast<uint64_t>(i + 1);
            PointerLayout p = f->allocate_val(rt.shapes.raw8_shape, rt.bytes(rt.push(rt.shapes.raw8_shape, v)), false);
            assert(f->bind(rt.symbols.intern("f_" + std::to_string(i)), p));
        }
        // Drop even indices in forward order, verifying all remaining odd indices stay reachable.
        for (int i = 0; i < kCount; i += 2) {
            SymbolId s = rt.symbols.intern("f_" + std::to_string(i));
            PointerLayout p = f->field(s);
            assert(!p.is_null());
            rt.active_coro->drop_in_chain(p);
            assert(f->field(s).is_null());
        }
        for (int i = 1; i < kCount; i += 2) {
            SymbolId s = rt.symbols.intern("f_" + std::to_string(i));
            PointerLayout p = f->field(s);
            assert(!p.is_null() && rt.as<uint64_t>(rt.deref(p)) == static_cast<uint64_t>(i + 1));
        }
        // Rebind dropped names with new values and verify close preserves all 40 live fields.
        for (int i = 0; i < kCount; i += 2) {
            uint64_t v = static_cast<uint64_t>(1000 + i);
            PointerLayout p = f->allocate_val(rt.shapes.raw8_shape, rt.bytes(rt.push(rt.shapes.raw8_shape, v)), false);
            assert(f->bind(rt.symbols.intern("f_" + std::to_string(i)), p));
        }
        PointerLayout closed = rt.active_coro->close_current_frame(rt.shapes, false);
        const auto* cs = reinterpret_cast<const ShapeLayout*>(closed.shape_ptr);
        assert(cs->fields.count == kCount && cs->size == kCount * 8);
        for (int i = 0; i < kCount; ++i) {
            SymbolId s = rt.symbols.intern("f_" + std::to_string(i));
            uint64_t expected = (i % 2 == 0) ? static_cast<uint64_t>(1000 + i) : static_cast<uint64_t>(i + 1);
            assert(rt.as<uint64_t>(rt.deref(rt.field(closed, s))) == expected);
        }
        rt.scratch().clear();
    }

    // 2. Dropping a parent slot while a child frame is active preserves active_child at parent.entries.back(),
    //    and #drop(#this) inside the child is rejected.
    {
        FrameDesc* parent = rt.active_coro->push_frame();
        uint64_t v1 = 11, v2 = 22;
        PointerLayout p1 = parent->allocate_val(rt.shapes.raw8_shape, rt.bytes(rt.push(rt.shapes.raw8_shape, v1)), false);
        PointerLayout p2 = parent->allocate_val(rt.shapes.raw8_shape, rt.bytes(rt.push(rt.shapes.raw8_shape, v2)), false);
        assert(parent->bind(rt.symbols.intern("p1"), p1));
        assert(parent->bind(rt.symbols.intern("p2"), p2));

        FrameDesc* child = rt.active_coro->push_frame();
        uint64_t vc = 33;
        PointerLayout pc = child->allocate_val(rt.shapes.raw8_shape, rt.bytes(rt.push(rt.shapes.raw8_shape, vc)), false);
        assert(child->bind(rt.symbols.intern("c"), pc));

        // #drop(#this) must fail (active_child is not in parent's addr_to_idx).
        bool threw = false;
        try {
            rt.active_coro->drop_in_chain(child->frame_pointer(rt.shapes));
        } catch (...) {
            threw = true;
        }
        assert(threw);

        // Drop parent's p1 while child is active; parent must still expose p2 and active child.
        rt.active_coro->drop_in_chain(p1);
        assert(rt.active_coro->frames[rt.active_coro->frames.size() - 2].field(rt.symbols.intern("p1")).is_null());
        assert(rt.as<uint64_t>(rt.deref(
            rt.active_coro->frames[rt.active_coro->frames.size() - 2].field(rt.symbols.intern("p2")))) == 22);

        // Pop child and close parent -> only p2 survives.
        rt.active_coro->pop_frame();
        PointerLayout closed_parent = rt.active_coro->close_current_frame(rt.shapes, false);
        const auto* cs = reinterpret_cast<const ShapeLayout*>(closed_parent.shape_ptr);
        assert(cs->fields.count == 1 && cs->size == 8);
        assert(rt.as<uint64_t>(rt.deref(rt.field(closed_parent, rt.symbols.intern("p2")))) == 22);
        rt.scratch().clear();
    }

    // 3. Allocation-order closing: allocate p_first then p_second, bind in reverse order (second then first),
    //    closed struct fields follow allocation order (first @0, second @8).
    {
        FrameDesc* f = rt.active_coro->push_frame();
        uint64_t v_first = 101, v_second = 202;
        PointerLayout p_first = f->allocate_val(rt.shapes.raw8_shape, rt.bytes(rt.push(rt.shapes.raw8_shape, v_first)), false);
        PointerLayout p_second = f->allocate_val(rt.shapes.raw8_shape, rt.bytes(rt.push(rt.shapes.raw8_shape, v_second)), false);
        SymbolId sym_first = rt.symbols.intern("first");
        SymbolId sym_second = rt.symbols.intern("second");
        assert(f->bind(sym_second, p_second));
        assert(f->bind(sym_first, p_first));

        PointerLayout closed = rt.active_coro->close_current_frame(rt.shapes, false);
        const auto* cs = reinterpret_cast<const ShapeLayout*>(closed.shape_ptr);
        assert(cs->fields.count == 2 && cs->size == 16);
        assert(cs->fields.at(0).sym == sym_first && cs->fields.at(0).offset() == 0);
        assert(cs->fields.at(1).sym == sym_second && cs->fields.at(1).offset() == 8);
        assert(rt.as<uint64_t>(rt.deref(rt.field(closed, sym_first))) == 101);
        assert(rt.as<uint64_t>(rt.deref(rt.field(closed, sym_second))) == 202);
        rt.scratch().clear();
    }
}


static void test_phase0_intern_shape_dynamic_frame_and_this_snapshot() {
    RuntimeContext rt;
    SymbolId sa = rt.symbols.intern("a");
    SymbolId sb = rt.symbols.intern("b");

    // 1. ShapeArena::intern_shape: zero-copy holed offsets + order-independent deduplication + state/mut sensitivity.
    {
        FieldEntry e1{sa, static_cast<uint8_t>(SlotState::Live), {}, PointerLayout{0, rt.shapes.raw1_shape, 0}};
        FieldEntry e2{sb, static_cast<uint8_t>(SlotState::Live), {}, PointerLayout{16, rt.shapes.raw8_shape, 1}};
        FieldEntry arr1[2] = {e1, e2};
        FieldEntry arr2[2] = {e2, e1};
        ShapeLayout sl1{24, 8, FieldMapInline{reinterpret_cast<uint64_t>(arr1), 2, 0, 0}};
        ShapeLayout sl2{24, 8, FieldMapInline{reinterpret_cast<uint64_t>(arr2), 2, 0, 0}};

        uint64_t sh1 = rt.shapes.intern_shape(sl1);
        uint64_t sh2 = rt.shapes.intern_shape(sl2);
        assert(sh1 == sh2); // Order-independent deduplication
        const auto* cs = reinterpret_cast<const ShapeLayout*>(sh1);
        assert(cs->size == 24 && cs->align == 8 && cs->fields.count == 2);
        // Miss preserves first-seen order and exact holed offsets
        assert(cs->fields.at(0).sym == sa && cs->fields.at(0).offset() == 0);
        assert(cs->fields.at(1).sym == sb && cs->fields.at(1).offset() == 16);

        // Uninitialized vs Live must NOT collide
        FieldEntry e2_uninit{sb, static_cast<uint8_t>(SlotState::Uninitialized), {}, PointerLayout{16, rt.shapes.raw8_shape, 1}};
        FieldEntry arr3[2] = {e1, e2_uninit};
        ShapeLayout sl3{24, 8, FieldMapInline{reinterpret_cast<uint64_t>(arr3), 2, 0, 0}};
        assert(rt.shapes.intern_shape(sl3) != sh1);
    }

    // 2. DynamicFrame: Rule-of-5 copy/move (with hash buckets > 8), stackless allocate_virtual, and Tail-Reclaim.
    {
        DynamicFrame df;
        uint64_t off0 = df.allocate_virtual(rt.shapes.raw8_shape, SlotState::Live, false);
        uint64_t off1 = df.allocate_virtual(rt.shapes.raw8_shape, SlotState::Live, true);
        assert(off0 == 0 && off1 == 8 && df.open_shape.size == 16 && df.peak_size == 16);
        assert(df.bind(sa, off0, rt.shapes.raw8_shape));
        assert(df.bind(sb, off1, rt.shapes.raw8_shape));

        // Middle-drop keeps open_shape.size at 16; subsequent tail-drop rolls all the way back to 0!
        assert(df.drop_direct(off0, rt.shapes.raw8_shape));
        assert(df.open_shape.size == 16 && df.peak_size == 16);
        assert(df.drop_direct(off1, rt.shapes.raw8_shape));
        assert(df.open_shape.size == 0 && df.peak_size == 16);
        off0 = df.allocate_virtual(rt.shapes.raw8_shape, SlotState::Live, false);
        assert(off0 == 0 && df.open_shape.size == 8);
        assert(df.bind(sa, off0, rt.shapes.raw8_shape));
        uint64_t off1_reused = df.allocate_virtual(rt.shapes.raw8_shape, SlotState::Live, true);
        assert(off1_reused == 8 && df.open_shape.size == 16);
        assert(df.bind(sb, off1_reused, rt.shapes.raw8_shape));

        // Add > 8 slots to exercise buckets_ptr rebinding on copy & move.
        for (int i = 0; i < 10; ++i) {
            uint64_t o = df.allocate_virtual(rt.shapes.raw8_shape, SlotState::Live, false);
            assert(df.bind(rt.symbols.intern("f_" + std::to_string(i)), o, rt.shapes.raw8_shape));
        }
        assert(df.open_shape.fields.buckets_ptr != 0);

        DynamicFrame df_copy(df);
        assert(df_copy.open_shape.fields.entries_ptr == reinterpret_cast<uint64_t>(df_copy.entries.data()));
        assert(df_copy.open_shape.fields.buckets_ptr == reinterpret_cast<uint64_t>(df_copy.buckets.data()));
        assert(df_copy.open_shape.fields.entries_ptr != df.open_shape.fields.entries_ptr);
        assert(df_copy.field(rt.symbols.intern("f_9")) != nullptr);
        assert(df_copy.intern_open_shape(rt.shapes) == df.intern_open_shape(rt.shapes));

        DynamicFrame df_moved(std::move(df_copy));
        assert(df_copy.open_shape.fields.entries_ptr == 0 && df_copy.open_shape.fields.count == 0);
        assert(df_moved.open_shape.fields.entries_ptr == reinterpret_cast<uint64_t>(df_moved.entries.data()));
        assert(df_moved.field(rt.symbols.intern("f_9")) != nullptr);
    }

    // 3. Dynamic #this read-only snapshot immutability: mutations after capturing #this must not mutate p_snap.
    {
        FrameDesc* f = rt.active_coro->push_frame();
        uint64_t va = 111, vb = 222;
        PointerLayout pa = f->allocate_val(rt.shapes.raw8_shape, rt.bytes(rt.push(rt.shapes.raw8_shape, va)), false);
        assert(f->bind(sa, pa));

        PointerLayout snap1 = f->frame_pointer(rt.shapes);
        assert(rt.shapes.owns(snap1.shape_ptr));
        assert(!rt.field(snap1, sa).is_null());
        assert(rt.field(snap1, sb).is_null());

        PointerLayout pb = f->allocate_val(rt.shapes.raw8_shape, rt.bytes(rt.push(rt.shapes.raw8_shape, vb)), false);
        assert(f->bind(sb, pb));
        assert(f->drop_direct(pa));

        // snap1 remains frozen at {a}; fresh snap2 reflects {b}.
        assert(!rt.field(snap1, sa).is_null());
        assert(rt.field(snap1, sb).is_null());
        PointerLayout snap2 = f->frame_pointer(rt.shapes);
        assert(snap2.shape_ptr != snap1.shape_ptr);
        assert(rt.field(snap2, sa).is_null());
        assert(!rt.field(snap2, sb).is_null());

        rt.active_coro->pop_frame();
        rt.scratch().clear();
    }
}

int main() {
    test_symbol_pool();
    test_field_map_small_and_large_open_addressing();
    test_shape_bootstrap_and_interning();
    test_unified_open_frame_shape_and_flatten();
    test_frame_stack_zst_large_frame_and_loop_reclaim();
    test_o1_drop_backward_shift_parent_drop_and_alloc_order_close();
    test_phase0_intern_shape_dynamic_frame_and_this_snapshot();
    std::cout << "All Step 1 tests passed!" << std::endl;
    return 0;
}
