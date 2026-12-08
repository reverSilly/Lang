#include "../aot/AotBridge.h"
#include "../runtime/PureOps.h"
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

static Value aot_field(LangRtCtx* ctx, Value ptr_val, const char* name) {
    reverSilly::Lang::Runtime::PointerLayout out{};
    lang_bc_field(ptr_val.ptr, reverSilly::Lang::Utility::hash_symbol(name), &out);
    uint8_t* p = lang_rt_scratch_push(ctx, &out, sizeof(out), alignof(decltype(out)));
    return Value{reinterpret_cast<uint64_t>(&lang_builtin_shape_pointer), p};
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
    Value par_slot = aot_field(ctx, self, "__parent");
    Value par = lang_rt_deref(ctx, par_slot);
    Value pf = aot_field(ctx, par, "outer_v");
    Value val = lang_rt_deref(ctx, pf);
    *out_is_break = 1;
    return val;
}

static void test_cli_args_and_slots() {
    const char* argv[] = {"prog", "hello"};
    LangRtCtx* ctx = lang_rt_ctx_create_with_stacks(2, argv, 0, 0);

    uint8_t* m0 = lang_rt_scratch_mark(ctx);
    assert(lang_rt_cli_arg_count(ctx) == 2);
    Value arg1 = lang_rt_cli_arg_at(ctx, 1);
    assert(arg1.shape()->size == 5 && std::memcmp(arg1.ptr, "hello", 5) == 0);
    Value self = lang_rt_this(ctx);
    Value p_args = aot_field(ctx, self, "args");
    reverSilly::Lang::Runtime::PointerLayout pl{};
    std::memcpy(&pl, p_args.ptr, sizeof(pl));
    assert(pl.is_null());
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

    // 4. C ABI smoke check for lang_rt_scratch_commit (full compaction math covered in test_virtual_stack)
    uint8_t* m = lang_rt_scratch_mark(ctx);
    (void)push_raw8(ctx, 111);
    Value compacted = lang_rt_scratch_commit(ctx, m, push_raw8(ctx, 333));
    assert(read_u64(ctx, compacted) == 333 && lang_rt_scratch_mark(ctx) == compacted.ptr + 8);

    lang_rt_ctx_destroy(ctx);
}

int main() {
    test_cli_args_and_slots();
    test_aot_proto_block_break_and_exit_code();

    // Verify lang_rt_make_ffi_extern materializes eagerly at module init time and executes cleanly.
    {
        using namespace reverSilly::Lang::Runtime;
        using reverSilly::Lang::Utility::hash_symbol;
        static const FieldEntry kAbsArgEntries[1] = {
            FieldEntry{hash_symbol("0"), 1, {}, PointerLayout{0, reinterpret_cast<uint64_t>(&lang_builtin_shape_raw4), 0}},
        };
        static const ShapeLayout kAbsArgs{
            4, 4, FieldMapInline{reinterpret_cast<uint64_t>(kAbsArgEntries), 1, 0, 0},
        };
        LangRtCtx* ctx = lang_rt_ctx_create_with_stacks(0, nullptr, 0, 0);
        lang_rt_register_static_shape(ctx, &kAbsArgs);
        const uint64_t abs_args_addr = reinterpret_cast<uint64_t>(&kAbsArgs);
        const uint64_t raw4_addr = reinterpret_cast<uint64_t>(&lang_builtin_shape_raw4);
        const uint64_t proto_sh_addr = reinterpret_cast<uint64_t>(&lang_builtin_shape_prototype);

        uint64_t proto_addr = lang_rt_make_ffi_extern(ctx, "", 0, "abs", 3, abs_args_addr, raw4_addr, "c", 1);
        int32_t neg42 = -42;
        uint8_t* neg42_p = lang_rt_scratch_push(ctx, &neg42, 4, 4);
        Value slot_0 = lang_rt_alloc_val(ctx, Value{raw4_addr, neg42_p}, 0);
        Value ok_bind = lang_rt_bind(ctx, push_sym(ctx, "0", 1), slot_0);
        assert(read_u8(ctx, ok_bind) == 1);

        uint8_t* proto_p = lang_rt_scratch_push(ctx, &proto_addr, 8, 8);
        uint8_t is_break = 1;
        Value out = lang_rt_eval_proto(ctx, Value{proto_sh_addr, proto_p}, &is_break);
        assert(is_break == 0);
        assert(out.shape_addr == raw4_addr);
        int32_t got = 0;
        std::memcpy(&got, out.ptr, 4);
        assert(got == 42);

        bool missing_threw = false;
        try {
            (void)lang_rt_make_ffi_extern(
                ctx, "", 0, "__lang_nonexistent_aot_sym_999", 30, abs_args_addr, raw4_addr, "c", 1);
        } catch (const std::exception&) {
            missing_threw = true;
        }
        assert(missing_threw);
        lang_rt_ctx_destroy(ctx);
    }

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
