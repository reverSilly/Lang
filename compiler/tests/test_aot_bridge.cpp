#include "../runtime/AotBridge.h"
#include "../utility/SymbolHash.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>

using reverSilly::Lang::Runtime::Value;

static Value push_raw8(LangRtCtx* ctx, uint64_t v) {
    uint8_t* p = lang_rt_scratch_push(ctx, &v, 8, 8);
    return Value{reinterpret_cast<uint64_t>(&lang_builtin_shape_raw8), p};
}

static Value push_sym(LangRtCtx* ctx, const char* s, uint64_t len) {
    uint64_t id = lang_rt_intern_sym(ctx, s, len);
    uint8_t* p = lang_rt_scratch_push(ctx, &id, 8, 8);
    return Value{reinterpret_cast<uint64_t>(&lang_builtin_shape_symbol), p};
}

static Value push_unit() {
    return Value{reinterpret_cast<uint64_t>(&lang_builtin_shape_unit), nullptr};
}

static uint64_t read_u64(LangRtCtx*, Value v) {
    uint64_t out = 0;
    std::memcpy(&out, v.ptr, 8);
    return out;
}

static uint8_t read_u8(LangRtCtx*, Value v) {
    return *v.ptr;
}

static Value sample_struct_block_proto(LangRtCtx* ctx, uint8_t* out_is_break) {
    *out_is_break = 0;
    uint8_t* m = lang_rt_scratch_mark(ctx);

    Value s_raw = push_sym(ctx, "__raw", 5);
    Value v42 = push_raw8(ctx, 42);
    Value p42 = lang_rt_alloc_val(ctx, v42, 0);
    Value ok1 = lang_rt_bind(ctx, s_raw, p42);
    assert(read_u8(ctx, ok1) == 1);

    Value s_tag = push_sym(ctx, "__i64_tag", 9);
    Value pu = lang_rt_alloc_val(ctx, push_unit(), 0);
    Value ok2 = lang_rt_bind(ctx, s_tag, pu);
    assert(read_u8(ctx, ok2) == 1);

    return lang_rt_scratch_commit(ctx, m, push_unit());
}

static Value sample_break_proto(LangRtCtx* ctx, uint8_t* out_is_break) {
    Value self = lang_rt_this(ctx);
    Value par_slot = lang_rt_field(ctx, self, push_sym(ctx, "__parent", 8));
    Value par = lang_rt_deref(ctx, par_slot);
    Value sym = push_sym(ctx, "outer_v", 7);
    Value pf = lang_rt_field(ctx, par, sym);
    Value val = lang_rt_deref(ctx, pf);
    *out_is_break = 1;
    return val;
}

static void test_cli_args_and_slots() {
    const char* argv[] = {"prog", "hello"};
    LangRtCtx* ctx = lang_rt_ctx_create_with_stacks(2, argv, 0, 0);

    uint8_t* m0 = lang_rt_scratch_mark(ctx);
    Value self = lang_rt_this(ctx);
    Value p_args = lang_rt_field(ctx, self, push_sym(ctx, "args", 4));
    Value p_cnt = lang_rt_field(ctx, p_args, push_sym(ctx, "count", 5));
    Value v_cnt = lang_rt_deref(ctx, p_cnt);
    assert(read_u64(ctx, v_cnt) == 2);
    lang_rt_scratch_reset(ctx, m0);

    // Mutable slot write + deref + drop
    Value p_mut = lang_rt_alloc_val(ctx, push_raw8(ctx, 10), 1);
    Value bound = lang_rt_bind(ctx, push_sym(ctx, "x", 1), p_mut);
    assert(read_u8(ctx, bound) == 1);

    lang_rt_write(ctx, p_mut, push_raw8(ctx, 99));
    Value got = lang_rt_deref(ctx, p_mut);
    assert(read_u64(ctx, got) == 99);
    assert(lang_rt_extract_exit_code(ctx, got) == 99);

    lang_rt_drop(ctx, p_mut);
    lang_rt_scratch_reset(ctx, m0);
    lang_rt_ctx_destroy(ctx);
}

static void test_aot_proto_block_break_and_exit_code() {
    LangRtCtx* ctx = lang_rt_ctx_create_with_stacks(0, nullptr, 0, 0);

    // 1. Register AOT proto that closes a struct `{ __raw: 42, __i64_tag: {} }` -> exit code 42
    uint64_t p_struct_addr = lang_rt_register_aot_proto(ctx, "make_i64_42", &sample_struct_block_proto);
    uint8_t* p_ps = lang_rt_scratch_push(ctx, &p_struct_addr, 8, 8);
    Value p_struct{reinterpret_cast<uint64_t>(&lang_builtin_shape_prototype), p_ps};

    uint8_t* dst1 = lang_rt_frame_stack_mark(ctx);
    Value blk_placed = lang_rt_block(ctx, p_struct, 0, nullptr, nullptr, nullptr, dst1);
    Value blk_ptr = lang_rt_register_live_slot(ctx, blk_placed, 0);
    Value closed_val = lang_rt_deref(ctx, blk_ptr);
    assert(lang_rt_extract_exit_code(ctx, closed_val) == 42);

    // 2. Register AOT proto that reads parent frame slot and returns is_break = 1
    Value p77 = lang_rt_alloc_val(ctx, push_raw8(ctx, 77), 0);
    Value ok = lang_rt_bind(ctx, push_sym(ctx, "outer_v", 7), p77);
    assert(read_u8(ctx, ok) == 1);

    uint64_t p_brk_addr = lang_rt_register_aot_proto(ctx, "break_parent_val", &sample_break_proto);
    uint8_t* p_pb = lang_rt_scratch_push(ctx, &p_brk_addr, 8, 8);
    Value p_brk{reinterpret_cast<uint64_t>(&lang_builtin_shape_prototype), p_pb};

    uint64_t par_sym = lang_rt_intern_sym(ctx, "__parent", 8);
    Value par_val = lang_rt_this(ctx);
    uint8_t par_mut = 0;
    uint8_t* dst2 = lang_rt_frame_stack_mark(ctx);
    Value brk_placed = lang_rt_block(ctx, p_brk, 1, &par_sym, &par_val, &par_mut, dst2);
    Value brk_ptr = lang_rt_register_live_slot(ctx, brk_placed, 0);
    Value brk_val = lang_rt_deref(ctx, brk_ptr);
    assert(read_u64(ctx, brk_val) == 77);

    // 3. Direct lang_rt_eval_proto
    uint8_t is_brk = 0;
    Value eval_res = lang_rt_eval_proto(ctx, p_struct, &is_brk);
    assert(is_brk == 0);
    assert(lang_rt_extract_exit_code(ctx, eval_res) == 0); // unit -> 0

    // 4. ScratchStack commit compacts return value and reclaims garbage
    uint8_t* m = lang_rt_scratch_mark(ctx);
    (void)push_raw8(ctx, 111);
    (void)push_raw8(ctx, 222);
    Value keep = push_raw8(ctx, 333);
    Value compacted = lang_rt_scratch_commit(ctx, m, keep);
    uint8_t* expected_ptr = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(m) + 7ULL) & ~7ULL);
    assert(compacted.ptr == expected_ptr);
    assert(read_u64(ctx, compacted) == 333);
    assert(lang_rt_scratch_mark(ctx) == expected_ptr + 8);

    // 5. Commit with external (.rodata) pointer resets mark and returns pointer unchanged
    static const uint64_t kStatic42 = 42;
    uint8_t* m_ext = lang_rt_scratch_mark(ctx);
    (void)push_raw8(ctx, 999);
    Value ext_val{
        reinterpret_cast<uint64_t>(&lang_builtin_shape_raw8),
        const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(&kStatic42))};
    Value committed_ext = lang_rt_scratch_commit(ctx, m_ext, ext_val);
    assert(committed_ext.ptr == ext_val.ptr);
    assert(read_u64(ctx, committed_ext) == 42);
    assert(lang_rt_scratch_mark(ctx) == m_ext);

    lang_rt_ctx_destroy(ctx);
}

int main() {
    test_cli_args_and_slots();
    test_aot_proto_block_break_and_exit_code();
    std::cout << "All AOT Bridge C++ tests passed!" << std::endl;
    // Verify static .rodata ShapeLayout registration & identity with runtime ShapeArena
    {
        using namespace reverSilly::Lang::Runtime;
        using reverSilly::Lang::Utility::hash_symbol;
        static const FieldEntry kStaticEntries[2] = {
            FieldEntry{hash_symbol("x"), 1, {}, PointerLayout{0, reinterpret_cast<uint64_t>(&lang_builtin_shape_raw8), 0}},
            FieldEntry{hash_symbol("y"), 1, {}, PointerLayout{8, reinterpret_cast<uint64_t>(&lang_builtin_shape_raw8), 0}},
        };
        static const ShapeLayout kStaticVec2{
            16, 8, FieldMapInline{reinterpret_cast<uint64_t>(kStaticEntries), 2, 0, 0},
        };
        LangRtCtx* ctx = lang_rt_ctx_create_with_stacks(0, nullptr, 0, 0);
        lang_rt_register_static_shape(ctx, &kStaticVec2);
        assert(lang_builtin_shape_raw8.size == 8 && lang_builtin_shape_raw8.align == 8);
        assert(lang_builtin_shape_pointer.size == 24 && lang_builtin_shape_pointer.fields.count == 4);
        assert(lang_builtin_shape_meta.size == 40 && lang_builtin_shape_meta.fields.count == 4);
        lang_rt_ctx_destroy(ctx);
    }
    return 0;
}
