#pragma once

#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif

// Transparent 16-byte value ABI crossing the AOT boundary (ADR-0002).
// `offset` is a byte offset relative to `Coroutine::scratch.base`.
typedef struct LangVal {
    uint64_t shape_addr;
    uint64_t offset;
} LangVal;

typedef struct LangRtCtx LangRtCtx;

// Unified AOT Prototype function signature: returns LangVal by value and sets *out_is_break (0/1).
typedef LangVal (*LangAotProtoFn)(LangRtCtx* ctx, uint8_t* out_is_break);

// --- Runtime Lifecycle & Fatal Trap ---
LangRtCtx* lang_rt_ctx_create(int argc, const char* const* argv);
void lang_rt_ctx_destroy(LangRtCtx* ctx);
int lang_rt_extract_exit_code(LangRtCtx* ctx, LangVal val);
[[noreturn]] void lang_rt_trap(const char* msg);

// --- Coroutine ScratchStack (5 primitives + base pointer) ---
uint8_t* lang_rt_scratch_base(LangRtCtx* ctx);
uint64_t lang_rt_scratch_mark(LangRtCtx* ctx);
uint64_t lang_rt_scratch_alloc(LangRtCtx* ctx, uint64_t size, uint64_t align);
uint64_t lang_rt_scratch_push(LangRtCtx* ctx, const void* src, uint64_t size, uint64_t align);
void lang_rt_scratch_reset(LangRtCtx* ctx, uint64_t mark);
LangVal lang_rt_scratch_commit(LangRtCtx* ctx, uint64_t mark, LangVal keep);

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

uint32_t lang_rt_intern_sym(LangRtCtx* ctx, const char* name, uint64_t len);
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
LangVal lang_rt_this(LangRtCtx* ctx);
LangVal lang_rt_caller(LangRtCtx* ctx);
LangVal lang_rt_in(LangRtCtx* ctx);
LangVal lang_rt_parent(LangRtCtx* ctx, LangVal ptr_val);
LangVal lang_rt_field(LangRtCtx* ctx, LangVal ptr_val, LangVal sym_val);
LangVal lang_rt_shape(LangRtCtx* ctx, LangVal val);

LangVal lang_rt_alloc(LangRtCtx* ctx, LangVal shape_ptr_val, uint8_t is_mut);
LangVal lang_rt_alloc_val(LangRtCtx* ctx, LangVal val, uint8_t is_mut);
void lang_rt_touch(LangRtCtx* ctx, LangVal ptr_val);
LangVal lang_rt_bind(LangRtCtx* ctx, LangVal sym_val, LangVal ptr_val);
void lang_rt_drop(LangRtCtx* ctx, LangVal ptr_val);

LangVal lang_rt_deref(LangRtCtx* ctx, LangVal ptr_val);
void lang_rt_write(LangRtCtx* ctx, LangVal dst_ptr_val, LangVal val);

LangVal lang_rt_eval_proto(LangRtCtx* ctx, LangVal proto_val, uint8_t* out_is_break);
LangVal lang_rt_block(LangRtCtx* ctx, LangVal proto_val, uint8_t is_mut);

LangVal lang_rt_destroy(LangRtCtx* ctx, LangVal handle_val);
LangVal lang_rt_coro_root_frame(LangRtCtx* ctx, LangVal handle_val);

#ifdef __cplusplus
} // extern "C"
#endif
