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

    // 1. Register AOT ProtoDesc and instantiate via #proto (idempotent caching) -> exit code 42
    uint64_t d_struct_addr = lang_rt_register_aot_proto_desc(ctx, "make_i64_42", &sample_struct_block_proto);
    uint8_t* d_ps = lang_rt_scratch_push(ctx, &d_struct_addr, 8, 8);
    Value d_struct{reinterpret_cast<uint64_t>(&lang_builtin_shape_proto_desc), d_ps};
    Value p_struct = lang_rt_make_proto(ctx, d_struct);
    assert(p_struct.shape_addr == reinterpret_cast<uint64_t>(&lang_builtin_shape_prototype));
    assert(read_u64(ctx, p_struct) == lang_rt_proto_from_desc_addr(ctx, d_struct_addr));

    uint8_t* dst1 = lang_rt_frame_stack_mark(ctx);
    auto p_struct_fn = reinterpret_cast<LangAotProtoFn>(read_u64(ctx, p_struct));
    Value blk_placed = lang_rt_block_fn(ctx, p_struct_fn, 0, nullptr, nullptr, nullptr, dst1);
    Value blk_ptr = lang_rt_register_live_slot(ctx, blk_placed, 0);
    Value closed_val = lang_rt_deref(ctx, blk_ptr);
    assert(lang_rt_extract_exit_code(ctx, closed_val) == 42);

    // 2. Register AOT ProtoDesc that reads parent frame slot and returns is_break = 1
    Value p77 = lang_rt_alloc_val(ctx, push_raw8(ctx, 77), 0);
    Value ok = lang_rt_bind(ctx, push_sym(ctx, "outer_v", 7), p77);
    assert(read_u8(ctx, ok) == 1);

    uint64_t d_brk_addr = lang_rt_register_aot_proto_desc(ctx, "break_parent_val", &sample_break_proto);
    auto p_brk_fn = reinterpret_cast<LangAotProtoFn>(lang_rt_proto_from_desc_addr(ctx, d_brk_addr));

    uint64_t par_sym = lang_rt_intern_sym(ctx, "__parent", 8);
    Value par_val = lang_rt_this(ctx);
    uint8_t par_mut = 0;
    uint8_t* dst2 = lang_rt_frame_stack_mark(ctx);
    Value brk_placed = lang_rt_block_fn(ctx, p_brk_fn, 1, &par_sym, &par_val, &par_mut, dst2);
    Value brk_ptr = lang_rt_register_live_slot(ctx, brk_placed, 0);
    Value brk_val = lang_rt_deref(ctx, brk_ptr);
    assert(read_u64(ctx, brk_val) == 77);

    // 3. Direct LangAotProtoFn invocation (matches LLVM #evaluate lowering)
    uint8_t is_brk = 0;
    Value eval_res = p_struct_fn(ctx, &is_brk);
    assert(is_brk == 0);
    assert(lang_rt_extract_exit_code(ctx, eval_res) == 0); // unit -> 0

    // 4. C ABI smoke check for lang_rt_scratch_commit (full compaction math covered in test_virtual_stack)
    uint8_t* m = lang_rt_scratch_mark(ctx);
    (void)push_raw8(ctx, 111);
    Value compacted = lang_rt_scratch_commit(ctx, m, push_raw8(ctx, 333));
    assert(read_u64(ctx, compacted) == 333 && lang_rt_scratch_mark(ctx) == compacted.ptr + 8);

    lang_rt_ctx_destroy(ctx);
}

static void test_aot_ffi_extern_load_time_materialization() {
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
    const uint64_t desc_sh_addr = reinterpret_cast<uint64_t>(&lang_builtin_shape_proto_desc);

    uint64_t desc_addr = lang_rt_make_ffi_extern_desc(ctx, "", 0, "abs", 3, abs_args_addr, raw4_addr, "c", 1);
    int32_t neg42 = -42;
    uint8_t* neg42_p = lang_rt_scratch_push(ctx, &neg42, 4, 4);
    Value slot_0 = lang_rt_alloc_val(ctx, Value{raw4_addr, neg42_p}, 0);
    Value ok_bind = lang_rt_bind(ctx, push_sym(ctx, "0", 1), slot_0);
    assert(read_u8(ctx, ok_bind) == 1);

    uint8_t* desc_p = lang_rt_scratch_push(ctx, &desc_addr, 8, 8);
    Value proto_v = lang_rt_make_proto(ctx, Value{desc_sh_addr, desc_p});
    auto proto_fn = reinterpret_cast<LangAotProtoFn>(read_u64(ctx, proto_v));
    uint8_t is_break = 1;
    Value out = proto_fn(ctx, &is_break);
    assert(is_break == 0);
    assert(out.shape_addr == raw4_addr);
    int32_t got = 0;
    std::memcpy(&got, out.ptr, 4);
    assert(got == 42);
    lang_rt_ctx_destroy(ctx);
}

static int32_t sample_c_add_ten(int32_t x) { return x + 10; }

static void test_aot_ffi_bind_ptr_two_stage() {
    using namespace reverSilly::Lang::Runtime;
    using reverSilly::Lang::Utility::hash_symbol;
    static const FieldEntry kArgEntries[1] = {
        FieldEntry{hash_symbol("0"), 1, {}, PointerLayout{0, reinterpret_cast<uint64_t>(&lang_builtin_shape_raw4), 0}},
    };
    static const ShapeLayout kArgs{
        4, 4, FieldMapInline{reinterpret_cast<uint64_t>(kArgEntries), 1, 0, 0},
    };
    LangRtCtx* ctx = lang_rt_ctx_create_with_stacks(0, nullptr, 0, 0);
    lang_rt_register_static_shape(ctx, &kArgs);
    const uint64_t args_addr = reinterpret_cast<uint64_t>(&kArgs);
    const uint64_t raw4_addr = reinterpret_cast<uint64_t>(&lang_builtin_shape_raw4);
    const uint64_t desc_sh_addr = reinterpret_cast<uint64_t>(&lang_builtin_shape_proto_desc);

    // Stage 1: build FfiBindPtrDesc targeting slot "fn".
    uint64_t desc_addr = lang_rt_make_ffi_bind_ptr_desc(ctx, "fn", 2, args_addr, raw4_addr, "c", 1);
    uint64_t c_fn_addr = reinterpret_cast<uint64_t>(&sample_c_add_ten);
    Value fn_slot = lang_rt_alloc_val(ctx, push_raw8(ctx, c_fn_addr), 0);
    assert(read_u8(ctx, lang_rt_bind(ctx, push_sym(ctx, "fn", 2), fn_slot)) == 1);

    // Stage 2: #proto(desc) -> binder Prototype; invoke binder to get bound LangAotProtoFn Prototype.
    uint8_t* desc_p = lang_rt_scratch_push(ctx, &desc_addr, 8, 8);
    Value binder_v = lang_rt_make_proto(ctx, Value{desc_sh_addr, desc_p});
    auto binder_fn = reinterpret_cast<LangAotProtoFn>(read_u64(ctx, binder_v));
    uint8_t is_break = 1;
    Value bound_v = binder_fn(ctx, &is_break);
    assert(is_break == 0);
    assert(bound_v.shape_addr == reinterpret_cast<uint64_t>(&lang_builtin_shape_prototype));

    // Stage 3: invoke bound LangAotProtoFn with slot "0" = 32 -> expect 42.
    int32_t v32 = 32;
    uint8_t* v32_p = lang_rt_scratch_push(ctx, &v32, 4, 4);
    Value slot_0 = lang_rt_alloc_val(ctx, Value{raw4_addr, v32_p}, 0);
    assert(read_u8(ctx, lang_rt_bind(ctx, push_sym(ctx, "0", 1), slot_0)) == 1);
    auto bound_fn = reinterpret_cast<LangAotProtoFn>(read_u64(ctx, bound_v));
    is_break = 1;
    Value out = bound_fn(ctx, &is_break);
    assert(is_break == 0);
    assert(out.shape_addr == raw4_addr);
    int32_t got = 0;
    std::memcpy(&got, out.ptr, 4);
    assert(got == 42);
    lang_rt_ctx_destroy(ctx);
}

static void test_static_rodata_shapes() {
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

int main() {
    test_cli_args_and_slots();
    test_aot_proto_block_break_and_exit_code();
    test_aot_ffi_extern_load_time_materialization();
    test_aot_ffi_bind_ptr_two_stage();
    test_static_rodata_shapes();
    std::cout << "All AOT Bridge C++ tests passed!" << std::endl;
    return 0;
}
