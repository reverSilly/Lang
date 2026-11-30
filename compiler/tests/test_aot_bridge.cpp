#include "../runtime/AotBridge.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>

static LangVal push_raw8(LangRtCtx* ctx, uint64_t v) {
    uint64_t off = lang_rt_scratch_push(ctx, &v, 8, 8);
    return LangVal{lang_rt_shape_raw8(ctx), off};
}

static LangVal push_sym(LangRtCtx* ctx, const char* s, uint64_t len) {
    uint32_t id = lang_rt_intern_sym(ctx, s, len);
    uint64_t off = lang_rt_scratch_push(ctx, &id, 4, 4);
    return LangVal{lang_rt_shape_symbol(ctx), off};
}

static LangVal push_unit(LangRtCtx* ctx) {
    return LangVal{lang_rt_shape_unit(ctx), 0};
}

static uint64_t read_u64(LangRtCtx* ctx, LangVal v) {
    uint64_t out = 0;
    std::memcpy(&out, lang_rt_scratch_base(ctx) + v.offset, 8);
    return out;
}

static uint8_t read_u8(LangRtCtx* ctx, LangVal v) {
    return *(lang_rt_scratch_base(ctx) + v.offset);
}

static LangVal sample_struct_block_proto(LangRtCtx* ctx, uint8_t* out_is_break) {
    *out_is_break = 0;
    uint64_t m = lang_rt_scratch_mark(ctx);

    LangVal s_raw = push_sym(ctx, "__raw", 5);
    LangVal v42 = push_raw8(ctx, 42);
    LangVal p42 = lang_rt_alloc_val(ctx, v42, 0);
    LangVal ok1 = lang_rt_bind(ctx, s_raw, p42);
    assert(read_u8(ctx, ok1) == 1);

    LangVal s_tag = push_sym(ctx, "__i64_tag", 9);
    LangVal pu = lang_rt_alloc_val(ctx, push_unit(ctx), 0);
    LangVal ok2 = lang_rt_bind(ctx, s_tag, pu);
    assert(read_u8(ctx, ok2) == 1);

    return lang_rt_scratch_commit(ctx, m, push_unit(ctx));
}

static LangVal sample_break_proto(LangRtCtx* ctx, uint8_t* out_is_break) {
    LangVal self = lang_rt_this(ctx);
    LangVal par = lang_rt_parent(ctx, self);
    LangVal sym = push_sym(ctx, "outer_v", 7);
    LangVal pf = lang_rt_field(ctx, par, sym);
    LangVal val = lang_rt_deref(ctx, pf);
    *out_is_break = 1;
    return val;
}

static void test_cli_args_and_slots() {
    const char* argv[] = {"prog", "hello"};
    LangRtCtx* ctx = lang_rt_ctx_create(2, argv);

    uint64_t m0 = lang_rt_scratch_mark(ctx);
    LangVal self = lang_rt_this(ctx);
    LangVal p_args = lang_rt_field(ctx, self, push_sym(ctx, "args", 4));
    LangVal p_cnt = lang_rt_field(ctx, p_args, push_sym(ctx, "count", 5));
    LangVal v_cnt = lang_rt_deref(ctx, p_cnt);
    assert(read_u64(ctx, v_cnt) == 2);
    lang_rt_scratch_reset(ctx, m0);

    // Mutable slot write + deref + drop
    LangVal p_mut = lang_rt_alloc_val(ctx, push_raw8(ctx, 10), 1);
    LangVal bound = lang_rt_bind(ctx, push_sym(ctx, "x", 1), p_mut);
    assert(read_u8(ctx, bound) == 1);

    lang_rt_write(ctx, p_mut, push_raw8(ctx, 99));
    LangVal got = lang_rt_deref(ctx, p_mut);
    assert(read_u64(ctx, got) == 99);
    assert(lang_rt_extract_exit_code(ctx, got) == 99);

    lang_rt_drop(ctx, p_mut);
    lang_rt_scratch_reset(ctx, m0);
    lang_rt_ctx_destroy(ctx);
}

static void test_aot_proto_block_break_and_exit_code() {
    LangRtCtx* ctx = lang_rt_ctx_create(0, nullptr);

    // 1. Register AOT proto that closes a struct `{ __raw: 42, __i64_tag: {} }` -> exit code 42
    uint64_t p_struct_addr = lang_rt_register_aot_proto(ctx, "make_i64_42", &sample_struct_block_proto);
    uint64_t off_ps = lang_rt_scratch_push(ctx, &p_struct_addr, 8, 8);
    LangVal p_struct{lang_rt_shape_proto(ctx), off_ps};

    LangVal blk_ptr = lang_rt_block(ctx, p_struct, 0);
    LangVal closed_val = lang_rt_deref(ctx, blk_ptr);
    assert(lang_rt_extract_exit_code(ctx, closed_val) == 42);

    // 2. Register AOT proto that reads parent frame slot and returns is_break = 1
    LangVal p77 = lang_rt_alloc_val(ctx, push_raw8(ctx, 77), 0);
    LangVal ok = lang_rt_bind(ctx, push_sym(ctx, "outer_v", 7), p77);
    assert(read_u8(ctx, ok) == 1);

    uint64_t p_brk_addr = lang_rt_register_aot_proto(ctx, "break_parent_val", &sample_break_proto);
    uint64_t off_pb = lang_rt_scratch_push(ctx, &p_brk_addr, 8, 8);
    LangVal p_brk{lang_rt_shape_proto(ctx), off_pb};

    LangVal brk_ptr = lang_rt_block(ctx, p_brk, 0);
    LangVal brk_val = lang_rt_deref(ctx, brk_ptr);
    assert(read_u64(ctx, brk_val) == 77);

    // 3. Direct lang_rt_eval_proto
    uint8_t is_brk = 0;
    LangVal eval_res = lang_rt_eval_proto(ctx, p_struct, &is_brk);
    assert(is_brk == 0);
    assert(lang_rt_extract_exit_code(ctx, eval_res) == 0); // unit -> 0
    assert(lang_rt_extract_exit_code(ctx, push_sym(ctx, "literals_tests_passed", 21)) == 0); // Symbol -> 0
    assert(lang_rt_extract_exit_code(ctx, p_struct) == 0); // Prototype -> 0

    // 4. ScratchStack commit compacts return value and reclaims garbage
    uint64_t m = lang_rt_scratch_mark(ctx);
    (void)push_raw8(ctx, 111);
    (void)push_raw8(ctx, 222);
    LangVal keep = push_raw8(ctx, 333);
    LangVal compacted = lang_rt_scratch_commit(ctx, m, keep);
    const uint64_t expected_off = (m + 7ULL) & ~7ULL;
    assert(compacted.offset == expected_off);
    assert(read_u64(ctx, compacted) == 333);
    assert(lang_rt_scratch_mark(ctx) == expected_off + 8);

    lang_rt_ctx_destroy(ctx);
}

int main() {
    test_cli_args_and_slots();
    test_aot_proto_block_break_and_exit_code();
    std::cout << "All AOT Bridge C++ tests passed!" << std::endl;
    return 0;
}
