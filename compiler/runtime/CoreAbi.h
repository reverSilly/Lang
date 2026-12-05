#pragma once

#include <stddef.h>
#include <stdint.h>
#include <type_traits>

// Freestanding POD ABI layouts shared across Interpreter, LLVM AOT, PureOps.bc, and .rodata (RFC-005).
// Zero STL container / exception / Arena dependencies — safe to compile with -fno-exceptions -fno-rtti.

namespace reverSilly::Lang::Runtime {

using SymbolId = uint64_t;

enum class SlotState : uint8_t {
    Uninitialized = 0,
    Live = 1,
};

// Transparent 24-byte Pointer layout.
// Fields: { addr: 8B/8, shape_ptr: 8B/8, mutability: 1B/1, __ptr_tag: {} }
struct alignas(8) PointerLayout {
    uint64_t addr = 0;
    uint64_t shape_ptr = 0;
    uint8_t mutability = 0; // 0 = immutable, 1 = mutable
    uint8_t pad[7] = {0, 0, 0, 0, 0, 0, 0};

    bool is_null() const noexcept { return addr == 0 && shape_ptr == 0; }
};

static_assert(sizeof(PointerLayout) == 24, "PointerLayout must be 24 bytes");
static_assert(alignof(PointerLayout) == 8, "PointerLayout must be 8-byte aligned");

// Unified transparent 40-byte FieldEntry layout serving BOTH closed Shapes and open ConstructingFrames:
//   @0   sym:   Symbol  (8B)  — 0 = unbound anonymous slot (open frames only)
//   @8   state: u8      (1B)  — 0 = Uninitialized, 1 = Live (closed fields always 1 = Live)
//   @9   pad:   7B
//   @16  ptr:   Pointer (24B) — relative fat-pointer { offset, sub_shape_ptr, mutability }
struct alignas(8) FieldEntry {
    SymbolId sym = 0;
    uint8_t state = static_cast<uint8_t>(SlotState::Live);
    uint8_t pad[7] = {0, 0, 0, 0, 0, 0, 0};
    PointerLayout rel_ptr;

    uint64_t offset() const noexcept { return rel_ptr.addr; }
    uint64_t sub_shape_addr() const noexcept { return rel_ptr.shape_ptr; }
    uint8_t mutability() const noexcept { return rel_ptr.mutability; }
    SlotState slot_state() const noexcept { return static_cast<SlotState>(state); }
    bool is_bound() const noexcept { return sym != 0; }
};

static_assert(sizeof(FieldEntry) == 40, "FieldEntry must be 40 bytes");
static_assert(alignof(FieldEntry) == 8, "FieldEntry must be 8-byte aligned");
static_assert(offsetof(FieldEntry, sym) == 0, "FieldEntry::sym must be at offset 0");
static_assert(offsetof(FieldEntry, state) == 8, "FieldEntry::state must be at offset 8");
static_assert(offsetof(FieldEntry, rel_ptr) == 16, "FieldEntry::rel_ptr must be at offset 16");

// Inlined 24-byte layout embedded inside ShapeLayout.fields.
struct alignas(8) FieldMapInline {
    static constexpr uint32_t kEmptyBucket = 0xFFFFFFFFu;
    static constexpr uint32_t kLinearThreshold = 8;

    uint64_t entries_ptr = 0;
    uint32_t count = 0;
    uint32_t bucket_mask = 0;
    uint64_t buckets_ptr = 0;

    static constexpr uint32_t bucket_index(SymbolId sym, uint32_t mask) noexcept {
        return static_cast<uint32_t>(sym ^ (sym >> 32)) & mask;
    }

    static constexpr uint32_t next_pow2(uint32_t n) noexcept {
        uint32_t p = 1;
        while (p < n) p <<= 1;
        return p;
    }

    bool is_empty() const noexcept { return count == 0; }

    const FieldEntry* entries_begin() const noexcept {
        return reinterpret_cast<const FieldEntry*>(entries_ptr);
    }

    PointerLayout get(SymbolId sym) const noexcept {
        const FieldEntry* fe = find(sym);
        return fe ? fe->rel_ptr : PointerLayout{};
    }

    const FieldEntry* find(SymbolId sym) const noexcept {
        if (count == 0 || sym == 0 || entries_ptr == 0) {
            return nullptr;
        }
        const FieldEntry* arr = entries_begin();
        if (buckets_ptr == 0) {
            for (uint32_t i = 0; i < count; ++i) {
                if (arr[i].sym == sym) {
                    return &arr[i];
                }
            }
            return nullptr;
        }
        const auto* buckets = reinterpret_cast<const uint32_t*>(buckets_ptr);
        uint32_t slot = bucket_index(sym, bucket_mask);
        while (true) {
            uint32_t idx = buckets[slot];
            if (idx == kEmptyBucket) return nullptr;
            if (arr[idx].sym == sym) {
                return &arr[idx];
            }
            slot = (slot + 1) & bucket_mask;
        }
    }

    // Host-only bounds-checked accessor (implemented in FieldMap.cpp).
    const FieldEntry& at(uint32_t idx) const;
};

static_assert(sizeof(FieldMapInline) == 24, "FieldMapInline must be 24 bytes");
static_assert(alignof(FieldMapInline) == 8, "FieldMapInline must be 8-byte aligned");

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

} // namespace reverSilly::Lang::Runtime
