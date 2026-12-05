#pragma once

#include "FieldMap.h"

#include <stdint.h>

#if !defined(LANG_PURE_OPS_BITCODE)
#include "../utility/SymbolPool.h"

#include <cstring>
#include <memory>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#endif

namespace reverSilly::Lang::Runtime {

// Unified transparent 40-byte Shape layout serving BOTH closed Shapes and open ConstructingFrames.
// Fields: { size: 8B/8, align: 8B/8, fields: FieldMapInline (24B/8), __shape_tag: {} }
struct alignas(8) ShapeLayout {
    uint64_t size = 0;
    uint64_t align = 1;
    FieldMapInline fields;

    bool is_leaf() const noexcept { return fields.is_empty(); }
};

static_assert(sizeof(ShapeLayout) == 40, "ShapeLayout must be 40 bytes");
static_assert(alignof(ShapeLayout) == 8, "ShapeLayout must be 8-byte aligned");

// Unified single-path #field(ptr, sym): works identically on open frames, closed objects, and addr=0 z_ptr.
inline PointerLayout shape_field_of(const PointerLayout& ptr, SymbolId sym) noexcept {
    if (ptr.shape_ptr == 0) {
        return PointerLayout{};
    }
    const auto* s = reinterpret_cast<const ShapeLayout*>(ptr.shape_ptr);
    const FieldEntry* fe = s->fields.find(sym);
    if (!fe) {
        return PointerLayout{};
    }
    uint8_t eff_mut = (ptr.mutability && fe->mutability()) ? 1 : 0;
    return PointerLayout{ptr.addr + fe->offset(), fe->sub_shape_addr(), eff_mut};
}

#if !defined(LANG_PURE_OPS_BITCODE)

// Transparent 16-byte runtime value shared by C++ Evaluator and LLVM AOT (ADR-0004).
// `ptr` points directly to value bytes (scratch_stack, .rodata, frame storage, etc.).
struct Value {
    uint64_t shape_addr = 0;
    uint8_t* ptr = nullptr;

    const ShapeLayout* shape() const noexcept {
        return reinterpret_cast<const ShapeLayout*>(shape_addr);
    }
};

static_assert(sizeof(Value) == 16, "Runtime::Value must be 16 bytes");
static_assert(std::is_trivially_copyable_v<Value>, "Runtime::Value must be trivially copyable");
static_assert(std::is_standard_layout_v<Value>, "Runtime::Value must be standard layout");

struct ShapeKey {
    uint64_t size = 0;
    uint64_t align = 1;
    std::vector<FieldEntry> entries;

    bool operator==(const ShapeKey& o) const noexcept;
};

struct ShapeKeyHash {
    size_t operator()(const ShapeKey& k) const noexcept;
};

uint64_t align_up(uint64_t value, uint64_t alignment) noexcept;

class ShapeArena {
private:
    std::vector<std::unique_ptr<ShapeLayout>> shapes_;
    std::unordered_map<ShapeKey, uint64_t, ShapeKeyHash> intern_table_;
    std::unordered_set<uint64_t> owned_addrs_;

    void bootstrap(SymbolPool& syms);

public:
    FieldMapArena field_maps;

    // Bootstrapped leaf Shapes (pointing to static .rodata globals)
    uint64_t unit_shape = 0;  // 0B / align 1
    uint64_t raw1_shape = 0;  // 1B / align 1
    uint64_t raw2_shape = 0;  // 2B / align 2
    uint64_t raw4_shape = 0;  // 4B / align 4
    uint64_t raw8_shape = 0;  // 8B / align 8

    // Bootstrapped builtin transparent Shapes (pointing to static .rodata globals)
    uint64_t field_map_shape = 0;   // 24B/8
    uint64_t shape_meta = 0;        // 40B/8
    uint64_t symbol_shape = 0;      // 8B/8
    uint64_t pointer_shape = 0;     // 24B/8
    uint64_t field_entry_shape = 0; // { sym: Symbol @0, state: 1B @8, ptr: Pointer @16 } (40B/8)
    uint64_t prototype_shape = 0;   // 8B/8
    uint64_t handle_shape = 0;      // 8B/8

    struct FieldSpec {
        SymbolId sym;
        uint64_t sub_shape_addr;
        uint8_t mutability;
    };

    explicit ShapeArena(SymbolPool& syms);

    // Non-owning registration of a static .rodata ShapeLayout into intern_table_ & owned_addrs_.
    uint64_t register_static_shape(const ShapeLayout* layout);

    uint64_t intern_leaf(uint64_t size, uint64_t align);
    uint64_t intern_struct(const std::vector<FieldEntry>& entries, uint64_t size, uint64_t align);
    uint64_t intern_struct_auto(const std::vector<FieldSpec>& specs);

    PointerLayout field_of(const PointerLayout& ptr, SymbolId sym) const noexcept {
        return shape_field_of(ptr, sym);
    }

    bool owns(uint64_t addr) const noexcept { return owned_addrs_.contains(addr); }
    bool is_valid_shape_ptr(const PointerLayout& p) const noexcept {
        return p.shape_ptr == shape_meta && p.addr != 0 && owns(p.addr);
    }
};

#endif // !defined(LANG_PURE_OPS_BITCODE)

} // namespace reverSilly::Lang::Runtime

#if !defined(LANG_PURE_OPS_BITCODE)
extern "C" {

// 12 static builtin ShapeLayout objects owned by liblang_runtime (ADR-0003 Decision 2).
// LLVM modules declare these as `available_externally constant` and resolve to these symbols at link time.
extern const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_unit;
extern const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_raw1;
extern const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_raw2;
extern const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_raw4;
extern const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_raw8;
extern const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_field_map;
extern const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_meta;
extern const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_symbol;
extern const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_pointer;
extern const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_field_entry;
extern const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_prototype;
extern const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_handle;

} // extern "C"
#endif
