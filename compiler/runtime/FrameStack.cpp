#include "FrameStack.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace reverSilly::Lang::Runtime {

namespace {

constexpr size_t kSmallCloseBufBytes = 256;

uint64_t pack_closed_frame(
    const FrameDesc& src,
    ShapeArena& shapes,
    uint8_t* small_buf,
    std::vector<uint8_t>& heap_buf,
    std::span<const uint8_t>& out_bytes) {
    std::vector<ShapeArena::FieldSpec> specs;
    std::vector<const SlotMeta*> live_slots;
    specs.reserve(src.bind_order.size());
    live_slots.reserve(src.bind_order.size());

    for (SymbolId sym : src.bind_order) {
        const SlotMeta* slot = nullptr;
        if (src.use_maps_) {
            auto it = src.sym_to_idx.find(sym);
            if (it != src.sym_to_idx.end()) {
                slot = &src.slots[it->second];
            }
        } else {
            for (const auto& s : src.slots) {
                if (s.sym == sym) {
                    slot = &s;
                    break;
                }
            }
        }
        if (slot && slot->state == SlotState::Live) {
            specs.push_back({sym, slot->shape_addr, slot->mutability});
            live_slots.push_back(slot);
        }
    }

    uint64_t closed_shape_addr = shapes.intern_struct_auto(specs);
    const auto* closed_shape = reinterpret_cast<const ShapeLayout*>(closed_shape_addr);
    const uint64_t total_sz = closed_shape->size;
    if (total_sz == 0) {
        out_bytes = {};
        return closed_shape_addr;
    }

    uint8_t* dst = nullptr;
    if (total_sz <= kSmallCloseBufBytes) {
        std::memset(small_buf, 0, static_cast<size_t>(total_sz));
        dst = small_buf;
    } else {
        heap_buf.assign(static_cast<size_t>(total_sz), 0);
        dst = heap_buf.data();
    }

    const FieldEntry* entries = closed_shape->fields.entries_begin();
    for (size_t i = 0; i < live_slots.size(); ++i) {
        const auto* sub = reinterpret_cast<const ShapeLayout*>(live_slots[i]->shape_addr);
        if (sub && sub->size > 0) {
            std::memcpy(
                dst + entries[i].offset(),
                reinterpret_cast<const void*>(live_slots[i]->addr),
                static_cast<size_t>(sub->size));
        }
    }
    out_bytes = std::span<const uint8_t>(dst, static_cast<size_t>(total_sz));
    return closed_shape_addr;
}

} // namespace

const ShapeLayout& FrameDesc::ensure_live_shape() {
    if (is_static && static_open_shape) {
        return *static_open_shape;
    }
    has_exposed_ptr_ = true;
    if (shape_dirty_) {
        sync_live_shape();
    }
    return live_shape;
}

PointerLayout FrameDesc::frame_pointer() {
    if (is_static && static_open_shape) {
        return PointerLayout{frame_addr(), reinterpret_cast<uint64_t>(static_open_shape), 1};
    }
    const ShapeLayout& sl = ensure_live_shape();
    return PointerLayout{frame_addr(), reinterpret_cast<uint64_t>(&sl), 1};
}

void FrameDesc::sync_live_shape() {
    live_entries_.clear();
    live_entries_.reserve(slots.size() + (active_child ? 1 : 0));
    const uint64_t base = frame_addr();
    for (const auto& s : slots) {
        const uint64_t delta = s.addr - base; // wrapping mod 2^64
        live_entries_.push_back(FieldEntry{
            s.sym,
            static_cast<uint8_t>(s.state),
            {},
            PointerLayout{delta, s.shape_addr, s.mutability},
        });
    }
    if (active_child) {
        const ShapeLayout& child_sl = active_child->ensure_live_shape();
        const uint64_t child_delta = active_child->frame_addr() - base;
        live_entries_.push_back(FieldEntry{
            0ULL, // anonymous active child frame slot
            static_cast<uint8_t>(SlotState::Live),
            {},
            PointerLayout{child_delta, reinterpret_cast<uint64_t>(&child_sl), 1},
        });
    }
    live_shape.size = 0;
    live_shape.align = 1;
    live_shape.fields = FieldMapInline::build_view(live_entries_, live_buckets_);
    shape_dirty_ = false;
}

void FrameDesc::mark_shape_dirty() {
    if (!has_exposed_ptr_) {
        shape_dirty_ = true;
        return;
    }
    sync_live_shape();
}

void FrameDesc::on_slot_appended() {
    if (!has_exposed_ptr_) {
        shape_dirty_ = true;
        return;
    }
    if (!shape_dirty_ && !active_child && slots.size() <= kLinearThreshold) {
        const SlotMeta& s = slots.back();
        const uint64_t delta = s.addr - frame_addr();
        live_entries_.push_back(FieldEntry{
            s.sym,
            static_cast<uint8_t>(s.state),
            {},
            PointerLayout{delta, s.shape_addr, s.mutability},
        });
        live_shape.size = 0;
        live_shape.align = 1;
        live_shape.fields.entries_ptr = reinterpret_cast<uint64_t>(live_entries_.data());
        live_shape.fields.count = static_cast<uint32_t>(live_entries_.size());
        live_shape.fields.bucket_mask = 0;
        live_shape.fields.buckets_ptr = 0;
        return;
    }
    sync_live_shape();
}

void FrameDesc::on_slot_mutated(size_t idx) {
    if (!has_exposed_ptr_) {
        shape_dirty_ = true;
        return;
    }
    if (!shape_dirty_ && live_shape.fields.bucket_mask == 0 && idx < live_entries_.size()) {
        live_entries_[idx].sym = slots[idx].sym;
        live_entries_[idx].state = static_cast<uint8_t>(slots[idx].state);
        return;
    }
    sync_live_shape();
}

void FrameDesc::promote_to_maps() {
    use_maps_ = true;
    addr_to_idx.clear();
    sym_to_idx.clear();
    addr_to_idx.reserve(slots.size() * 2);
    sym_to_idx.reserve(slots.size() * 2);
    for (size_t i = 0; i < slots.size(); ++i) {
        addr_to_idx.emplace(slots[i].addr, i);
        if (slots[i].is_bound()) {
            sym_to_idx.emplace(slots[i].sym, i);
        }
    }
}

void FrameDesc::rebuild_maps() {
    if (!use_maps_) return;
    addr_to_idx.clear();
    sym_to_idx.clear();
    for (size_t i = 0; i < slots.size(); ++i) {
        addr_to_idx.emplace(slots[i].addr, i);
        if (slots[i].is_bound()) {
            sym_to_idx.emplace(slots[i].sym, i);
        }
    }
}

PointerLayout FrameDesc::allocate(uint64_t shape_addr, bool is_mut) {
    const auto* s = reinterpret_cast<const ShapeLayout*>(shape_addr);
    if (!s) {
        throw std::invalid_argument("FrameDesc::allocate: null shape");
    }
    // Open-frame ZST gets a 1-byte bump for unique address; eliminated upon close_into.
    const uint64_t alloc_sz = (s->size == 0) ? 1 : s->size;
    const uint64_t alloc_al = (s->align == 0) ? 1 : s->align;
    uint8_t* mem = frame_stack->alloc(alloc_sz, alloc_al);
    if (s->size > 0) {
        std::memset(mem, 0, static_cast<size_t>(s->size));
    }

    const size_t idx = slots.size();
    SlotMeta meta{
        reinterpret_cast<uint64_t>(mem),
        shape_addr,
        0ULL,
        static_cast<uint8_t>(is_mut ? 1 : 0),
        SlotState::Uninitialized,
    };
    slots.push_back(meta);
    if (use_maps_) {
        addr_to_idx.emplace(meta.addr, idx);
    } else if (slots.size() > kLinearThreshold) {
        promote_to_maps();
    }
    on_slot_appended();
    return meta.pointer();
}

PointerLayout FrameDesc::allocate_val(
    uint64_t shape_addr, std::span<const uint8_t> bytes, bool is_mut) {
    const auto* s = reinterpret_cast<const ShapeLayout*>(shape_addr);
    if (!s) {
        throw std::invalid_argument("FrameDesc::allocate_val: null shape");
    }
    if (bytes.size() != s->size) {
        throw std::runtime_error("FrameDesc::allocate_val: size mismatch");
    }
    const uint64_t alloc_sz = (s->size == 0) ? 1 : s->size;
    const uint64_t alloc_al = (s->align == 0) ? 1 : s->align;
    uint8_t* mem = frame_stack->alloc(alloc_sz, alloc_al);
    if (!bytes.empty()) {
        std::memcpy(mem, bytes.data(), bytes.size());
    }

    const size_t idx = slots.size();
    SlotMeta meta{
        reinterpret_cast<uint64_t>(mem),
        shape_addr,
        0ULL,
        static_cast<uint8_t>(is_mut ? 1 : 0),
        SlotState::Live,
    };
    slots.push_back(meta);
    if (use_maps_) {
        addr_to_idx.emplace(meta.addr, idx);
    } else if (slots.size() > kLinearThreshold) {
        promote_to_maps();
    }
    on_slot_appended();
    return meta.pointer();
}

bool FrameDesc::bind(SymbolId sym, const PointerLayout& ptr) {
    size_t idx = slots.size();
    if (use_maps_) {
        auto it = addr_to_idx.find(ptr.addr);
        if (it == addr_to_idx.end()) return false;
        idx = it->second;
        if (slots[idx].is_bound()) return false;
        if (sym_to_idx.find(sym) != sym_to_idx.end()) return false;
        sym_to_idx.emplace(sym, idx);
    } else {
        for (size_t i = 0; i < slots.size(); ++i) {
            if (slots[i].sym == sym) return false;
            if (slots[i].addr == ptr.addr) idx = i;
        }
        if (idx == slots.size() || slots[idx].is_bound()) return false;
    }

    slots[idx].sym = sym;
    bind_order.push_back(sym);
    on_slot_mutated(idx);
    return true;
}

PointerLayout FrameDesc::field(SymbolId sym) const noexcept {
    if (use_maps_) {
        auto it = sym_to_idx.find(sym);
        return (it == sym_to_idx.end()) ? PointerLayout{} : slots[it->second].pointer();
    }
    for (const auto& s : slots) {
        if (s.sym == sym) return s.pointer();
    }
    return PointerLayout{};
}

SlotMeta* FrameDesc::find_direct_slot(uint64_t addr) noexcept {
    if (use_maps_) {
        auto it = addr_to_idx.find(addr);
        return (it == addr_to_idx.end()) ? nullptr : &slots[it->second];
    }
    for (auto& s : slots) {
        if (s.addr == addr) return &s;
    }
    return nullptr;
}

const SlotMeta* FrameDesc::find_direct_slot(uint64_t addr) const noexcept {
    if (use_maps_) {
        auto it = addr_to_idx.find(addr);
        return (it == addr_to_idx.end()) ? nullptr : &slots[it->second];
    }
    for (const auto& s : slots) {
        if (s.addr == addr) return &s;
    }
    return nullptr;
}

void FrameDesc::mark_slot_live(uint64_t addr) {
    if (use_maps_) {
        auto it = addr_to_idx.find(addr);
        if (it != addr_to_idx.end() && slots[it->second].state != SlotState::Live) {
            slots[it->second].state = SlotState::Live;
            on_slot_mutated(it->second);
        }
        return;
    }
    for (size_t i = 0; i < slots.size(); ++i) {
        if (slots[i].addr == addr) {
            if (slots[i].state != SlotState::Live) {
                slots[i].state = SlotState::Live;
                on_slot_mutated(i);
            }
            return;
        }
    }
}

void FrameDesc::touch(const PointerLayout& ptr) {
    size_t idx = slots.size();
    if (use_maps_) {
        auto it = addr_to_idx.find(ptr.addr);
        if (it != addr_to_idx.end()) idx = it->second;
    } else {
        for (size_t i = 0; i < slots.size(); ++i) {
            if (slots[i].addr == ptr.addr) {
                idx = i;
                break;
            }
        }
    }
    if (idx == slots.size()) {
        throw std::runtime_error("#touch: target is not a direct child slot of #this");
    }
    if (slots[idx].state == SlotState::Uninitialized) {
        slots[idx].state = SlotState::Live;
        on_slot_mutated(idx);
        return;
    }
    throw std::runtime_error("#touch: target slot is already Live");
}

void FrameDesc::drop_in_chain(const PointerLayout& ptr) {
    FrameDesc* cur = this;
    while (cur) {
        size_t idx = cur->slots.size();
        if (cur->use_maps_) {
            auto it = cur->addr_to_idx.find(ptr.addr);
            if (it != cur->addr_to_idx.end()) idx = it->second;
        } else {
            for (size_t i = 0; i < cur->slots.size(); ++i) {
                if (cur->slots[i].addr == ptr.addr) {
                    idx = i;
                    break;
                }
            }
        }
        if (idx < cur->slots.size()) {
            const SymbolId sym = cur->slots[idx].sym;
            cur->slots.erase(cur->slots.begin() + static_cast<std::ptrdiff_t>(idx));
            if (sym != 0) {
                std::erase(cur->bind_order, sym);
            }
            if (cur->use_maps_) {
                cur->rebuild_maps();
            }
            cur->mark_shape_dirty();
            return;
        }
        cur = cur->parent;
    }
    throw std::runtime_error("#drop: target is not a direct child slot in active construction chain");
}

PointerLayout FrameDesc::close_into(
    FrameDesc& dst_frame, ShapeArena& shapes, bool is_mut) const {
    alignas(8) uint8_t small_buf[kSmallCloseBufBytes];
    std::vector<uint8_t> heap_buf;
    std::span<const uint8_t> packed;
    uint64_t closed_shape_addr = pack_closed_frame(*this, shapes, small_buf, heap_buf, packed);
    return dst_frame.allocate_val(closed_shape_addr, packed, is_mut);
}

Coroutine::~Coroutine() {
    release_resources();
}

void Coroutine::release_resources() noexcept {
    frames.clear();
    in_slot = InSlot{};
    frame_stack.release();
    scratch_stack.release();
    if (root_handle) {
        root_handle.destroy();
        root_handle = {};
    }
    resume_handle = {};
    state = CoroutineState::Dead;
}

FrameDesc* Coroutine::root_frame() noexcept {
    return frames.empty() ? nullptr : &frames.front();
}

FrameDesc* Coroutine::current_frame() noexcept {
    return frames.empty() ? nullptr : &frames.back();
}

FrameDesc* Coroutine::push_frame() {
    FrameDesc* par = current_frame();
    uint8_t* sp = frame_stack.mark();
    FrameDesc& f = frames.emplace_back();
    f.base_ptr = sp;
    f.saved_sp = sp;
    f.parent = par;
    f.frame_stack = &frame_stack;
    if (par) {
        par->active_child = &f;
        par->mark_shape_dirty();
    }
    return &f;
}

void Coroutine::pop_frame() {
    if (frames.empty()) {
        throw std::runtime_error("Coroutine::pop_frame: empty frame stack");
    }
    FrameDesc* par = frames.back().parent;
    uint8_t* saved_sp = frames.back().saved_sp;
    frames.pop_back();
    frame_stack.reset(saved_sp);
    if (par) {
        par->active_child = nullptr;
        par->mark_shape_dirty();
    }
}

PointerLayout Coroutine::close_current_frame(ShapeArena& shapes, bool is_mut) {
    if (frames.size() < 2) {
        throw std::runtime_error("Coroutine::close_current_frame: no parent frame");
    }
    const FrameDesc& child = frames.back();
    FrameDesc* parent = child.parent;
    alignas(8) uint8_t small_buf[kSmallCloseBufBytes];
    std::vector<uint8_t> heap_buf;
    std::span<const uint8_t> packed;
    uint64_t closed_shape_addr = pack_closed_frame(child, shapes, small_buf, heap_buf, packed);
    pop_frame();
    return parent->allocate_val(closed_shape_addr, packed, is_mut);
}

void Coroutine::set_in_value(uint64_t shape_addr, std::span<const uint8_t> bytes) {
    in_slot.shape_addr = shape_addr;
    in_slot.storage.assign(bytes.begin(), bytes.end());
    in_slot.valid = true;
}

PointerLayout Coroutine::in_pointer() const noexcept {
    return in_slot.pointer();
}

Coroutine* CoroutinePool::create(size_t frame_reserve, size_t scratch_reserve) {
    uint32_t idx = 0;
    if (!free_list_.empty()) {
        idx = free_list_.back();
        free_list_.pop_back();
    } else {
        idx = static_cast<uint32_t>(slots_.size());
        slots_.push_back(Slot{1, nullptr});
    }
    auto coro = std::make_unique<Coroutine>(frame_reserve, scratch_reserve);
    coro->self_handle = encode(idx, slots_[idx].generation);
    Coroutine* raw = coro.get();
    slots_[idx].coro = std::move(coro);
    return raw;
}

Coroutine* CoroutinePool::resolve(uint64_t handle) const noexcept {
    if (handle == 0) return nullptr;
    uint32_t idx = static_cast<uint32_t>(handle & 0xFFFFFFFFULL);
    uint32_t gen = static_cast<uint32_t>(handle >> 32);
    if (idx >= slots_.size()) return nullptr;
    const Slot& s = slots_[idx];
    if (!s.coro || s.generation != gen) return nullptr;
    return s.coro.get();
}

bool CoroutinePool::destroy(uint64_t handle) {
    if (handle == 0) return false;
    uint32_t idx = static_cast<uint32_t>(handle & 0xFFFFFFFFULL);
    uint32_t gen = static_cast<uint32_t>(handle >> 32);
    if (idx >= slots_.size()) return false;
    Slot& s = slots_[idx];
    if (!s.coro || s.generation != gen) return false;
    if (s.coro->state == CoroutineState::Running) {
        throw std::runtime_error("CoroutinePool::destroy: cannot destroy a Running coroutine");
    }
    s.coro.reset();
    ++s.generation;
    if (s.generation == 0) s.generation = 1;
    free_list_.push_back(idx);
    return true;
}

} // namespace reverSilly::Lang::Runtime
