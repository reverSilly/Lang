#pragma once

#include "Shape.h"
#include "../utility/SymbolPool.h"
#include "../utility/VirtualStack.h"

#include <algorithm>
#include <coroutine>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace reverSilly::Lang::Runtime {

// Pure open-frame shape & slot state machine (decoupled from memory allocation).
// Embeds ShapeLayout by value; Rule-of-5 copy/move keeps open_shape.fields views valid.
struct DynamicFrameData {
    ShapeLayout open_shape{};
    std::vector<FieldEntry> entries;
    std::vector<uint32_t> buckets;
    std::vector<std::pair<uint64_t, size_t>> offset_to_idx; // sorted by offset for cache-friendly lookup & cheap copy
    std::vector<std::pair<uint64_t, uint64_t>> alloc_order; // monotonic (offset, end) stack for O(1) amortized Tail-Reclaim
    uint64_t peak_size = 0;
    uint64_t fields_hash_sum = 0;
    uint64_t fields_hash_xor = 0;
    uint32_t bound_count = 0;
    bool has_active_child = false;
    mutable uint64_t cached_open_shape_addr = 0;
    mutable const ShapeArena* cached_open_shape_arena = nullptr;

    std::optional<size_t> find_offset_idx(uint64_t offset) const noexcept {
        auto it = std::lower_bound(
            offset_to_idx.begin(), offset_to_idx.end(), offset,
            [](const auto& p, uint64_t off) { return p.first < off; });
        if (it == offset_to_idx.end() || it->first != offset) return std::nullopt;
        return it->second;
    }
    void set_offset_idx(uint64_t offset, size_t idx) {
        if (offset_to_idx.empty() || offset_to_idx.back().first < offset) {
            offset_to_idx.emplace_back(offset, idx);
            return;
        }
        auto it = std::lower_bound(
            offset_to_idx.begin(), offset_to_idx.end(), offset,
            [](const auto& p, uint64_t off) { return p.first < off; });
        if (it != offset_to_idx.end() && it->first == offset) it->second = idx;
        else offset_to_idx.emplace(it, offset, idx);
    }
    bool erase_offset_idx(uint64_t offset) {
        if (!offset_to_idx.empty() && offset_to_idx.back().first == offset) {
            offset_to_idx.pop_back();
            return true;
        }
        auto it = std::lower_bound(
            offset_to_idx.begin(), offset_to_idx.end(), offset,
            [](const auto& p, uint64_t off) { return p.first < off; });
        if (it == offset_to_idx.end() || it->first != offset) return false;
        offset_to_idx.erase(it);
        return true;
    }
};

struct DynamicFrame : DynamicFrameData {
    struct ClosedLayout {
        const ShapeLayout* shape = nullptr;
        std::vector<uint64_t> src_offsets;
    };

    DynamicFrame() = default;
    ~DynamicFrame() = default;
    DynamicFrame(const DynamicFrame& o) : DynamicFrameData(o) { rebind_views(); }
    DynamicFrame& operator=(const DynamicFrame& o) { if (this != &o) { DynamicFrameData::operator=(o); rebind_views(); } return *this; }
    DynamicFrame(DynamicFrame&& o) noexcept : DynamicFrameData(std::move(o)) { rebind_views(); o.open_shape.fields = {}; o.fields_hash_sum = 0; o.fields_hash_xor = 0; o.bound_count = 0; o.has_active_child = false; o.invalidate_open_shape_cache(); }
    DynamicFrame& operator=(DynamicFrame&& o) noexcept { if (this != &o) { DynamicFrameData::operator=(std::move(o)); rebind_views(); o.open_shape.fields = {}; o.fields_hash_sum = 0; o.fields_hash_xor = 0; o.bound_count = 0; o.has_active_child = false; o.invalidate_open_shape_cache(); } return *this; }

    void hash_add_entry(const FieldEntry& e) noexcept {
        const uint64_t eh = ShapeLayoutHash::hash_field(e);
        fields_hash_sum += eh;
        fields_hash_xor ^= eh;
    }
    void hash_remove_entry(const FieldEntry& e) noexcept {
        const uint64_t eh = ShapeLayoutHash::hash_field(e);
        fields_hash_sum -= eh;
        fields_hash_xor ^= eh;
    }
    void reset() noexcept {
        open_shape = ShapeLayout{};
        open_shape.align = 1;
        entries.clear();
        buckets.clear();
        offset_to_idx.clear();
        alloc_order.clear();
        peak_size = 0;
        fields_hash_sum = 0;
        fields_hash_xor = 0;
        bound_count = 0;
        has_active_child = false;
        cached_open_shape_addr = 0;
        cached_open_shape_arena = nullptr;
    }

    void rebind_views() noexcept;
    void rebuild_fields();
    void sync_fields_on_append();
    void sync_fields_on_pop_tail();

    // Appends a slot at an already-determined frame-relative offset and updates open_shape.size/align.
    const FieldEntry& append_slot(
        uint64_t offset,
        uint64_t shape_addr,
        uint64_t alloc_align,
        uint64_t new_size,
        SlotState state,
        bool is_mut);

    bool bind(SymbolId sym, uint64_t offset, uint64_t expected_shape_addr);
    const FieldEntry* field(SymbolId sym) const noexcept { return open_shape.fields.find(sym); }
    FieldEntry* find_direct_slot(uint64_t offset) noexcept;
    const FieldEntry* find_direct_slot(uint64_t offset) const noexcept;
    void mark_slot_live(uint64_t offset) noexcept;
    void touch(uint64_t offset, uint64_t expected_shape_addr);
    bool drop_direct(uint64_t offset, uint64_t expected_shape_addr);

    void invalidate_open_shape_cache() const noexcept { cached_open_shape_addr = 0; }
    uint64_t intern_open_shape(ShapeArena& shapes) const {
        if (cached_open_shape_addr != 0 && cached_open_shape_arena == &shapes) {
            return cached_open_shape_addr;
        }
        const size_t h = ShapeLayoutHash::combine_layout_hash(
            open_shape.size, open_shape.align, open_shape.fields.count,
            fields_hash_sum, fields_hash_xor);
        cached_open_shape_addr = shapes.intern_shape(open_shape, h);
        cached_open_shape_arena = &shapes;
        return cached_open_shape_addr;
    }
    ClosedLayout intern_closed_shape(ShapeArena& shapes) const;
};

// Unified open frame descriptor backed by Coroutine::frame_stack (ADR-0004 Decision 3).
// Static frames store only {base_ptr, saved_sp, const ShapeLayout*} (32B, zero heap allocations).
struct FrameDesc {
    uint8_t* base_ptr = nullptr;
    uint8_t* saved_sp = nullptr;
    Utility::VirtualStack* frame_stack = nullptr;
    std::variant<const ShapeLayout*, std::unique_ptr<DynamicFrame>> meta;

    DynamicFrame* dynamic() noexcept {
        auto* p = std::get_if<std::unique_ptr<DynamicFrame>>(&meta);
        return p ? p->get() : nullptr;
    }

    const DynamicFrame* dynamic() const noexcept {
        const auto* p = std::get_if<std::unique_ptr<DynamicFrame>>(&meta);
        return p ? p->get() : nullptr;
    }

    uint64_t frame_addr() const noexcept { return reinterpret_cast<uint64_t>(base_ptr); }
    uint64_t open_shape() const noexcept;
    // Returns an immutable read-only #this fat-pointer (interns dynamic open_shape on demand).
    PointerLayout frame_pointer(ShapeArena& shapes) const;

    PointerLayout allocate(uint64_t shape_addr, bool is_mut);
    PointerLayout allocate_val(uint64_t shape_addr, std::span<const uint8_t> bytes, bool is_mut);
    // Registers a slot already placed on frame_stack (handles is_mut, open-frame ZST +1, and open_shape.size).
    PointerLayout register_live_slot(uint8_t* mem, uint64_t shape_addr, bool is_mut);
    bool bind(SymbolId sym, const PointerLayout& ptr);
    PointerLayout field(SymbolId sym) const noexcept;
    FieldEntry* find_direct_slot(uint64_t addr) noexcept;
    void mark_slot_live(uint64_t addr);
    void touch(const PointerLayout& ptr);
    bool drop_direct(const PointerLayout& ptr);

    void push_child_entry(uint64_t child_delta, uint64_t child_shape_addr);
    void pop_child_entry();

private:
    DynamicFrame& require_dynamic(const char* op);
    PointerLayout entry_pointer(const FieldEntry& fe) const noexcept {
        return PointerLayout{frame_addr() + fe.offset(), fe.sub_shape_addr(), fe.mutability()};
    }
};

enum class CoroutineState : uint8_t {
    Suspended,
    Running,
    Dead,
};

struct Coroutine {
    struct InSlot {
        uint64_t shape_addr = 0;
        std::vector<uint8_t> storage;
        bool valid = false;

        PointerLayout pointer() const noexcept {
            if (!valid) return PointerLayout{};
            uint64_t a = storage.empty()
                ? reinterpret_cast<uint64_t>(&storage)
                : reinterpret_cast<uint64_t>(storage.data());
            return PointerLayout{a, shape_addr, 0};
        }
    };

    struct FoundSlot {
        FrameDesc* frame = nullptr;
        FieldEntry* entry = nullptr;
    };

    static constexpr size_t kMaxPooledDynamicFrames = 32;
    static constexpr size_t kMaxPooledFrameSlots = 64;

    uint64_t self_handle = 0;
    uint64_t caller_handle = 0;
    CoroutineState state = CoroutineState::Suspended;
    std::coroutine_handle<> resume_handle{};
    std::coroutine_handle<> root_handle{};
    std::vector<FrameDesc> frames;
    std::vector<std::unique_ptr<DynamicFrame>> free_dynamic_frames;
    InSlot in_slot;
    Utility::VirtualStack frame_stack;
    Utility::VirtualStack scratch_stack;

    explicit Coroutine(
        size_t frame_reserve = Utility::VirtualStack::kDefaultReserveBytes,
        size_t scratch_reserve = Utility::VirtualStack::kDefaultReserveBytes)
        : frame_stack(frame_reserve), scratch_stack(scratch_reserve) {}
    ~Coroutine();

    void release_resources() noexcept;
    FrameDesc* root_frame() noexcept;
    FrameDesc* current_frame() noexcept;
    FrameDesc* push_frame();
    uint8_t* push_static_frame(uint64_t body_size, uint64_t align, const ShapeLayout* open_shape);
    void pop_frame();

    // Unified dst_ptr frame return protocol (RFC-002):
    // Returns Value{actual_shape_addr, aligned_dst}; does not handle is_mut or ZST +1.
    Value finish_frame_break(const Value& break_val, uint8_t* dst_ptr);
    Value finish_frame_close(ShapeArena& shapes, uint8_t* dst_ptr);
    Value finish_static_frame_close(
        const ShapeLayout* closed_shape,
        std::span<const uint64_t> src_offsets,
        uint8_t* dst_ptr);

    PointerLayout close_current_frame(ShapeArena& shapes, bool is_mut);
    PointerLayout root_frame_pointer(ShapeArena& shapes) const;
    FoundSlot find_slot_in_chain(uint64_t addr) noexcept;
    void drop_in_chain(const PointerLayout& ptr);
    void set_in_value(uint64_t shape_addr, std::span<const uint8_t> bytes);
    PointerLayout in_pointer() const noexcept;
};

class CoroutinePool {
private:
    struct Slot {
        uint32_t generation = 1;
        std::unique_ptr<Coroutine> coro;
    };

    std::vector<Slot> slots_;
    std::vector<uint32_t> free_list_;

    static uint64_t encode(uint32_t idx, uint32_t gen) noexcept {
        return (static_cast<uint64_t>(gen) << 32) | static_cast<uint32_t>(idx);
    }
    Slot* resolve_slot(uint64_t handle, uint32_t* out_idx = nullptr) const noexcept;

public:
    Coroutine* create(
        size_t frame_reserve = Utility::VirtualStack::kDefaultReserveBytes,
        size_t scratch_reserve = Utility::VirtualStack::kDefaultReserveBytes);
    Coroutine* resolve(uint64_t handle) const noexcept;
    bool destroy(uint64_t handle);
    size_t live_count() const noexcept { return slots_.size() - free_list_.size(); }
};

// SSOT slot access rules shared by Runtime::RuntimeContext and Opt::AstConstProp (RFC-010 §3.2).
// `hits_slot_head` is true iff the target address equals the slot's start address (byte offset == 0).
inline bool slot_deref_allowed(bool hits_slot_head, SlotState state) noexcept {
    return !hits_slot_head || state == SlotState::Live;
}

inline bool slot_write_allowed(bool hits_slot_head, SlotState state,
                               bool ptr_mut, bool slot_mut) noexcept {
    if (hits_slot_head) {
        return state == SlotState::Uninitialized || (ptr_mut && slot_mut);
    }
    return ptr_mut;
}

} // namespace reverSilly::Lang::Runtime
