#include "PureOps.h"
#include "CoreAbi.h"
#include "../utility/ScalarOps.h"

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

using namespace reverSilly::Lang::Runtime;
namespace ScalarOps = reverSilly::Lang::Utility::ScalarOps;

extern "C" {

#define LANG_DEFINE_INT_OPS(W, U) \
    U lang_bc_add_i##W(U a, U b)    { return ScalarOps::add(a, b); } \
    U lang_bc_sub_i##W(U a, U b)    { return ScalarOps::sub(a, b); } \
    U lang_bc_mul_i##W(U a, U b)    { return ScalarOps::mul(a, b); } \
    U lang_bc_sdiv_i##W(U a, U b)   { return ScalarOps::sdiv(a, b); } \
    U lang_bc_udiv_i##W(U a, U b)   { return ScalarOps::udiv(a, b); } \
    U lang_bc_srem_i##W(U a, U b)   { return ScalarOps::srem(a, b); } \
    U lang_bc_urem_i##W(U a, U b)   { return ScalarOps::urem(a, b); } \
    U lang_bc_bitand_i##W(U a, U b) { return ScalarOps::bitand_op(a, b); } \
    U lang_bc_bitor_i##W(U a, U b)  { return ScalarOps::bitor_op(a, b); } \
    U lang_bc_bitxor_i##W(U a, U b) { return ScalarOps::bitxor_op(a, b); } \
    U lang_bc_shl_i##W(U a, U b)    { return ScalarOps::shl(a, b); } \
    U lang_bc_ashr_i##W(U a, U b)   { return ScalarOps::ashr(a, b); } \
    U lang_bc_lshr_i##W(U a, U b)   { return ScalarOps::lshr(a, b); } \
    U lang_bc_bitnot_i##W(U a)      { return ScalarOps::bitnot_op(a); } \
    uint8_t lang_bc_eq_i##W(U a, U b)  { return ScalarOps::eq(a, b); } \
    uint8_t lang_bc_slt_i##W(U a, U b) { return ScalarOps::slt(a, b); } \
    uint8_t lang_bc_ult_i##W(U a, U b) { return ScalarOps::ult(a, b); } \
    uint8_t lang_bc_sle_i##W(U a, U b) { return ScalarOps::sle(a, b); } \
    uint8_t lang_bc_ule_i##W(U a, U b) { return ScalarOps::ule(a, b); }

LANG_DEFINE_INT_OPS(8, uint8_t)
LANG_DEFINE_INT_OPS(16, uint16_t)
LANG_DEFINE_INT_OPS(32, uint32_t)
LANG_DEFINE_INT_OPS(64, uint64_t)
#undef LANG_DEFINE_INT_OPS

float lang_bc_fadd_f32(float a, float b) { return ScalarOps::fadd(a, b); }
float lang_bc_fsub_f32(float a, float b) { return ScalarOps::fsub(a, b); }
float lang_bc_fmul_f32(float a, float b) { return ScalarOps::fmul(a, b); }
float lang_bc_fdiv_f32(float a, float b) { return ScalarOps::fdiv(a, b); }
uint8_t lang_bc_feq_f32(float a, float b) { return ScalarOps::feq(a, b); }
uint8_t lang_bc_flt_f32(float a, float b) { return ScalarOps::flt(a, b); }
uint8_t lang_bc_fle_f32(float a, float b) { return ScalarOps::fle(a, b); }

double lang_bc_fadd_f64(double a, double b) { return ScalarOps::fadd(a, b); }
double lang_bc_fsub_f64(double a, double b) { return ScalarOps::fsub(a, b); }
double lang_bc_fmul_f64(double a, double b) { return ScalarOps::fmul(a, b); }
double lang_bc_fdiv_f64(double a, double b) { return ScalarOps::fdiv(a, b); }
uint8_t lang_bc_feq_f64(double a, double b) { return ScalarOps::feq(a, b); }
uint8_t lang_bc_flt_f64(double a, double b) { return ScalarOps::flt(a, b); }
uint8_t lang_bc_fle_f64(double a, double b) { return ScalarOps::fle(a, b); }

#define LANG_DEFINE_INT_CAST_PAIR(FW, FU, TW, TU) \
    TU lang_bc_sext_i##FW##_to_i##TW(FU v)  { return ScalarOps::sext<FU, TU>(v); } \
    TU lang_bc_zext_i##FW##_to_i##TW(FU v)  { return ScalarOps::zext<FU, TU>(v); } \
    TU lang_bc_trunc_i##FW##_to_i##TW(FU v) { return ScalarOps::trunc<FU, TU>(v); }

#define LANG_DEFINE_INT_CAST_FROM(FW, FU) \
    LANG_DEFINE_INT_CAST_PAIR(FW, FU, 8, uint8_t) \
    LANG_DEFINE_INT_CAST_PAIR(FW, FU, 16, uint16_t) \
    LANG_DEFINE_INT_CAST_PAIR(FW, FU, 32, uint32_t) \
    LANG_DEFINE_INT_CAST_PAIR(FW, FU, 64, uint64_t) \
    float lang_bc_sitofp_i##FW##_to_f32(FU v)  { return ScalarOps::sitofp<FU, float>(v); } \
    double lang_bc_sitofp_i##FW##_to_f64(FU v) { return ScalarOps::sitofp<FU, double>(v); } \
    float lang_bc_uitofp_i##FW##_to_f32(FU v)  { return ScalarOps::uitofp<FU, float>(v); } \
    double lang_bc_uitofp_i##FW##_to_f64(FU v) { return ScalarOps::uitofp<FU, double>(v); } \
    FU lang_bc_fptosi_f32_to_i##FW(float v)    { return ScalarOps::fptosi<float, FU>(v); } \
    FU lang_bc_fptosi_f64_to_i##FW(double v)   { return ScalarOps::fptosi<double, FU>(v); } \
    FU lang_bc_fptoui_f32_to_i##FW(float v)    { return ScalarOps::fptoui<float, FU>(v); } \
    FU lang_bc_fptoui_f64_to_i##FW(double v)   { return ScalarOps::fptoui<double, FU>(v); }

LANG_DEFINE_INT_CAST_FROM(8, uint8_t)
LANG_DEFINE_INT_CAST_FROM(16, uint16_t)
LANG_DEFINE_INT_CAST_FROM(32, uint32_t)
LANG_DEFINE_INT_CAST_FROM(64, uint64_t)
#undef LANG_DEFINE_INT_CAST_FROM
#undef LANG_DEFINE_INT_CAST_PAIR

double lang_bc_fpext_f32_to_f64(float v) { return ScalarOps::fpext(v); }
float lang_bc_fptrunc_f64_to_f32(double v) { return ScalarOps::fptrunc(v); }

uint8_t lang_bc_eq_bytes(const uint8_t* a, const uint8_t* b, uint64_t len) {
    return ScalarOps::eq_bytes(a, b, len);
}

void lang_bc_field_map_empty(void* out_fm) {
    *static_cast<FieldMapInline*>(out_fm) = FieldMapInline{};
}

uint8_t lang_bc_field_map_is_empty(const void* fm) {
    return static_cast<const FieldMapInline*>(fm)->is_empty() ? 1 : 0;
}

uint64_t lang_bc_field_map_count(const void* fm) {
    return static_cast<uint64_t>(static_cast<const FieldMapInline*>(fm)->count);
}

void lang_bc_field_map_get(const void* fm, uint64_t sym, void* out_ptr) {
    *static_cast<PointerLayout*>(out_ptr) = static_cast<const FieldMapInline*>(fm)->get(sym);
}

void lang_bc_field_map_at(const void* fm, uint64_t idx, void* out_entry) {
    const auto* m = static_cast<const FieldMapInline*>(fm);
    if (idx >= static_cast<uint64_t>(m->count)) {
        pure_out_of_range("FieldMapInline::at: index out of range");
    }
    *static_cast<FieldEntry*>(out_entry) = m->entries_begin()[idx];
}

static void make_shape_ptr_checked(
    uint64_t shape_addr, uint64_t shape_meta_addr, void* out_ptr, const char* err) {
    if (shape_addr == 0) pure_trap(err);
    *static_cast<PointerLayout*>(out_ptr) = PointerLayout{shape_addr, shape_meta_addr, 0};
}

void lang_bc_field_map_ptr_shape(const void* ptr, uint64_t shape_meta_addr, void* out_ptr) {
    make_shape_ptr_checked(
        static_cast<const PointerLayout*>(ptr)->shape_ptr,
        shape_meta_addr, out_ptr, "field_map.ptr_shape: null shape_ptr");
}

uint8_t lang_bc_bytes_at(const uint8_t* data, uint64_t len, uint64_t idx) {
    if (idx >= len) {
        pure_out_of_range("intrinsics.bytes_at: out of range");
    }
    return data[idx];
}

void lang_bc_shape_field_of(const void* base_ptr, uint64_t sym, void* out_ptr) {
    *static_cast<PointerLayout*>(out_ptr) =
        shape_field_of(*static_cast<const PointerLayout*>(base_ptr), sym);
}

void lang_bc_make_shape_ptr(uint64_t shape_addr, uint64_t shape_meta_addr, void* out_ptr) {
    make_shape_ptr_checked(shape_addr, shape_meta_addr, out_ptr, "#shape: value has null shape");
}

} // extern "C"
