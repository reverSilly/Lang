#pragma once

#include "../runtime/Shape.h"

#include <cstdint>

extern "C" {

typedef struct LangRtCtx LangRtCtx;

// Unified AOT Prototype function signature: returns Runtime::Value by value and sets *out_is_break (0/1).
typedef reverSilly::Lang::Runtime::Value (*LangAotProtoFn)(LangRtCtx* ctx, uint8_t* out_is_break);

// --- Runtime Lifecycle & Fatal Trap ---
LangRtCtx* lang_rt_ctx_create_with_stacks(
    int argc, const char* const* argv, uint64_t frame_bytes, uint64_t scratch_bytes);
void lang_rt_ctx_destroy(LangRtCtx* ctx);
int lang_rt_extract_exit_code(LangRtCtx* ctx, reverSilly::Lang::Runtime::Value val);
[[noreturn]] void lang_rt_trap(const char* msg);

// --- Coroutine scratch VirtualStack (5 pointer-based primitives; ADR-0004) ---
uint8_t* lang_rt_scratch_mark(LangRtCtx* ctx);
uint8_t* lang_rt_scratch_alloc(LangRtCtx* ctx, uint64_t size, uint64_t align);
uint8_t* lang_rt_scratch_push(LangRtCtx* ctx, const void* src, uint64_t size, uint64_t align);
void lang_rt_scratch_reset(LangRtCtx* ctx, uint8_t* mark);
reverSilly::Lang::Runtime::Value lang_rt_scratch_commit(
    LangRtCtx* ctx, uint8_t* mark, reverSilly::Lang::Runtime::Value keep);

// --- Unified frame_stack & dst_ptr Frame Return Protocol (RFC-002) ---
uint8_t* lang_rt_frame_stack_mark(LangRtCtx* ctx);
uint8_t* lang_rt_push_static_frame(
    LangRtCtx* ctx,
    uint64_t body_size,
    uint64_t align,
    const reverSilly::Lang::Runtime::ShapeLayout* open_shape);
void lang_rt_pop_frame(LangRtCtx* ctx);
reverSilly::Lang::Runtime::Value lang_rt_register_live_slot(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value placed_val, uint8_t is_mut);
reverSilly::Lang::Runtime::Value lang_rt_finish_frame_break(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value break_val, uint8_t* dst_ptr);
reverSilly::Lang::Runtime::Value lang_rt_finish_static_frame_close(
    LangRtCtx* ctx,
    const reverSilly::Lang::Runtime::ShapeLayout* closed_shape,
    uint32_t field_count,
    const uint64_t* src_offsets,
    uint8_t* dst_ptr);

// --- Static .rodata Shape / Symbol / Prototype Registration ---
void lang_rt_register_static_shape(
    LangRtCtx* ctx, const reverSilly::Lang::Runtime::ShapeLayout* layout);
uint64_t lang_rt_intern_sym(LangRtCtx* ctx, const char* name, uint64_t len);

uint64_t lang_rt_register_aot_proto_desc(LangRtCtx* ctx, const char* name, LangAotProtoFn fn);
uint64_t lang_rt_make_ffi_extern_desc(
    LangRtCtx* ctx,
    const char* lib_name,
    uint64_t lib_len,
    const char* sym_name,
    uint64_t sym_len,
    uint64_t args_shape,
    uint64_t ret_shape,
    const char* cc,
    uint64_t cc_len);
uint64_t lang_rt_make_ffi_bind_ptr_desc(
    LangRtCtx* ctx,
    const char* fn_slot,
    uint64_t fn_slot_len,
    uint64_t args_shape,
    uint64_t ret_shape,
    const char* cc,
    uint64_t cc_len);

// --- Direct Arena / Stateful Runtime Intrinsics (ADR-0003 PR 3B) ---
void lang_rt_field_map_insert(
    LangRtCtx* ctx, const void* fm, uint64_t sym, const void* rel_ptr, void* out_fm);
void lang_rt_intern_shape(LangRtCtx* ctx, const void* shape_layout, void* out_ptr);
uint64_t lang_rt_symbol_byte_len(LangRtCtx* ctx, uint64_t sym);
uint8_t lang_rt_symbol_byte_at(LangRtCtx* ctx, uint64_t sym, uint64_t idx);
reverSilly::Lang::Runtime::Value lang_rt_symbol_to_bytes(LangRtCtx* ctx, uint64_t sym);
uint64_t lang_rt_symbol_intern_bytes(LangRtCtx* ctx, reverSilly::Lang::Runtime::Value bytes_val);
reverSilly::Lang::Runtime::Value lang_rt_bytes_slice(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value bytes_val, uint64_t start, uint64_t len);
reverSilly::Lang::Runtime::Value lang_rt_bytes_concat(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value lhs_val, reverSilly::Lang::Runtime::Value rhs_val);
uint64_t lang_rt_cli_arg_count(LangRtCtx* ctx);
reverSilly::Lang::Runtime::Value lang_rt_cli_arg_at(LangRtCtx* ctx, uint64_t index);

// --- Core Builtins ---
reverSilly::Lang::Runtime::Value lang_rt_this(LangRtCtx* ctx);
reverSilly::Lang::Runtime::Value lang_rt_caller(LangRtCtx* ctx);
reverSilly::Lang::Runtime::Value lang_rt_in(LangRtCtx* ctx);

reverSilly::Lang::Runtime::Value lang_rt_alloc(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value shape_ptr_val, uint8_t is_mut);
reverSilly::Lang::Runtime::Value lang_rt_alloc_val(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value val, uint8_t is_mut);
void lang_rt_touch(LangRtCtx* ctx, reverSilly::Lang::Runtime::Value ptr_val);
reverSilly::Lang::Runtime::Value lang_rt_bind(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value sym_val, reverSilly::Lang::Runtime::Value ptr_val);
void lang_rt_drop(LangRtCtx* ctx, reverSilly::Lang::Runtime::Value ptr_val);
reverSilly::Lang::Runtime::Value lang_rt_move(LangRtCtx* ctx, reverSilly::Lang::Runtime::Value ptr_val);

reverSilly::Lang::Runtime::Value lang_rt_deref(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value ptr_val);
void lang_rt_write(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value dst_ptr_val, reverSilly::Lang::Runtime::Value val);

uint64_t lang_rt_proto_from_desc_addr(LangRtCtx* ctx, uint64_t desc_addr);
reverSilly::Lang::Runtime::Value lang_rt_make_proto(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value desc_val);
reverSilly::Lang::Runtime::Value lang_rt_eval_proto(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value proto_val, uint8_t* out_is_break);
reverSilly::Lang::Runtime::Value lang_rt_block(
    LangRtCtx* ctx,
    reverSilly::Lang::Runtime::Value proto_val,
    uint32_t seed_count,
    const uint64_t* seed_syms,
    const reverSilly::Lang::Runtime::Value* seed_vals,
    const uint8_t* seed_muts,
    uint8_t* dst_ptr);
reverSilly::Lang::Runtime::Value lang_rt_block_fn(
    LangRtCtx* ctx,
    LangAotProtoFn fn,
    uint32_t seed_count,
    const uint64_t* seed_syms,
    const reverSilly::Lang::Runtime::Value* seed_vals,
    const uint8_t* seed_muts,
    uint8_t* dst_ptr);

reverSilly::Lang::Runtime::Value lang_rt_destroy(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value handle_val);
reverSilly::Lang::Runtime::Value lang_rt_coro_root_frame(
    LangRtCtx* ctx, reverSilly::Lang::Runtime::Value handle_val);

} // extern "C"
