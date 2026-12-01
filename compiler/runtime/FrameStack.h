#pragma once

#include "Shape.h"
#include "../utility/SymbolPool.h"

#include <coroutine>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace reverSilly::Lang::Runtime {

struct ConstructingFrame;

// Pure byte-level linear temporary value stack owned by Coroutine and backed by std::vector<uint8_t>.
// Values reference bytes via relative byte offset from `base`, remaining valid across reallocations.
struct ScratchStack {
    uint8_t* base = nullptr;   // Offset 0: mirrors buf.data() for direct native addressing.
    std::vector<uint8_t> buf;

    uint64_t mark() const noexcept { return static_cast<uint64_t>(buf.size()); }

    void reset(uint64_t m) noexcept {
        if (m < buf.size()) {
            buf.resize(static_cast<size_t>(m));
            base = buf.data();
        }
    }

    uint64_t alloc(uint64_t size, uint64_t align) {
        const size_t a = (align == 0) ? 1 : static_cast<size_t>(align);
        const size_t cur = buf.size();
        const size_t off = (cur + a - 1) & ~(a - 1);
        buf.resize(off + static_cast<size_t>(size));
        base = buf.data();
        return static_cast<uint64_t>(off);
    }

    uint64_t push(const void* src, uint64_t size, uint64_t align) {
        const uint64_t off = alloc(size, align);
        if (size > 0 && src != nullptr) {
            std::memcpy(base + off, src, static_cast<size_t>(size));
        }
        return off;
    }

    uint64_t commit(uint64_t m, uint64_t offset, uint64_t size, uint64_t align) {
        if (size == 0) {
            reset(m);
            return 0;
        }
        if (offset < m) {
            reset(m);
            return offset;
        }
        const size_t a = (align == 0) ? 1 : static_cast<size_t>(align);
        const size_t dst = (static_cast<size_t>(m) + a - 1) & ~(a - 1);
        if (dst != static_cast<size_t>(offset)) {
            std::memmove(base + dst, base + offset, static_cast<size_t>(size));
        }
        buf.resize(dst + static_cast<size_t>(size));
        base = buf.data();
        return static_cast<uint64_t>(dst);
    }

    void clear() noexcept {
        buf.clear();
        base = buf.data();
    }
};

struct FrameSlot {
    ConstructingFrame* owner = nullptr;
    uint64_t shape_addr = 0;
    uint8_t mutability = 0;
    SlotState state = SlotState::Uninitialized;
    bool is_bound = false;
    SymbolId bound_sym = 0;
    std::vector<uint8_t> storage;

    uint64_t data_addr() const noexcept;
    PointerLayout pointer() const noexcept;
};

// Active constructing block frame whose live_shape is a standard 40B ShapeLayout.
struct ConstructingFrame {
    ConstructingFrame* parent = nullptr;
    ConstructingFrame* active_child = nullptr;
    std::vector<std::unique_ptr<FrameSlot>> slots;
    std::unordered_map<uint64_t, FrameSlot*> addr_to_slot;
    std::unordered_map<SymbolId, FrameSlot*> sym_to_slot;
    std::vector<SymbolId> bind_order;

    // Live unified ShapeLayout describing this open frame (size=0 indicates open frame)
    ShapeLayout live_shape{};
    std::vector<FieldEntry> live_entries_;
    std::vector<uint32_t> live_buckets_;

    uint64_t frame_addr() const noexcept { return reinterpret_cast<uint64_t>(this); }
    PointerLayout frame_pointer() const noexcept;

    void sync_live_shape();
    FrameSlot* allocate(uint64_t shape_addr, bool is_mut);
    FrameSlot* allocate_val(uint64_t shape_addr, std::span<const uint8_t> bytes, bool is_mut);
    bool bind(SymbolId sym, const PointerLayout& ptr);
    PointerLayout field(SymbolId sym) const noexcept;
    FrameSlot* find_direct_slot(uint64_t addr) const noexcept;
    void touch(const PointerLayout& ptr);
    void drop_in_chain(const PointerLayout& ptr);
    FrameSlot* close_into(ConstructingFrame& dst_frame, ShapeArena& shapes, bool is_mut) const;
};

enum class CoroutineState : uint8_t {
    Suspended,
    Running,
    Dead,
};

struct Coroutine {
    uint64_t self_handle = 0;
    uint64_t caller_handle = 0;
    CoroutineState state = CoroutineState::Suspended;
    uint64_t proto_addr = 0;
    std::coroutine_handle<> resume_handle{};
    std::coroutine_handle<> root_handle{};
    std::vector<std::unique_ptr<ConstructingFrame>> frames;
    std::unique_ptr<FrameSlot> in_slot;
    ScratchStack scratch;

    ~Coroutine();

    void release_resources() noexcept;
    ConstructingFrame* root_frame() noexcept;
    ConstructingFrame* current_frame() noexcept;
    ConstructingFrame* push_frame();
    void pop_frame();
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
    Coroutine* create();
    Coroutine* resolve(uint64_t handle) const noexcept;
    ConstructingFrame* find_open_frame(const PointerLayout& ptr) const noexcept;
    bool destroy(uint64_t handle);
    size_t live_count() const noexcept { return slots_.size() - free_list_.size(); }
};

} // namespace reverSilly::Lang::Runtime
