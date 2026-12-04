#pragma once

#include "Shape.h"
#include "../utility/SymbolPool.h"
#include "../utility/VirtualStack.h"

#include <coroutine>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace reverSilly::Lang::Runtime {

// Dynamic-frame-only metadata owned via std::unique_ptr inside FrameDesc::meta.
// Embeds ShapeLayout by value so its address remains stable across Coroutine::frames reallocations.
struct DynamicFrame {
    Utility::VirtualStack* frame_stack = nullptr;
    ShapeLayout open_shape{};
    std::vector<FieldEntry> entries;
    std::vector<uint32_t> buckets;
    std::unordered_map<uint64_t, size_t> addr_to_idx;
    uint32_t bound_count = 0;
    bool has_active_child = false;
};

// Unified open frame descriptor backed by Coroutine::frame_stack (ADR-0004 Decision 3).
// Static frames store only {base_ptr, saved_sp, const ShapeLayout*} (32B, zero heap allocations).
struct FrameDesc {
    uint8_t* base_ptr = nullptr;
    uint8_t* saved_sp = nullptr;
    std::variant<const ShapeLayout*, std::unique_ptr<DynamicFrame>> meta;

    bool is_static() const noexcept {
        return std::holds_alternative<const ShapeLayout*>(meta);
    }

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
    PointerLayout frame_pointer() const noexcept;

    PointerLayout allocate(uint64_t shape_addr, bool is_mut);
    PointerLayout allocate_val(uint64_t shape_addr, std::span<const uint8_t> bytes, bool is_mut);
    // Registers a slot already placed on frame_stack (handles is_mut, open-frame ZST +1, and open_shape.size).
    PointerLayout register_live_slot(uint8_t* mem, uint64_t shape_addr, bool is_mut);
    bool bind(SymbolId sym, const PointerLayout& ptr);
    PointerLayout field(SymbolId sym) const noexcept;
    FieldEntry* find_direct_slot(uint64_t addr) noexcept;
    const FieldEntry* find_direct_slot(uint64_t addr) const noexcept;
    void mark_slot_live(uint64_t addr);
    void touch(const PointerLayout& ptr);
    bool drop_direct(const PointerLayout& ptr);
    PointerLayout close_into(
        FrameDesc& dst_frame,
        ShapeArena& shapes,
        Utility::VirtualStack& scratch,
        bool is_mut) const;

    void push_child_entry(uint64_t child_delta, uint64_t child_shape_addr);
    void pop_child_entry();

private:
    DynamicFrame& require_dynamic(const char* op);
    PointerLayout entry_pointer(const FieldEntry& fe) const noexcept {
        return PointerLayout{frame_addr() + fe.offset(), fe.sub_shape_addr(), fe.mutability()};
    }
    static void rebuild_fields(DynamicFrame& d);
    static void sync_fields_on_append(DynamicFrame& d);
    static void sync_fields_on_pop_tail(DynamicFrame& d);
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

    uint64_t self_handle = 0;
    uint64_t caller_handle = 0;
    CoroutineState state = CoroutineState::Suspended;
    uint64_t proto_addr = 0;
    std::coroutine_handle<> resume_handle{};
    std::coroutine_handle<> root_handle{};
    std::vector<FrameDesc> frames;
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
    PointerLayout root_frame_pointer() const noexcept;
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

public:
    Coroutine* create(
        size_t frame_reserve = Utility::VirtualStack::kDefaultReserveBytes,
        size_t scratch_reserve = Utility::VirtualStack::kDefaultReserveBytes);
    Coroutine* resolve(uint64_t handle) const noexcept;
    bool destroy(uint64_t handle);
    size_t live_count() const noexcept { return slots_.size() - free_list_.size(); }
};

} // namespace reverSilly::Lang::Runtime
