#pragma once

#include "CoreAbi.h"
#include "FieldMap.h"
#include "../utility/SymbolPool.h"

#include <cstring>
#include <initializer_list>
#include <memory>
#include <span>
#include <stdexcept>
#include <unordered_set>
#include <vector>

namespace reverSilly::Lang::Runtime {

struct ShapeLayoutHash {
    using is_transparent = void;

    static size_t hash_layout(const ShapeLayout& sl) noexcept;
    size_t operator()(const ShapeLayout* sl) const noexcept { return hash_layout(*sl); }
    size_t operator()(const ShapeLayout& sl) const noexcept { return hash_layout(sl); }
};

struct ShapeLayoutEq {
    using is_transparent = void;

    static bool layout_eq(const ShapeLayout& a, const ShapeLayout& b) noexcept;
    bool operator()(const ShapeLayout* a, const ShapeLayout* b) const noexcept { return layout_eq(*a, *b); }
    bool operator()(const ShapeLayout* a, const ShapeLayout& b) const noexcept { return layout_eq(*a, b); }
    bool operator()(const ShapeLayout& a, const ShapeLayout* b) const noexcept { return layout_eq(a, *b); }
    bool operator()(const ShapeLayout& a, const ShapeLayout& b) const noexcept { return layout_eq(a, b); }
};

uint64_t align_up(uint64_t value, uint64_t alignment) noexcept;

class ShapeArena {
private:
    std::vector<std::unique_ptr<ShapeLayout>> shapes_;
    std::unordered_set<const ShapeLayout*, ShapeLayoutHash, ShapeLayoutEq> intern_table_;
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
    uint64_t proto_desc_shape = 0;  // 8B/8
    uint64_t handle_shape = 0;      // 8B/8

    struct FieldSpec {
        SymbolId sym;
        uint64_t sub_shape_addr;
        uint8_t mutability;
    };

    explicit ShapeArena(SymbolPool& syms);

    // Non-owning registration of a static .rodata ShapeLayout into intern_table_ & owned_addrs_.
    uint64_t register_static_shape(const ShapeLayout* layout);

    // Zero-copy order-independent interning directly from a ShapeLayout view.
    uint64_t intern_shape(const ShapeLayout& sl);
    uint64_t intern_leaf(uint64_t size, uint64_t align);
    uint64_t intern_struct(std::span<const FieldEntry> entries, uint64_t size, uint64_t align);
    uint64_t intern_struct(std::initializer_list<FieldEntry> entries, uint64_t size, uint64_t align) {
        return intern_struct(std::span<const FieldEntry>(entries.begin(), entries.size()), size, align);
    }
    uint64_t intern_struct_auto(const std::vector<FieldSpec>& specs);

    PointerLayout field_of(const PointerLayout& ptr, SymbolId sym) const noexcept {
        return shape_field_of(ptr, sym);
    }

    bool owns(uint64_t addr) const noexcept { return owned_addrs_.contains(addr); }
    bool is_valid_shape_ptr(const PointerLayout& p) const noexcept {
        return p.shape_ptr == shape_meta && p.addr != 0 && owns(p.addr);
    }
};

} // namespace reverSilly::Lang::Runtime

extern "C" {

// 13 static builtin ShapeLayout objects owned by liblang_runtime (ADR-0003 / RFC-007).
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
extern const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_proto_desc;
extern const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_handle;

} // extern "C"
