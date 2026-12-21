#include "Runtime.h"
#include "PureOps.h"

#include <cstring>
#include <stdexcept>
#include <vector>

namespace reverSilly::Lang::Runtime {

RuntimeContext::RuntimeContext(size_t frame_reserve, size_t scratch_reserve) : symbols(), shapes(symbols) {
    if (frame_reserve == 0 || scratch_reserve == 0) {
        throw std::invalid_argument("RuntimeContext: root coroutine stack reserve must be > 0");
    }
    Coroutine* main_coro = coroutines.create(frame_reserve, scratch_reserve);
    main_coro->state = CoroutineState::Running;
    main_coro->push_frame();
    active_coro = main_coro;
}

void RuntimeContext::flush_pending_reclaim() {
    if (pending_reclaim_coro != 0) {
        uint64_t h = pending_reclaim_coro;
        pending_reclaim_coro = 0;
        coroutines.destroy(h);
    }
}

FrameDesc* RuntimeContext::current_frame() noexcept {
    return active_coro ? active_coro->current_frame() : nullptr;
}

Value RuntimeContext::make_symbol(SymbolId id) { return push(shapes.symbol_shape, id); }
Value RuntimeContext::make_pointer(const PointerLayout& p) { return push(shapes.pointer_shape, p); }
Value RuntimeContext::make_proto(uint64_t proto_addr) { return push(shapes.prototype_shape, proto_addr); }
Value RuntimeContext::make_proto_desc(uint64_t desc_addr) { return push(shapes.proto_desc_shape, desc_addr); }
Value RuntimeContext::make_handle(uint64_t handle_val) { return push(shapes.handle_shape, handle_val); }

Value RuntimeContext::make_raw_bytes(std::string_view data) {
    return make_raw_bytes(data.data(), data.size());
}

Value RuntimeContext::make_raw_bytes(const void* data, uint64_t len) {
    uint64_t leaf = shapes.intern_leaf(len, 1);
    if (len == 0) {
        return Value{leaf, nullptr};
    }
    uint8_t* p = scratch().push(data, len, 1);
    return Value{leaf, p};
}

namespace {
const ShapeLayout* require_raw_bytes_leaf(const RuntimeContext& rt, Value v, const char* err_prefix) {
    const ShapeLayout* sl = v.shape();
    if (!sl || !sl->is_leaf() || sl->align != 1) {
        throw std::runtime_error(
            std::string(err_prefix) + " (align = 1, got " + rt.describe_shape(v.shape_addr) + ")");
    }
    return sl;
}
} // namespace

PointerLayout RuntimeContext::intern_shape(const ShapeLayout& sl) {
    if (sl.align == 0 || (sl.align & (sl.align - 1)) != 0) {
        throw std::runtime_error("shapes.intern_shape: align must be a positive power of two");
    }
    if (sl.fields.count == 0) {
        return PointerLayout{shapes.intern_leaf(sl.size, sl.align), shapes.shape_meta, 0};
    }
    if (sl.fields.entries_ptr == 0) {
        throw std::runtime_error("shapes.intern_shape: null entries_ptr for non-empty FieldMap");
    }
    const FieldEntry* arr = sl.fields.entries_begin();
    for (uint32_t i = 0; i < sl.fields.count; ++i) {
        const FieldEntry& fe = arr[i];
        if (fe.sym == 0) {
            throw std::runtime_error("shapes.intern_shape: field entry must have non-null symbol");
        }
        if (fe.slot_state() != SlotState::Live) {
            throw std::runtime_error("shapes.intern_shape: field entry must be Live");
        }
        uint64_t sub_addr = fe.sub_shape_addr();
        if (sub_addr == 0 || !shapes.owns(sub_addr)) {
            throw std::runtime_error("shapes.intern_shape: sub-shape must be owned by ShapeArena");
        }
        const auto* sub = reinterpret_cast<const ShapeLayout*>(sub_addr);
        if (fe.offset() > sl.size || sub->size > sl.size - fe.offset()) {
            throw std::runtime_error("shapes.intern_shape: field exceeds shape size");
        }
    }
    return PointerLayout{shapes.intern_shape(sl), shapes.shape_meta, 0};
}

uint8_t RuntimeContext::symbol_byte_at(SymbolId sym, uint64_t idx) const {
    std::string_view sv = symbols.name(sym);
    if (idx >= sv.size()) {
        throw std::out_of_range("symbols.byte_at: out of range");
    }
    return static_cast<uint8_t>(sv[idx]);
}

SymbolId RuntimeContext::symbol_intern_bytes(Value v) {
    require_raw_bytes_leaf(*this, v, "symbols.intern_bytes: field 'bytes' must be a RawBytes leaf value");
    auto raw = bytes(v);
    return symbols.intern(std::string_view(reinterpret_cast<const char*>(raw.data()), raw.size()));
}

uint8_t RuntimeContext::bytes_at(Value v, uint64_t idx) const {
    require_raw_bytes_leaf(*this, v, "intrinsics.bytes_at: field 'bytes' must be a RawBytes leaf value");
    auto raw = bytes(v);
    return lang_bc_bytes_at(raw.data(), raw.size(), idx);
}

Value RuntimeContext::bytes_slice(Value v, uint64_t start, uint64_t len) {
    const ShapeLayout* sl = require_raw_bytes_leaf(
        *this, v, "intrinsics.bytes_slice: field 'bytes' must be a RawBytes leaf value");
    const uint64_t total_sz = sl->size;
    if (start > total_sz || len > total_sz - start) {
        throw std::out_of_range("intrinsics.bytes_slice: out of range");
    }
    return make_raw_bytes(v.ptr + start, len);
}

Value RuntimeContext::bytes_concat(Value lhs, Value rhs) {
    const ShapeLayout* sl_l = require_raw_bytes_leaf(
        *this, lhs, "intrinsics.bytes_concat: field 'lhs' must be a RawBytes leaf value");
    const ShapeLayout* sl_r = require_raw_bytes_leaf(
        *this, rhs, "intrinsics.bytes_concat: field 'rhs' must be a RawBytes leaf value");
    const uint64_t lsz = sl_l->size;
    const uint64_t rsz = sl_r->size;
    const uint64_t total = lsz + rsz;
    uint64_t leaf = shapes.intern_leaf(total, 1);
    if (total == 0) return Value{leaf, nullptr};
    uint8_t* dst = scratch().alloc(total, 1);
    if (lsz > 0) std::memcpy(dst, lhs.ptr, lsz);
    if (rsz > 0) std::memcpy(dst + lsz, rhs.ptr, rsz);
    return Value{leaf, dst};
}

Value RuntimeContext::deref(const PointerLayout& ptr) {
    if (ptr.is_null() || ptr.shape_ptr == 0) {
        throw std::runtime_error("#deref: null or untyped pointer");
    }
    if (active_coro) {
        auto found = active_coro->find_slot_in_chain(ptr.addr);
        if (!slot_deref_allowed(found.entry != nullptr,
                                found.entry ? found.entry->slot_state() : SlotState::Live)) {
            throw std::runtime_error("#deref: cannot read Uninitialized slot");
        }
    }

    const auto* s = reinterpret_cast<const ShapeLayout*>(ptr.shape_ptr);
    if (s->size == 0) {
        return Value{ptr.shape_ptr, nullptr};
    }
    uint8_t* p = scratch().push(reinterpret_cast<const void*>(ptr.addr), s->size, s->align);
    return Value{ptr.shape_ptr, p};
}

void RuntimeContext::write(const PointerLayout& dst_ptr, Value val) {
    if (dst_ptr.is_null() || dst_ptr.shape_ptr == 0) {
        throw std::runtime_error("#write: null destination pointer");
    }
    if (dst_ptr.shape_ptr != val.shape_addr) {
        throw std::runtime_error("#write: shape mismatch between destination and value");
    }

    Coroutine::FoundSlot found = active_coro ? active_coro->find_slot_in_chain(dst_ptr.addr) : Coroutine::FoundSlot{};

    const auto src = bytes(val);
    if (found.entry) {
        if (!slot_write_allowed(true, found.entry->slot_state(),
                                dst_ptr.mutability == 1, found.entry->mutability() == 1)) {
            throw std::runtime_error("#write: cannot overwrite immutable Live slot");
        }
        if (!src.empty()) {
            std::memcpy(reinterpret_cast<void*>(dst_ptr.addr), src.data(), src.size());
        }
        found.frame->mark_slot_live(dst_ptr.addr);
        return;
    }

    if (dst_ptr.mutability != 1) {
        throw std::runtime_error("#write: cannot write through immutable pointer");
    }
    if (!src.empty()) {
        std::memcpy(reinterpret_cast<void*>(dst_ptr.addr), src.data(), src.size());
    }
}

int RuntimeContext::extract_exit_code(Value val) const noexcept {
    const ShapeLayout* sl = val.shape();
    if (!sl || val.shape_addr == 0) return 0;
    auto low_byte = [&](uint64_t shape_addr, size_t offset) -> int {
        size_t need = 0;
        if (shape_addr == shapes.raw1_shape) need = 1;
        else if (shape_addr == shapes.raw2_shape) need = 2;
        else if (shape_addr == shapes.raw4_shape) need = 4;
        else if (shape_addr == shapes.raw8_shape) need = 8;
        if (need == 0 || offset + need > sl->size) return -1;
        return static_cast<int>(val.ptr[offset]);
    };
    if (int r = low_byte(val.shape_addr, 0); r >= 0) return r;
    const PointerLayout rel = sl->fields.get(Utility::hash_symbol("__raw"));
    if (!rel.is_null()) {
        if (int r = low_byte(rel.shape_ptr, static_cast<size_t>(rel.addr)); r >= 0) return r;
    }
    return 0;
}

std::string RuntimeContext::describe_shape(uint64_t shape_addr) const {
    if (shape_addr == 0) return "null";
    if (shape_addr == shapes.unit_shape) return "Unit";
    if (shape_addr == shapes.raw1_shape) return "raw1";
    if (shape_addr == shapes.raw2_shape) return "raw2";
    if (shape_addr == shapes.raw4_shape) return "raw4";
    if (shape_addr == shapes.raw8_shape) return "raw8";
    if (shape_addr == shapes.symbol_shape) return "Symbol";
    if (shape_addr == shapes.pointer_shape) return "Pointer";
    if (shape_addr == shapes.shape_meta) return "Shape";
    if (shape_addr == shapes.prototype_shape) return "Prototype";
    if (shape_addr == shapes.proto_desc_shape) return "ProtoDesc";
    if (shape_addr == shapes.handle_shape) return "Handle";
    const auto* sl = reinterpret_cast<const ShapeLayout*>(shape_addr);
    if (sl->is_leaf()) {
        return "Leaf(size=" + std::to_string(sl->size) + ", align=" + std::to_string(sl->align) + ")";
    }
    std::string out = "{size=" + std::to_string(sl->size)
                    + ", align=" + std::to_string(sl->align)
                    + ", fields=[";
    const auto* entries = sl->fields.entries_begin();
    uint32_t shown = 0;
    bool truncated = false;
    for (uint32_t i = 0; i < sl->fields.count; ++i) {
        if (entries[i].sym == 0) continue;
        if (shown >= 8) { truncated = true; break; }
        if (shown > 0) out += ", ";
        out += symbols.name(entries[i].sym);
        ++shown;
    }
    if (truncated) out += ", ...";
    out += "]}";
    return out;
}

} // namespace reverSilly::Lang::Runtime
