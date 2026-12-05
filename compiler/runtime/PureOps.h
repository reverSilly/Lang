#pragma once

#include <stdint.h>
#include <type_traits>

// Freestanding, flat-ABI pure primitive operations (ADR-0003 Decision 3).
// Compiled TWICE from a single source of truth (PureOps.cpp, reusing CoreAbi.h):
//   1. Into `liblang_runtime` (host C++) for interpreter evaluation.
//   2. Into `embedded_ops.bc` via same-major `clang++ -O1 -emit-llvm -fno-exceptions -fno-rtti`
//      for LLVM AOT bitcode linking and -O2 inlining/constant-folding.
//
// Strict ABI invariant: EVERY exported symbol uses ONLY fixed-width scalars and raw pointers
// (out-parameters for aggregates). NEVER pass or return structs by value.

extern "C" {

// --- Integer Binary, Unary & Comparison Ops (widths: 8, 16, 32, 64) ---
#define LANG_DECL_INT_BINOPS(W, U) \
    U lang_bc_add_i##W(U a, U b); \
    U lang_bc_sub_i##W(U a, U b); \
    U lang_bc_mul_i##W(U a, U b); \
    U lang_bc_sdiv_i##W(U a, U b); \
    U lang_bc_udiv_i##W(U a, U b); \
    U lang_bc_srem_i##W(U a, U b); \
    U lang_bc_urem_i##W(U a, U b); \
    U lang_bc_bitand_i##W(U a, U b); \
    U lang_bc_bitor_i##W(U a, U b); \
    U lang_bc_bitxor_i##W(U a, U b); \
    U lang_bc_shl_i##W(U a, U b); \
    U lang_bc_ashr_i##W(U a, U b); \
    U lang_bc_lshr_i##W(U a, U b); \
    U lang_bc_bitnot_i##W(U a); \
    uint8_t lang_bc_eq_i##W(U a, U b); \
    uint8_t lang_bc_slt_i##W(U a, U b); \
    uint8_t lang_bc_ult_i##W(U a, U b); \
    uint8_t lang_bc_sle_i##W(U a, U b); \
    uint8_t lang_bc_ule_i##W(U a, U b);

LANG_DECL_INT_BINOPS(8, uint8_t)
LANG_DECL_INT_BINOPS(16, uint16_t)
LANG_DECL_INT_BINOPS(32, uint32_t)
LANG_DECL_INT_BINOPS(64, uint64_t)
#undef LANG_DECL_INT_BINOPS

// --- Float Binary & Comparison Ops (f32, f64) ---
float lang_bc_fadd_f32(float a, float b);
float lang_bc_fsub_f32(float a, float b);
float lang_bc_fmul_f32(float a, float b);
float lang_bc_fdiv_f32(float a, float b);
uint8_t lang_bc_feq_f32(float a, float b);
uint8_t lang_bc_flt_f32(float a, float b);
uint8_t lang_bc_fle_f32(float a, float b);

double lang_bc_fadd_f64(double a, double b);
double lang_bc_fsub_f64(double a, double b);
double lang_bc_fmul_f64(double a, double b);
double lang_bc_fdiv_f64(double a, double b);
uint8_t lang_bc_feq_f64(double a, double b);
uint8_t lang_bc_flt_f64(double a, double b);
uint8_t lang_bc_fle_f64(double a, double b);

// --- Cast Ops ---
#define LANG_DECL_INT_CAST_PAIR(FW, FU, TW, TU) \
    TU lang_bc_sext_i##FW##_to_i##TW(FU v); \
    TU lang_bc_zext_i##FW##_to_i##TW(FU v); \
    TU lang_bc_trunc_i##FW##_to_i##TW(FU v);

#define LANG_DECL_INT_CAST_FROM(FW, FU) \
    LANG_DECL_INT_CAST_PAIR(FW, FU, 8, uint8_t) \
    LANG_DECL_INT_CAST_PAIR(FW, FU, 16, uint16_t) \
    LANG_DECL_INT_CAST_PAIR(FW, FU, 32, uint32_t) \
    LANG_DECL_INT_CAST_PAIR(FW, FU, 64, uint64_t) \
    float lang_bc_sitofp_i##FW##_to_f32(FU v); \
    double lang_bc_sitofp_i##FW##_to_f64(FU v); \
    float lang_bc_uitofp_i##FW##_to_f32(FU v); \
    double lang_bc_uitofp_i##FW##_to_f64(FU v); \
    FU lang_bc_fptosi_f32_to_i##FW(float v); \
    FU lang_bc_fptosi_f64_to_i##FW(double v); \
    FU lang_bc_fptoui_f32_to_i##FW(float v); \
    FU lang_bc_fptoui_f64_to_i##FW(double v);

LANG_DECL_INT_CAST_FROM(8, uint8_t)
LANG_DECL_INT_CAST_FROM(16, uint16_t)
LANG_DECL_INT_CAST_FROM(32, uint32_t)
LANG_DECL_INT_CAST_FROM(64, uint64_t)
#undef LANG_DECL_INT_CAST_FROM
#undef LANG_DECL_INT_CAST_PAIR

double lang_bc_fpext_f32_to_f64(float v);
float lang_bc_fptrunc_f64_to_f32(double v);

// --- Arbitrary-Width Byte Equality ---
uint8_t lang_bc_eq_bytes(const uint8_t* a, const uint8_t* b, uint64_t len);

// --- Pure Read-Only Runtime Primitives (FieldMap / BytesAt / ShapeLayout) ---
void lang_bc_field_map_empty(void* out_fm);
uint8_t lang_bc_field_map_is_empty(const void* fm);
uint64_t lang_bc_field_map_count(const void* fm);
void lang_bc_field_map_get(const void* fm, uint64_t sym, void* out_ptr);
void lang_bc_field_map_at(const void* fm, uint64_t idx, void* out_entry);
void lang_bc_field_map_ptr_shape(const void* ptr, uint64_t shape_meta_addr, void* out_ptr);
uint8_t lang_bc_bytes_at(const uint8_t* data, uint64_t len, uint64_t idx);
uint8_t lang_bc_bytes_at_val(uint64_t shape_addr, const uint8_t* data, uint64_t idx);
void lang_bc_field(const void* base_ptr, uint64_t sym, void* out_ptr);
void lang_bc_make_shape_ptr(uint64_t shape_addr, uint64_t shape_meta_addr, void* out_ptr);

} // extern "C"

namespace reverSilly::Lang::Runtime {

// Host-only constexpr UB guard predicates (unexported; never instantiated in embedded_ops.bc).
template <typename U>
constexpr bool scalar_div_nonzero(U b) noexcept {
    return b != 0;
}

template <typename U>
constexpr bool scalar_sdiv_no_overflow(U a, U b) noexcept {
    using S = std::make_signed_t<U>;
    constexpr S kMin = static_cast<S>(U{1} << (sizeof(U) * 8 - 1));
    return !(static_cast<S>(a) == kMin && static_cast<S>(b) == static_cast<S>(-1));
}

template <typename U>
constexpr bool scalar_shift_ok(U b) noexcept {
    return b < static_cast<U>(sizeof(U) * 8);
}

} // namespace reverSilly::Lang::Runtime
