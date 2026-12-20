#pragma once

#include "FieldMap.h"
#include "FrameStack.h"
#include "Prototype.h"
#include "ProtoDesc.h"
#include "Shape.h"
#include "FfiDispatch.h"
#include "../utility/SymbolPool.h"

#include <concepts>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace reverSilly::Lang::Runtime {

class RuntimeContext {
public:
    SymbolPool symbols;
    ShapeArena shapes;
    PrototypeArena prototypes;
    ProtoDescArena proto_descs;
    CoroutinePool coroutines;
    Coroutine* active_coro = nullptr;
    uint64_t pending_reclaim_coro = 0;
    std::exception_ptr pending_coro_exception = nullptr;
    FfiDispatchCache ffi_cache;
    std::vector<std::string> cli_args;

    explicit RuntimeContext(
        size_t frame_reserve = Utility::VirtualStack::kDefaultReserveBytes,
        size_t scratch_reserve = Utility::VirtualStack::kDefaultReserveBytes);
    ~RuntimeContext() = default;

    void flush_pending_reclaim();
    FrameDesc* current_frame() noexcept;

    Utility::VirtualStack& scratch() noexcept { return active_coro->scratch_stack; }
    const Utility::VirtualStack& scratch() const noexcept { return active_coro->scratch_stack; }

    // VirtualStack scratch watermarks on active_coro
    uint8_t* mark() const noexcept { return scratch().mark(); }
    void reset(uint8_t* m) noexcept { scratch().reset(m); }
    Value commit(uint8_t* m, Value val) {
        const ShapeLayout* sl = val.shape();
        const uint64_t sz = sl ? sl->size : 0;
        const uint64_t al = (sl && sl->align > 0) ? sl->align : 1;
        return Value{val.shape_addr, scratch().commit(m, val.ptr, sz, al)};
    }

    // View into `val`'s bytes (direct pointer; invalidated if backed by scratch_stack past reset/commit).
    std::span<const uint8_t> bytes(Value val) const {
        const ShapeLayout* sl = val.shape();
        if (!sl || sl->size == 0) return {};
        return std::span<const uint8_t>(val.ptr, sl->size);
    }

    template <typename T>
    T as(Value val) const {
        const ShapeLayout* sl = val.shape();
        if (!sl || sl->size != sizeof(T)) {
            throw std::runtime_error("RuntimeContext::as: byte size mismatch");
        }
        T out{};
        std::memcpy(&out, val.ptr, sizeof(T));
        return out;
    }

    Value push(uint64_t shape_addr, std::span<const uint8_t> data) {
        const auto* sl = reinterpret_cast<const ShapeLayout*>(shape_addr);
        if (!sl || sl->size == 0) return Value{shape_addr, nullptr};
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

    PointerLayout allocate_val(Value val, bool is_mut) {
        return current_frame()->allocate_val(val.shape_addr, bytes(val), is_mut);
    }

    Value make_unit() const noexcept { return Value{shapes.unit_shape, nullptr}; }
    Value make_symbol(SymbolId id);
    Value make_pointer(const PointerLayout& p);
    Value make_proto(uint64_t proto_addr);
    Value make_proto_desc(uint64_t desc_addr);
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
    uint64_t cli_arg_count() const noexcept { return cli_args.size(); }
    Value cli_arg_at(uint64_t index);

    // Unified single-path #field: zero open-frame special cases.
    PointerLayout field(const PointerLayout& ptr, SymbolId sym) const noexcept {
        return shape_field_of(ptr, sym);
    }
    Value deref(const PointerLayout& ptr);
    void write(const PointerLayout& dst_ptr, Value val);
    int extract_exit_code(Value val) const noexcept;
    std::string describe_shape(uint64_t shape_addr) const;
};

// RAII dynamic block frame scope (shared by Evaluator, AotBridge, and syntax callbacks).
struct BlockScope {
    RuntimeContext& rt;
    uint8_t* mark;
    FrameDesc* frame;
    bool active = true;

    explicit BlockScope(RuntimeContext& r) : rt(r), mark(r.mark()), frame(r.active_coro->push_frame()) {}
    BlockScope(const BlockScope&) = delete;
    BlockScope& operator=(const BlockScope&) = delete;
    ~BlockScope() {
        if (active) {
            rt.active_coro->pop_frame();
            rt.reset(mark);
        }
    }

    void bind_seed(SymbolId sym, Value val, bool is_mut) {
        PointerLayout sp = frame->allocate_val(val.shape_addr, rt.bytes(val), is_mut);
        if (!frame->bind(sym, sp)) {
            throw std::runtime_error("#block: duplicate seed symbol");
        }
    }

    Value finish(bool is_break, Value val, uint8_t* dst_ptr) {
        Value placed = is_break
            ? rt.active_coro->finish_frame_break(val, dst_ptr)
            : rt.active_coro->finish_frame_close(rt.shapes, dst_ptr);
        active = false;
        rt.reset(mark);
        return placed;
    }
};

} // namespace reverSilly::Lang::Runtime
