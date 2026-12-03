#pragma once

#include "Shape.h"

#include <cstdint>

extern "C" {

typedef struct LangRtCtx LangRtCtx;

// Unified AOT Prototype function signature: returns Runtime::Value by value and sets *out_is_break (0/1).
typedef reverSilly::Lang::Runtime::Value (*LangAotProtoFn)(LangRtCtx* ctx, uint8_t* out_is_break);

// --- Runtime Lifecycle & Fatal Trap ---
LangRtCtx* lang_rt_ctx_create(int argc, const char* const* argv);
void lang_rt_ctx_destroy(LangRtCtx* ctx);
int lang_rt_extract_exit_code(LangRtCtx* ctx, reverSilly::Lang::Runtime::Value val);
[[noreturn]] void lang_rt_trap(const char* msg);

// --- Coroutine ScratchStack (5 primitives + base pointer) ---
uint8_t* lang_rt_scratch_base(LangRtCtx* ctx);
uint64_t lang_rt_scratch_mark(LangRtCtx* ctx);
uint64_t lang_rt_scratch_alloc(LangRtCtx* ctx, uint64_t size, uint64_t align);
uint64_t lang_rt_scratch_push(LangRtCtx* ctx, const void* src, uint64_t size, uint64_t align);
void lang_rt_scratch_reset(LangRtCtx* ctx, uint64_t mark);
reverSilly::Lang::Runtime::Value lang_rt_scratch_commit(
    LangRtCtx* ctx, uint64_t mark, reverSilly::Lang::Runtime::Value keep);

// --- Shape / Symbol / Prototype Constants ---
uint64_t lang_rt_shape_unit(LangRtCtx* ctx);
uint64_t lang_rt_shape_raw1(LangRtCtx* ctx);
uint64_t lang_rt_shape_raw2(LangRtCtx* ctx);
uint64_t lang_rt_shape_raw4(LangRtCtx* ctx);
uint64_t lang_rt_shape_raw8(LangRtCtx* ctx);
uint64_t lang_rt_shape_leaf(LangRtCtx* ctx, uint64_t size, uint64_t align);
uint64_t lang_rt_shape_symbol(LangRtCtx* ctx);
uint64_t lang_rt_shape_pointer(LangRtCtx* ctx);
uint64_t lang_rt_shape_proto(LangRtCtx* ctx);
uint64_t lang_rt_shape_meta(LangRtCtx* ctx);

uint64_t lang_rt_intern_sym(LangRtCtx* ctx, const char* name, uint64_t len);
uint64_t lang_rt_make_shape_struct(
    LangRtCtx* ctx,
    uint64_t size,
    uint64_t align,
    uint64_t field_count,
    const char* const* names,
    const uint64_t* name_lens,
    const uint64_t* offsets,
    const uint8_t* muts,
    const uint64_t* sub_shapes);

uint64_t lang_rt_register_aot_proto(LangRtCtx* ctx, const char* name, LangAotProtoFn fn);
uint64_t lang_rt_make_runtime_intrinsic(LangRtCtx* ctx, uint8_t runtime_op_kind);
uint64_t lang_rt_make_ffi_extern(
    LangRtCtx* ctx,
    const char* lib_name,
    uint64_t lib_len,
    const char* sym_name,
    uint64_t sym_len,
    uint64_t args_shape,
    uint64_t ret_shape,
    const char* cc,
    uint64_t cc_len);
uint64_t lang_rt_make_ffi_bind_ptr(
    LangRtCtx* ctx,
    const char* fn_slot,
    uint64_t fn_slot_len,
    uint64_t args_shape,
    uint64_t ret_shape,
    const char* cc,
    uint64_t cc_len);

// --- Core Builtins ---
reverSilly::Lang::Runtime::Value lang_rt_this(LangRtCtx* ctx);
reverSilly::Lang::Runtime::Value lang_rt_caller(LangRtCtx* ctx);
reverSilly::Lang::Runtime::Value lang_rt_in(LangRtCtx* ctx);
reverSilly::Lang::Runtime::Value lang_rt_field(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value ptr_val, reverSilly::Lang::Runtime::Value sym_val);
reverSilly::Lang::Runtime::Value lang_rt_shape(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value val);

reverSilly::Lang::Runtime::Value lang_rt_alloc(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value shape_ptr_val, uint8_t is_mut);
reverSilly::Lang::Runtime::Value lang_rt_alloc_val(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value val, uint8_t is_mut);
void lang_rt_touch(LangRtCtx* ctx, reverSilly::Lang::Runtime::Value ptr_val);
reverSilly::Lang::Runtime::Value lang_rt_bind(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value sym_val, reverSilly::Lang::Runtime::Value ptr_val);
void lang_rt_drop(LangRtCtx* ctx, reverSilly::Lang::Runtime::Value ptr_val);

reverSilly::Lang::Runtime::Value lang_rt_deref(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value ptr_val);
void lang_rt_write(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value dst_ptr_val, reverSilly::Lang::Runtime::Value val);

reverSilly::Lang::Runtime::Value lang_rt_eval_proto(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value proto_val, uint8_t* out_is_break);
reverSilly::Lang::Runtime::Value lang_rt_block(
    LangRtCtx* ctx,
    reverSilly::Lang::Runtime::Value proto_val,
    uint8_t is_mut,
    uint32_t seed_count,
    const uint64_t* seed_syms,
    const reverSilly::Lang::Runtime::Value* seed_vals,
    const uint8_t* seed_muts);
reverSilly::Lang::Runtime::Value lang_rt_block_fn(
    LangRtCtx* ctx,
    LangAotProtoFn fn,
    uint8_t is_mut,
    uint32_t seed_count,
    const uint64_t* seed_syms,
    const reverSilly::Lang::Runtime::Value* seed_vals,
    const uint8_t* seed_muts);

reverSilly::Lang::Runtime::Value lang_rt_destroy(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value handle_val);
reverSilly::Lang::Runtime::Value lang_rt_coro_root_frame(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value handle_val);

} // extern "C"
