#pragma once

#include "Shape.h"
#include "../utility/SymbolPool.h"
#include "../utility/VirtualStack.h"

#include <coroutine>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace reverSilly::Lang::Runtime {

// Compact 32-byte POD slot descriptor stored inside a dynamic FrameDesc (ADR-0004 Decision 3).
// All slot payload bytes live on Coroutine::frame_stack (zero per-slot heap allocation).
struct SlotMeta {
    uint64_t addr = 0;
    uint64_t shape_addr = 0;
    SymbolId sym = 0; // 0 if unbound
    uint8_t mutability = 0;
    SlotState state = SlotState::Uninitialized;

    bool is_bound() const noexcept { return sym != 0; }
    PointerLayout pointer() const noexcept { return PointerLayout{addr, shape_addr, mutability}; }
};

static_assert(sizeof(SlotMeta) == 32, "SlotMeta must be 32 bytes");

// Unified open frame descriptor backed by Coroutine::frame_stack (ADR-0004 Decision 3).
struct FrameDesc {
    static constexpr size_t kLinearThreshold = 8;

    // Shared header (used by both dynamic frames and PR 3 static frames)
    uint8_t* base_ptr = nullptr;
    uint8_t* saved_sp = nullptr;
    FrameDesc* parent = nullptr;
    FrameDesc* active_child = nullptr;
    const ShapeLayout* static_open_shape = nullptr;
    bool is_static = false;

    // Dynamic frame metadata (!is_static)
    Utility::VirtualStack* frame_stack = nullptr;
    std::vector<SlotMeta> slots;
    std::unordered_map<uint64_t, size_t> addr_to_idx;
    std::unordered_map<SymbolId, size_t> sym_to_idx;
    std::vector<SymbolId> bind_order;

    // Lazily synchronized ShapeLayout describing this open frame (size=0 indicates open frame)
    ShapeLayout live_shape{};
    std::vector<FieldEntry> live_entries_;
    std::vector<uint32_t> live_buckets_;
    bool use_maps_ = false;
    bool shape_dirty_ = true;
    bool has_exposed_ptr_ = false;

    uint64_t frame_addr() const noexcept { return reinterpret_cast<uint64_t>(base_ptr); }
    const ShapeLayout& ensure_live_shape();
    PointerLayout frame_pointer();

    void sync_live_shape();
    void mark_shape_dirty();
    PointerLayout allocate(uint64_t shape_addr, bool is_mut);
    PointerLayout allocate_val(uint64_t shape_addr, std::span<const uint8_t> bytes, bool is_mut);
    bool bind(SymbolId sym, const PointerLayout& ptr);
    PointerLayout field(SymbolId sym) const noexcept;
    SlotMeta* find_direct_slot(uint64_t addr) noexcept;
    const SlotMeta* find_direct_slot(uint64_t addr) const noexcept;
    void mark_slot_live(uint64_t addr);
    void touch(const PointerLayout& ptr);
    void drop_in_chain(const PointerLayout& ptr);
    PointerLayout close_into(FrameDesc& dst_frame, ShapeArena& shapes, bool is_mut) const;

private:
    void promote_to_maps();
    void rebuild_maps();
    void on_slot_appended();
    void on_slot_mutated(size_t idx);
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

    uint64_t self_handle = 0;
    uint64_t caller_handle = 0;
    CoroutineState state = CoroutineState::Suspended;
    uint64_t proto_addr = 0;
    std::coroutine_handle<> resume_handle{};
    std::coroutine_handle<> root_handle{};
    std::deque<FrameDesc> frames;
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
    void pop_frame();
    PointerLayout close_current_frame(ShapeArena& shapes, bool is_mut);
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
        return (static_cast<uint64_t>(gen) << 32) | static_cast<uint64_t>(idx);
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
