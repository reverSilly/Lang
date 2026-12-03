#include "PureOps.h"
#include "Shape.h"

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

extern "C" {

uint8_t lang_bc_eq_bytes(const uint8_t* a, const uint8_t* b, uint64_t len) {
    for (uint64_t i = 0; i < len; ++i) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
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
    const FieldEntry* fe = static_cast<const FieldMapInline*>(fm)->find(sym);
    *static_cast<PointerLayout*>(out_ptr) = fe ? fe->rel_ptr : PointerLayout{};
}

void lang_bc_field_map_at(const void* fm, uint64_t idx, void* out_entry) {
    const auto* m = static_cast<const FieldMapInline*>(fm);
    if (idx >= static_cast<uint64_t>(m->count)) {
        pure_out_of_range("FieldMapInline::at: index out of range");
    }
    *static_cast<FieldEntry*>(out_entry) = m->entries_begin()[idx];
}

void lang_bc_field_map_ptr_shape(const void* ptr, uint64_t shape_meta_addr, void* out_ptr) {
    const auto* p = static_cast<const PointerLayout*>(ptr);
    if (p->shape_ptr == 0) {
        pure_trap("field_map.ptr_shape: null shape_ptr");
    }
    *static_cast<PointerLayout*>(out_ptr) = PointerLayout{p->shape_ptr, shape_meta_addr, 0};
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

} // extern "C"
