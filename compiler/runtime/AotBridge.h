#pragma once

#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif

// Opaque handles crossing the AOT C ABI boundary (LLVM 18 opaque `ptr`).
typedef struct LangRtCtx LangRtCtx;
typedef struct LangVal LangVal;

// Function signature for AOT-compiled Prototype bodies registered into PrototypeArena.
typedef LangVal* (*LangAotProtoFn)(LangRtCtx* ctx);

// --- Runtime Lifecycle & Executable Entry Helpers ---
LangRtCtx* lang_rt_ctx_create(int argc, const char* const* argv);
void lang_rt_ctx_destroy(LangRtCtx* ctx);
int lang_rt_extract_exit_code(LangRtCtx* ctx, const LangVal* val);

// --- Boxed Value Helpers ---
void lang_rt_val_free(LangVal* val);
LangVal* lang_rt_make_unit(LangRtCtx* ctx);
LangVal* lang_rt_make_raw1(LangRtCtx* ctx, uint8_t v);
LangVal* lang_rt_make_raw4(LangRtCtx* ctx, uint32_t v);
LangVal* lang_rt_make_raw8(LangRtCtx* ctx, uint64_t v);
LangVal* lang_rt_make_sym(LangRtCtx* ctx, const char* name, uint64_t len);
LangVal* lang_rt_make_raw_bytes(LangRtCtx* ctx, const uint8_t* data, uint64_t len);
uint8_t lang_rt_val_as_bool(const LangVal* val);
uint64_t lang_rt_val_as_u64(const LangVal* val);

// --- Core Builtin Hybrid Bridges ---
LangVal* lang_rt_this(LangRtCtx* ctx);
LangVal* lang_rt_parent(LangRtCtx* ctx, const LangVal* ptr_val);
LangVal* lang_rt_field(LangRtCtx* ctx, const LangVal* ptr_val, const LangVal* sym_val);
LangVal* lang_rt_shape(LangRtCtx* ctx, const LangVal* val);

LangVal* lang_rt_alloc(LangRtCtx* ctx, const LangVal* shape_ptr_val, uint8_t is_mut);
LangVal* lang_rt_alloc_val(LangRtCtx* ctx, const LangVal* val, uint8_t is_mut);
void lang_rt_touch(LangRtCtx* ctx, const LangVal* ptr_val);
LangVal* lang_rt_bind(LangRtCtx* ctx, const LangVal* sym_val, const LangVal* ptr_val);
void lang_rt_drop(LangRtCtx* ctx, const LangVal* ptr_val);

LangVal* lang_rt_deref(LangRtCtx* ctx, const LangVal* ptr_val);
void lang_rt_write(LangRtCtx* ctx, const LangVal* dst_ptr_val, const LangVal* val);

LangVal* lang_rt_register_aot_proto(LangRtCtx* ctx, const char* name, LangAotProtoFn fn);
LangVal* lang_rt_eval_proto(LangRtCtx* ctx, const LangVal* proto_val);
LangVal* lang_rt_block(LangRtCtx* ctx, const LangVal* proto_val, uint8_t is_mut);
void lang_rt_break(LangVal* val);

#ifdef __cplusplus
} // extern "C"
#endif
