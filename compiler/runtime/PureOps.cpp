#include "PureOps.h"

#if defined(LANG_PURE_OPS_BITCODE)
extern "C" [[noreturn]] void lang_rt_trap(const char* msg);
namespace {
[[noreturn]] void pure_trap(const char* msg) { lang_rt_trap(msg); }
[[noreturn]] void pure_out_of_range(const char* msg) { lang_rt_trap(msg); }
} // namespace
#else
#include <stdexcept>
namespace {
[[noreturn]] void pure_trap(const char* msg) { throw std::runtime_error(msg); }
[[noreturn]] void pure_out_of_range(const char* msg) { throw std::out_of_range(msg); }
} // namespace
#endif

namespace {

constexpr uint32_t kPureEmptyBucket = 0xFFFFFFFFu;

inline uint32_t pure_hash_sym(uint64_t sym) noexcept {
    return static_cast<uint32_t>(sym ^ (sym >> 32));
}

inline const LangPureFieldEntry* pure_field_map_find(const LangPureFieldMapInline* fm, uint64_t sym) noexcept {
    if (!fm || fm->count == 0 || sym == 0 || fm->entries_ptr == 0) {
        return nullptr;
    }
    const auto* arr = reinterpret_cast<const LangPureFieldEntry*>(fm->entries_ptr);
    if (fm->buckets_ptr == 0) {
        for (uint32_t i = 0; i < fm->count; ++i) {
            if (arr[i].sym == sym) {
                return &arr[i];
            }
        }
        return nullptr;
    }
    const auto* buckets = reinterpret_cast<const uint32_t*>(fm->buckets_ptr);
    uint32_t slot = pure_hash_sym(sym) & fm->bucket_mask;
    while (true) {
        uint32_t idx = buckets[slot];
        if (idx == kPureEmptyBucket) {
            return nullptr;
        }
        if (arr[idx].sym == sym) {
            return &arr[idx];
        }
        slot = (slot + 1) & fm->bucket_mask;
    }
}

} // namespace

extern "C" {

#define LANG_DEFINE_INT_OPS(W, U, S, SMIN) \
    U lang_bc_add_i##W(U a, U b) { return static_cast<U>(a + b); } \
    U lang_bc_sub_i##W(U a, U b) { return static_cast<U>(a - b); } \
    U lang_bc_mul_i##W(U a, U b) { return static_cast<U>(a * b); } \
    U lang_bc_sdiv_i##W(U a, U b) { \
        S sa = static_cast<S>(a), sb = static_cast<S>(b); \
        if (sb == 0) pure_trap("intrinsic sdiv: division by zero"); \
        if (sa == (SMIN) && sb == static_cast<S>(-1)) pure_trap("intrinsic sdiv: signed overflow"); \
        return static_cast<U>(static_cast<S>(sa / sb)); \
    } \
    U lang_bc_udiv_i##W(U a, U b) { \
        if (b == 0) pure_trap("intrinsic udiv: division by zero"); \
        return static_cast<U>(a / b); \
    } \
    U lang_bc_srem_i##W(U a, U b) { \
        S sa = static_cast<S>(a), sb = static_cast<S>(b); \
        if (sb == 0) pure_trap("intrinsic srem: division by zero"); \
        if (sa == (SMIN) && sb == static_cast<S>(-1)) return 0; \
        return static_cast<U>(static_cast<S>(sa % sb)); \
    } \
    U lang_bc_urem_i##W(U a, U b) { \
        if (b == 0) pure_trap("intrinsic urem: division by zero"); \
        return static_cast<U>(a % b); \
    } \
    U lang_bc_bitand_i##W(U a, U b) { return static_cast<U>(a & b); } \
    U lang_bc_bitor_i##W(U a, U b) { return static_cast<U>(a | b); } \
    U lang_bc_bitxor_i##W(U a, U b) { return static_cast<U>(a ^ b); } \
    U lang_bc_shl_i##W(U a, U b) { \
        if (b >= W) pure_trap("intrinsic shl: shift amount out of range"); \
        return static_cast<U>(a << b); \
    } \
    U lang_bc_ashr_i##W(U a, U b) { \
        if (b >= W) pure_trap("intrinsic ashr: shift amount out of range"); \
        return static_cast<U>(static_cast<S>(a) >> b); \
    } \
    U lang_bc_lshr_i##W(U a, U b) { \
        if (b >= W) pure_trap("intrinsic lshr: shift amount out of range"); \
        return static_cast<U>(a >> b); \
    } \
    U lang_bc_bitnot_i##W(U a) { return static_cast<U>(~a); } \
    uint8_t lang_bc_eq_i##W(U a, U b) { return a == b ? 1 : 0; } \
    uint8_t lang_bc_slt_i##W(U a, U b) { return static_cast<S>(a) < static_cast<S>(b) ? 1 : 0; } \
    uint8_t lang_bc_ult_i##W(U a, U b) { return a < b ? 1 : 0; } \
    uint8_t lang_bc_sle_i##W(U a, U b) { return static_cast<S>(a) <= static_cast<S>(b) ? 1 : 0; } \
    uint8_t lang_bc_ule_i##W(U a, U b) { return a <= b ? 1 : 0; }

LANG_DEFINE_INT_OPS(8, uint8_t, int8_t, INT8_MIN)
LANG_DEFINE_INT_OPS(16, uint16_t, int16_t, INT16_MIN)
LANG_DEFINE_INT_OPS(32, uint32_t, int32_t, INT32_MIN)
LANG_DEFINE_INT_OPS(64, uint64_t, int64_t, INT64_MIN)
#undef LANG_DEFINE_INT_OPS

float lang_bc_fadd_f32(float a, float b) { return a + b; }
float lang_bc_fsub_f32(float a, float b) { return a - b; }
float lang_bc_fmul_f32(float a, float b) { return a * b; }
float lang_bc_fdiv_f32(float a, float b) { return a / b; }
uint8_t lang_bc_feq_f32(float a, float b) { return a == b ? 1 : 0; }
uint8_t lang_bc_flt_f32(float a, float b) { return a < b ? 1 : 0; }
uint8_t lang_bc_fle_f32(float a, float b) { return a <= b ? 1 : 0; }

double lang_bc_fadd_f64(double a, double b) { return a + b; }
double lang_bc_fsub_f64(double a, double b) { return a - b; }
double lang_bc_fmul_f64(double a, double b) { return a * b; }
double lang_bc_fdiv_f64(double a, double b) { return a / b; }
uint8_t lang_bc_feq_f64(double a, double b) { return a == b ? 1 : 0; }
uint8_t lang_bc_flt_f64(double a, double b) { return a < b ? 1 : 0; }
uint8_t lang_bc_fle_f64(double a, double b) { return a <= b ? 1 : 0; }

#define LANG_DEFINE_INT_CAST_PAIR(FW, FU, FS, TW, TU, TS) \
    TU lang_bc_sext_i##FW##_to_i##TW(FU v) { return static_cast<TU>(static_cast<TS>(static_cast<FS>(v))); } \
    TU lang_bc_zext_i##FW##_to_i##TW(FU v) { return static_cast<TU>(v); } \
    TU lang_bc_trunc_i##FW##_to_i##TW(FU v) { return static_cast<TU>(v); }

#define LANG_DEFINE_INT_CAST_FROM(FW, FU, FS) \
    LANG_DEFINE_INT_CAST_PAIR(FW, FU, FS, 8, uint8_t, int8_t) \
    LANG_DEFINE_INT_CAST_PAIR(FW, FU, FS, 16, uint16_t, int16_t) \
    LANG_DEFINE_INT_CAST_PAIR(FW, FU, FS, 32, uint32_t, int32_t) \
    LANG_DEFINE_INT_CAST_PAIR(FW, FU, FS, 64, uint64_t, int64_t) \
    float lang_bc_sitofp_i##FW##_to_f32(FU v) { return static_cast<float>(static_cast<FS>(v)); } \
    double lang_bc_sitofp_i##FW##_to_f64(FU v) { return static_cast<double>(static_cast<FS>(v)); } \
    float lang_bc_uitofp_i##FW##_to_f32(FU v) { return static_cast<float>(v); } \
    double lang_bc_uitofp_i##FW##_to_f64(FU v) { return static_cast<double>(v); } \
    FU lang_bc_fptosi_f32_to_i##FW(float v) { return static_cast<FU>(static_cast<FS>(v)); } \
    FU lang_bc_fptosi_f64_to_i##FW(double v) { return static_cast<FU>(static_cast<FS>(v)); } \
    FU lang_bc_fptoui_f32_to_i##FW(float v) { return static_cast<FU>(v); } \
    FU lang_bc_fptoui_f64_to_i##FW(double v) { return static_cast<FU>(v); }

LANG_DEFINE_INT_CAST_FROM(8, uint8_t, int8_t)
LANG_DEFINE_INT_CAST_FROM(16, uint16_t, int16_t)
LANG_DEFINE_INT_CAST_FROM(32, uint32_t, int32_t)
LANG_DEFINE_INT_CAST_FROM(64, uint64_t, int64_t)
#undef LANG_DEFINE_INT_CAST_FROM
#undef LANG_DEFINE_INT_CAST_PAIR

double lang_bc_fpext_f32_to_f64(float v) { return static_cast<double>(v); }
float lang_bc_fptrunc_f64_to_f32(double v) { return static_cast<float>(v); }

uint8_t lang_bc_eq_bytes(const uint8_t* a, const uint8_t* b, uint64_t len) {
    for (uint64_t i = 0; i < len; ++i) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

void lang_bc_field_map_empty(void* out_fm) {
    auto* dst = static_cast<LangPureFieldMapInline*>(out_fm);
    dst->entries_ptr = 0;
    dst->count = 0;
    dst->bucket_mask = 0;
    dst->buckets_ptr = 0;
}

uint8_t lang_bc_field_map_is_empty(const void* fm) {
    const auto* m = static_cast<const LangPureFieldMapInline*>(fm);
    return m->count == 0 ? 1 : 0;
}

uint64_t lang_bc_field_map_count(const void* fm) {
    const auto* m = static_cast<const LangPureFieldMapInline*>(fm);
    return static_cast<uint64_t>(m->count);
}

void lang_bc_field_map_get(const void* fm, uint64_t sym, void* out_ptr) {
    const auto* m = static_cast<const LangPureFieldMapInline*>(fm);
    auto* dst = static_cast<LangPurePointerLayout*>(out_ptr);
    const LangPureFieldEntry* fe = pure_field_map_find(m, sym);
    if (fe) {
        *dst = fe->rel_ptr;
    } else {
        *dst = LangPurePointerLayout{0, 0, 0, {0, 0, 0, 0, 0, 0, 0}};
    }
}

void lang_bc_field_map_at(const void* fm, uint64_t idx, void* out_entry) {
    const auto* m = static_cast<const LangPureFieldMapInline*>(fm);
    if (idx >= static_cast<uint64_t>(m->count)) {
        pure_out_of_range("FieldMapInline::at: index out of range");
    }
    const auto* arr = reinterpret_cast<const LangPureFieldEntry*>(m->entries_ptr);
    *static_cast<LangPureFieldEntry*>(out_entry) = arr[idx];
}

void lang_bc_field_map_ptr_shape(const void* ptr, uint64_t shape_meta_addr, void* out_ptr) {
    const auto* p = static_cast<const LangPurePointerLayout*>(ptr);
    if (p->shape_ptr == 0) {
        pure_trap("field_map.ptr_shape: null shape_ptr");
    }
    *static_cast<LangPurePointerLayout*>(out_ptr) =
        LangPurePointerLayout{p->shape_ptr, shape_meta_addr, 0, {0, 0, 0, 0, 0, 0, 0}};
}

uint8_t lang_bc_bytes_at(const uint8_t* data, uint64_t len, uint64_t idx) {
    if (idx >= len) {
        pure_out_of_range("intrinsics.bytes_at: out of range");
    }
    return data[idx];
}

void lang_bc_shape_field_of(const void* base_ptr, uint64_t sym, void* out_ptr) {
    const auto* p = static_cast<const LangPurePointerLayout*>(base_ptr);
    auto* dst = static_cast<LangPurePointerLayout*>(out_ptr);
    if (p->shape_ptr == 0) {
        *dst = LangPurePointerLayout{0, 0, 0, {0, 0, 0, 0, 0, 0, 0}};
        return;
    }
    const auto* sh = reinterpret_cast<const LangPureShapeLayout*>(p->shape_ptr);
    const LangPureFieldEntry* fe = pure_field_map_find(&sh->fields, sym);
    if (!fe) {
        *dst = LangPurePointerLayout{0, 0, 0, {0, 0, 0, 0, 0, 0, 0}};
        return;
    }
    const uint8_t eff_mut = (p->mutability != 0 && fe->rel_ptr.mutability != 0) ? 1 : 0;
    *dst = LangPurePointerLayout{
        p->addr + fe->rel_ptr.addr, fe->rel_ptr.shape_ptr, eff_mut, {0, 0, 0, 0, 0, 0, 0}};
}

} // extern "C"
