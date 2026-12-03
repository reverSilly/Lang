#pragma once

#include "FieldMap.h"
#include "FrameStack.h"
#include "Prototype.h"
#include "Shape.h"
#include "FfiDispatch.h"
#include "../utility/SymbolPool.h"

#include <concepts>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

namespace reverSilly::Lang::Runtime {

class RuntimeContext {
public:
    SymbolPool symbols;
    ShapeArena shapes;
    PrototypeArena prototypes;
    CoroutinePool coroutines;
    Coroutine* active_coro = nullptr;
    uint64_t pending_reclaim_coro = 0;
    FfiDispatchCache ffi_cache;

    RuntimeContext();
    ~RuntimeContext() = default;

    void flush_pending_reclaim();
    ConstructingFrame* current_frame() noexcept;

    ScratchStack& scratch() noexcept { return active_coro->scratch; }
    const ScratchStack& scratch() const noexcept { return active_coro->scratch; }

    // ScratchStack watermarks on active_coro
    uint64_t mark() const noexcept { return scratch().mark(); }
    void reset(uint64_t m) noexcept { scratch().reset(m); }
    Value commit(uint64_t m, Value val) {
        const ShapeLayout* sl = val.shape();
        const uint64_t sz = sl ? sl->size : 0;
        const uint64_t al = (sl && sl->align > 0) ? sl->align : 1;
        return Value{val.shape_addr, scratch().commit(m, val.offset, sz, al)};
    }

    // Transient view into `val`'s bytes on `active_coro->scratch` (invalidated by subsequent push/alloc/reset/commit).
    std::span<const uint8_t> bytes(Value val) const {
        const ShapeLayout* sl = val.shape();
        if (!sl || sl->size == 0) return {};
        return std::span<const uint8_t>(scratch().base + val.offset, sl->size);
    }

    template <typename T>
    T as(Value val) const {
        const ShapeLayout* sl = val.shape();
        if (!sl || sl->size != sizeof(T)) {
            throw std::runtime_error("RuntimeContext::as: byte size mismatch");
        }
        T out{};
        std::memcpy(&out, scratch().base + val.offset, sizeof(T));
        return out;
    }

    Value push(uint64_t shape_addr, std::span<const uint8_t> data) {
        const auto* sl = reinterpret_cast<const ShapeLayout*>(shape_addr);
        if (!sl || sl->size == 0) return Value{shape_addr, 0};
        if (data.size() != sl->size) {
            throw std::runtime_error("RuntimeContext::push: size mismatch");
        }
        return Value{shape_addr, scratch().push(data.data(), data.size(), sl->align)};
    }

    template <typename T>
        requires (std::is_trivially_copyable_v<T> && !std::convertible_to<T, std::span<const uint8_t>>)
    Value push(uint64_t shape_addr, const T& x) {
        return Value{shape_addr, scratch().push(&x, sizeof(T), alignof(T))};
    }

    FrameSlot* allocate_val(Value val, bool is_mut) {
        return current_frame()->allocate_val(val.shape_addr, bytes(val), is_mut);
    }

    Value make_unit() const noexcept { return Value{shapes.unit_shape, 0}; }
    Value make_symbol(SymbolId id);
    Value make_pointer(const PointerLayout& p);
    Value make_proto(uint64_t proto_addr);
    Value make_handle(uint64_t handle_val);

    // Pure RawBytes value of leaf Shape{ size = len, align = 1, fields = empty }.
    Value make_raw_bytes(std::string_view data);
    Value make_raw_bytes(const void* data, uint64_t len);

    // Shared runtime intrinsic helpers (used by both Evaluator and AotBridge).
    PointerLayout intern_shape(const ShapeLayout& sl);
    uint8_t symbol_byte_at(SymbolId sym, uint64_t idx) const;
    SymbolId symbol_intern_bytes(Value v);
    uint8_t bytes_at(Value v, uint64_t idx) const;
    Value bytes_slice(Value v, uint64_t start, uint64_t len);
    Value bytes_concat(Value lhs, Value rhs);

    // Unified single-path #field: zero open-frame special cases.
    PointerLayout field(const PointerLayout& ptr, SymbolId sym) const noexcept;
    Value deref(const PointerLayout& ptr);
    void write(const PointerLayout& dst_ptr, Value val);
    std::string describe_shape(uint64_t shape_addr) const;
};

} // namespace reverSilly::Lang::Runtime
