#include "../runtime/AotBridge.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>

static LangVal* sample_struct_block_proto(LangRtCtx* ctx) {
    LangVal* s_raw = lang_rt_make_sym(ctx, "__raw", 5);
    LangVal* v42 = lang_rt_make_raw8(ctx, 42);
    LangVal* p42 = lang_rt_alloc_val(ctx, v42, 0);
    LangVal* ok1 = lang_rt_bind(ctx, s_raw, p42);
    assert(lang_rt_val_as_bool(ok1) == 1);

    LangVal* s_tag = lang_rt_make_sym(ctx, "__i64_tag", 9);
    LangVal* u = lang_rt_make_unit(ctx);
    LangVal* pu = lang_rt_alloc_val(ctx, u, 0);
    LangVal* ok2 = lang_rt_bind(ctx, s_tag, pu);
    assert(lang_rt_val_as_bool(ok2) == 1);

    lang_rt_val_free(s_raw);
    lang_rt_val_free(v42);
    lang_rt_val_free(p42);
    lang_rt_val_free(ok1);
    lang_rt_val_free(s_tag);
    lang_rt_val_free(u);
    lang_rt_val_free(pu);
    lang_rt_val_free(ok2);
    return lang_rt_make_unit(ctx);
}

static LangVal* sample_break_proto(LangRtCtx* ctx) {
    // Read `outer_v` from parent frame and #break it out of the block
    LangVal* self = lang_rt_this(ctx);
    LangVal* par = lang_rt_parent(ctx, self);
    LangVal* sym = lang_rt_make_sym(ctx, "outer_v", 7);
    LangVal* pf = lang_rt_field(ctx, par, sym);
    LangVal* val = lang_rt_deref(ctx, pf);

    lang_rt_val_free(self);
    lang_rt_val_free(par);
    lang_rt_val_free(sym);
    lang_rt_val_free(pf);

    lang_rt_break(val);
    return nullptr; // unreachable
}

static void test_cli_args_and_slots() {
    const char* argv[] = {"prog", "hello"};
    LangRtCtx* ctx = lang_rt_ctx_create(2, argv);

    // 1. Verify `args.count == 2` injected into root frame
    LangVal* self = lang_rt_this(ctx);
    LangVal* s_args = lang_rt_make_sym(ctx, "args", 4);
    LangVal* p_args = lang_rt_field(ctx, self, s_args);
    LangVal* s_cnt = lang_rt_make_sym(ctx, "count", 5);
    LangVal* p_cnt = lang_rt_field(ctx, p_args, s_cnt);
    LangVal* v_cnt = lang_rt_deref(ctx, p_cnt);
    assert(lang_rt_val_as_u64(v_cnt) == 2);

    // 2. Mutable slot write + deref + drop
    LangVal* v10 = lang_rt_make_raw8(ctx, 10);
    LangVal* p_mut = lang_rt_alloc_val(ctx, v10, 1);
    LangVal* s_x = lang_rt_make_sym(ctx, "x", 1);
    LangVal* bound = lang_rt_bind(ctx, s_x, p_mut);
    assert(lang_rt_val_as_bool(bound) == 1);

    LangVal* v99 = lang_rt_make_raw8(ctx, 99);
    lang_rt_write(ctx, p_mut, v99);
    LangVal* got = lang_rt_deref(ctx, p_mut);
    assert(lang_rt_val_as_u64(got) == 99);
    assert(lang_rt_extract_exit_code(ctx, got) == 99);

    lang_rt_drop(ctx, p_mut);

    // 3. Cleanup
    lang_rt_val_free(self);
    lang_rt_val_free(s_args);
    lang_rt_val_free(p_args);
    lang_rt_val_free(s_cnt);
    lang_rt_val_free(p_cnt);
    lang_rt_val_free(v_cnt);
    lang_rt_val_free(v10);
    lang_rt_val_free(p_mut);
    lang_rt_val_free(s_x);
    lang_rt_val_free(bound);
    lang_rt_val_free(v99);
    lang_rt_val_free(got);
    lang_rt_ctx_destroy(ctx);
}

static void test_aot_proto_block_break_and_exit_code() {
    LangRtCtx* ctx = lang_rt_ctx_create(0, nullptr);

    // 1. Register AOT proto that closes a struct `{ __raw: 42, __i64_tag: {} }` -> exit code 42
    LangVal* p_struct = lang_rt_register_aot_proto(ctx, "make_i64_42", &sample_struct_block_proto);
    LangVal* blk_ptr = lang_rt_block(ctx, p_struct, 0);
    LangVal* closed_val = lang_rt_deref(ctx, blk_ptr);
    assert(lang_rt_extract_exit_code(ctx, closed_val) == 42);

    // 2. Register AOT proto that reads parent frame slot and exits via lang_rt_break
    LangVal* v77 = lang_rt_make_raw8(ctx, 77);
    LangVal* p77 = lang_rt_alloc_val(ctx, v77, 0);
    LangVal* s_outer = lang_rt_make_sym(ctx, "outer_v", 7);
    LangVal* ok = lang_rt_bind(ctx, s_outer, p77);
    assert(lang_rt_val_as_bool(ok) == 1);

    LangVal* p_brk = lang_rt_register_aot_proto(ctx, "break_parent_val", &sample_break_proto);
    LangVal* brk_ptr = lang_rt_block(ctx, p_brk, 0);
    LangVal* brk_val = lang_rt_deref(ctx, brk_ptr);
    assert(lang_rt_val_as_u64(brk_val) == 77);

    // 3. Direct lang_rt_eval_proto
    LangVal* eval_res = lang_rt_eval_proto(ctx, p_struct);
    assert(lang_rt_extract_exit_code(ctx, eval_res) == 0); // unit -> 0

    lang_rt_val_free(p_struct);
    lang_rt_val_free(blk_ptr);
    lang_rt_val_free(closed_val);
    lang_rt_val_free(v77);
    lang_rt_val_free(p77);
    lang_rt_val_free(s_outer);
    lang_rt_val_free(ok);
    lang_rt_val_free(p_brk);
    lang_rt_val_free(brk_ptr);
    lang_rt_val_free(brk_val);
    lang_rt_val_free(eval_res);
    lang_rt_ctx_destroy(ctx);
}

int main() {
    test_cli_args_and_slots();
    test_aot_proto_block_break_and_exit_code();
    std::cout << "All AOT Bridge C++ tests passed!" << std::endl;
    return 0;
}
