#include "FrameStack.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace reverSilly::Lang::Runtime {

namespace {

uint64_t pack_closed_frame(
    const FrameDesc& src,
    ShapeArena& shapes,
    Utility::VirtualStack& scratch,
    std::span<const uint8_t>& out_bytes) {
    const DynamicFrame* d = src.dynamic();
    std::vector<const FieldEntry*> live_slots;
    if (d) {
        live_slots.reserve(d->bound_count);
        for (const FieldEntry& fe : d->entries) {
            if (fe.is_bound() && fe.slot_state() == SlotState::Live) {
                live_slots.push_back(&fe);
            }
        }
    }
    // Close in allocation order (monotonically increasing frame_stack offsets).
    std::sort(live_slots.begin(), live_slots.end(), [](const FieldEntry* a, const FieldEntry* b) {
        return a->offset() < b->offset();
    });

    std::vector<ShapeArena::FieldSpec> specs;
    specs.reserve(live_slots.size());
    for (const FieldEntry* fe : live_slots) {
        specs.push_back({fe->sym, fe->sub_shape_addr(), fe->mutability()});
    }

    uint64_t closed_shape_addr = shapes.intern_struct_auto(specs);
    const auto* closed_shape = reinterpret_cast<const ShapeLayout*>(closed_shape_addr);
    const uint64_t total_sz = closed_shape->size;
    if (total_sz == 0) {
        out_bytes = {};
        return closed_shape_addr;
    }

    const uint64_t closed_align = closed_shape->align ? closed_shape->align : 1;
    uint8_t* dst = scratch.alloc(total_sz, closed_align);
    std::memset(dst, 0, static_cast<size_t>(total_sz));

    const uint64_t base = src.frame_addr();
    const FieldEntry* closed_entries = closed_shape->fields.entries_begin();
    for (size_t i = 0; i < live_slots.size(); ++i) {
        const auto* sub = reinterpret_cast<const ShapeLayout*>(live_slots[i]->sub_shape_addr());
        if (sub && sub->size > 0) {
            std::memcpy(
                dst + closed_entries[i].offset(),
                reinterpret_cast<const void*>(base + live_slots[i]->offset()),
                static_cast<size_t>(sub->size));
        }
    }
    out_bytes = std::span<const uint8_t>(dst, static_cast<size_t>(total_sz));
    return closed_shape_addr;
}

void bucket_erase_backward_shift(DynamicFrame& d, SymbolId sym, uint32_t target_idx) noexcept {
    const uint32_t mask = d.open_shape.fields.bucket_mask;
    uint32_t pos = hash_symbol_id(sym) & mask;
    while (d.buckets[pos] != target_idx) {
        if (d.buckets[pos] == FieldMapInline::kEmptyBucket) return;
        pos = (pos + 1) & mask;
    }
    uint32_t cur = (pos + 1) & mask;
    while (d.buckets[cur] != FieldMapInline::kEmptyBucket) {
        const uint32_t cur_idx = d.buckets[cur];
        const uint32_t home = hash_symbol_id(d.entries[cur_idx].sym) & mask;
        if (((pos - home) & mask) < ((cur - home) & mask)) {
            d.buckets[pos] = cur_idx;
            pos = cur;
        }
        cur = (cur + 1) & mask;
    }
    d.buckets[pos] = FieldMapInline::kEmptyBucket;
}

void bucket_update_index(DynamicFrame& d, SymbolId sym, uint32_t old_idx, uint32_t new_idx) noexcept {
    const uint32_t mask = d.open_shape.fields.bucket_mask;
    uint32_t slot = hash_symbol_id(sym) & mask;
    while (d.buckets[slot] != FieldMapInline::kEmptyBucket) {
        if (d.buckets[slot] == old_idx) {
            d.buckets[slot] = new_idx;
            return;
        }
        slot = (slot + 1) & mask;
    }
}

} // namespace

DynamicFrame& FrameDesc::require_dynamic(const char* op) {
    if (DynamicFrame* d = dynamic()) {
        return *d;
    }
    throw std::runtime_error(std::string(op) + ": cannot mutate a static frame");
}

uint64_t FrameDesc::open_shape() const noexcept {
    if (const auto* s = std::get_if<const ShapeLayout*>(&meta)) {
        return reinterpret_cast<uint64_t>(*s);
    }
    const DynamicFrame* d = dynamic();
    return d ? reinterpret_cast<uint64_t>(&d->open_shape) : 0;
}

PointerLayout FrameDesc::frame_pointer() const noexcept {
    return PointerLayout{frame_addr(), open_shape(), 1};
}

void FrameDesc::rebuild_fields(DynamicFrame& d) {
    d.open_shape.fields = FieldMapInline::build_view(d.entries, d.buckets);
}

void FrameDesc::sync_fields_on_append(DynamicFrame& d) {
    const uint32_t n = static_cast<uint32_t>(d.entries.size());
    d.open_shape.fields.entries_ptr = reinterpret_cast<uint64_t>(d.entries.data());
    d.open_shape.fields.count = n;
    if (n > FieldMapInline::kLinearThreshold && d.open_shape.fields.buckets_ptr == 0) {
        rebuild_fields(d);
    }
}

void FrameDesc::sync_fields_on_pop_tail(DynamicFrame& d) {
    if (d.entries.empty()) {
        d.open_shape.fields = FieldMapInline{};
        d.buckets.clear();
    } else {
        d.open_shape.fields.count = static_cast<uint32_t>(d.entries.size());
    }
}

void FrameDesc::push_child_entry(uint64_t child_delta, uint64_t child_shape_addr) {
    DynamicFrame* d = dynamic();
    if (!d) return;
    d->entries.push_back(FieldEntry{
        0ULL,
        static_cast<uint8_t>(SlotState::Live),
        {},
        PointerLayout{child_delta, child_shape_addr, 1},
    });
    d->has_active_child = true;
    sync_fields_on_append(*d);
}

void FrameDesc::pop_child_entry() {
    DynamicFrame* d = dynamic();
    if (!d || !d->has_active_child) return;
    d->has_active_child = false;
    d->entries.pop_back();
    sync_fields_on_pop_tail(*d);
}

PointerLayout FrameDesc::allocate(uint64_t shape_addr, bool is_mut) {
    DynamicFrame& d = require_dynamic("FrameDesc::allocate");
    const auto* s = reinterpret_cast<const ShapeLayout*>(shape_addr);
    if (!s) {
        throw std::invalid_argument("FrameDesc::allocate: null shape");
    }
    // Open-frame ZST gets a 1-byte bump for unique address; eliminated upon close_into.
    const uint64_t alloc_sz = (s->size == 0) ? 1 : s->size;
    const uint64_t alloc_al = (s->align == 0) ? 1 : s->align;
    uint8_t* mem = d.frame_stack->alloc(alloc_sz, alloc_al);
    if (s->size > 0) {
        std::memset(mem, 0, static_cast<size_t>(s->size));
    }

    const uint64_t addr = reinterpret_cast<uint64_t>(mem);
    const uint64_t delta = addr - frame_addr();
    const size_t idx = d.entries.size();
    d.entries.push_back(FieldEntry{
        0ULL,
        static_cast<uint8_t>(SlotState::Uninitialized),
        {},
        PointerLayout{delta, shape_addr, static_cast<uint8_t>(is_mut ? 1 : 0)},
    });
    d.addr_to_idx.emplace(addr, idx);
    sync_fields_on_append(d);
    return entry_pointer(d.entries[idx]);
}

PointerLayout FrameDesc::allocate_val(
    uint64_t shape_addr, std::span<const uint8_t> bytes, bool is_mut) {
    DynamicFrame& d = require_dynamic("FrameDesc::allocate_val");
    const auto* s = reinterpret_cast<const ShapeLayout*>(shape_addr);
    if (!s) {
        throw std::invalid_argument("FrameDesc::allocate_val: null shape");
    }
    if (bytes.size() != s->size) {
        throw std::runtime_error("FrameDesc::allocate_val: size mismatch");
    }
    const uint64_t alloc_sz = (s->size == 0) ? 1 : s->size;
    const uint64_t alloc_al = (s->align == 0) ? 1 : s->align;
    uint8_t* mem = d.frame_stack->alloc(alloc_sz, alloc_al);
    if (!bytes.empty()) {
        std::memcpy(mem, bytes.data(), bytes.size());
    }

    const uint64_t addr = reinterpret_cast<uint64_t>(mem);
    const uint64_t delta = addr - frame_addr();
    const size_t idx = d.entries.size();
    d.entries.push_back(FieldEntry{
        0ULL,
        static_cast<uint8_t>(SlotState::Live),
        {},
        PointerLayout{delta, shape_addr, static_cast<uint8_t>(is_mut ? 1 : 0)},
    });
    d.addr_to_idx.emplace(addr, idx);
    sync_fields_on_append(d);
    return entry_pointer(d.entries[idx]);
}

bool FrameDesc::bind(SymbolId sym, const PointerLayout& ptr) {
    DynamicFrame* d = dynamic();
    if (!d) return false;
    auto it = d->addr_to_idx.find(ptr.addr);
    if (it == d->addr_to_idx.end()) return false;
    const size_t idx = it->second;
    if (d->entries[idx].sub_shape_addr() != ptr.shape_ptr) return false;
    if (d->entries[idx].is_bound()) return false;
    if (d->open_shape.fields.find(sym) != nullptr) return false;

    d->entries[idx].sym = sym;
    ++d->bound_count;
    if (d->open_shape.fields.buckets_ptr != 0) {
        if (d->bound_count * 2 > d->buckets.size()) {
            rebuild_fields(*d);
        } else {
            uint32_t slot = hash_symbol_id(sym) & d->open_shape.fields.bucket_mask;
            while (d->buckets[slot] != FieldMapInline::kEmptyBucket) {
                slot = (slot + 1) & d->open_shape.fields.bucket_mask;
            }
            d->buckets[slot] = static_cast<uint32_t>(idx);
        }
    }
    return true;
}

PointerLayout FrameDesc::field(SymbolId sym) const noexcept {
    const ShapeLayout* sh = reinterpret_cast<const ShapeLayout*>(open_shape());
    if (!sh) return PointerLayout{};
    const FieldEntry* fe = sh->fields.find(sym);
    return fe ? entry_pointer(*fe) : PointerLayout{};
}

FieldEntry* FrameDesc::find_direct_slot(uint64_t addr) noexcept {
    DynamicFrame* d = dynamic();
    if (!d) return nullptr;
    auto it = d->addr_to_idx.find(addr);
    return (it == d->addr_to_idx.end()) ? nullptr : &d->entries[it->second];
}

const FieldEntry* FrameDesc::find_direct_slot(uint64_t addr) const noexcept {
    const DynamicFrame* d = dynamic();
    if (!d) return nullptr;
    auto it = d->addr_to_idx.find(addr);
    return (it == d->addr_to_idx.end()) ? nullptr : &d->entries[it->second];
}

void FrameDesc::mark_slot_live(uint64_t addr) {
    DynamicFrame* d = dynamic();
    if (!d) return;
    auto it = d->addr_to_idx.find(addr);
    if (it != d->addr_to_idx.end() && d->entries[it->second].slot_state() != SlotState::Live) {
        d->entries[it->second].state = static_cast<uint8_t>(SlotState::Live);
    }
}

void FrameDesc::touch(const PointerLayout& ptr) {
    DynamicFrame& d = require_dynamic("#touch");
    auto it = d.addr_to_idx.find(ptr.addr);
    if (it == d.addr_to_idx.end()) {
        throw std::runtime_error("#touch: target is not a direct child slot of #this");
    }
    FieldEntry& fe = d.entries[it->second];
    if (fe.sub_shape_addr() != ptr.shape_ptr) {
        throw std::runtime_error("#touch: target is not a direct child slot of #this");
    }
    if (fe.slot_state() == SlotState::Uninitialized) {
        fe.state = static_cast<uint8_t>(SlotState::Live);
        return;
    }
    throw std::runtime_error("#touch: target slot is already Live");
}

bool FrameDesc::drop_direct(const PointerLayout& ptr) {
    DynamicFrame* d = dynamic();
    if (!d) return false;
    auto it = d->addr_to_idx.find(ptr.addr);
    if (it == d->addr_to_idx.end()) {
        return false;
    }
    const size_t idx = it->second;
    if (d->entries[idx].sub_shape_addr() != ptr.shape_ptr) {
        return false;
    }
    const SymbolId sym = d->entries[idx].sym;
    d->addr_to_idx.erase(it);

    if (sym != 0) {
        --d->bound_count;
        if (d->open_shape.fields.buckets_ptr != 0) {
            bucket_erase_backward_shift(*d, sym, static_cast<uint32_t>(idx));
        }
    }

    const size_t last_slot = d->has_active_child ? (d->entries.size() - 2) : (d->entries.size() - 1);
    if (idx != last_slot) {
        d->entries[idx] = d->entries[last_slot];
        const FieldEntry& moved = d->entries[idx];
        d->addr_to_idx[frame_addr() + moved.offset()] = idx;
        if (moved.is_bound() && d->open_shape.fields.buckets_ptr != 0) {
            bucket_update_index(
                *d, moved.sym, static_cast<uint32_t>(last_slot), static_cast<uint32_t>(idx));
        }
    }
    if (d->has_active_child) {
        d->entries[last_slot] = d->entries.back();
    }
    d->entries.pop_back();
    sync_fields_on_pop_tail(*d);
    return true;
}

PointerLayout FrameDesc::close_into(
    FrameDesc& dst_frame,
    ShapeArena& shapes,
    Utility::VirtualStack& scratch,
    bool is_mut) const {
    uint8_t* m = scratch.mark();
    std::span<const uint8_t> packed;
    uint64_t closed_shape_addr = pack_closed_frame(*this, shapes, scratch, packed);
    PointerLayout res = dst_frame.allocate_val(closed_shape_addr, packed, is_mut);
    scratch.reset(m);
    return res;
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
    uint8_t* sp = frame_stack.mark();
    auto dyn = std::make_unique<DynamicFrame>();
    dyn->frame_stack = &frame_stack;
    dyn->open_shape.size = 0;
    dyn->open_shape.align = 1;
    const uint64_t child_shape_addr = reinterpret_cast<uint64_t>(&dyn->open_shape);

    if (!frames.empty()) {
        FrameDesc& parent = frames.back();
        const uint64_t child_delta = reinterpret_cast<uint64_t>(sp) - parent.frame_addr();
        parent.push_child_entry(child_delta, child_shape_addr);
    }

    FrameDesc& f = frames.emplace_back();
    f.base_ptr = sp;
    f.saved_sp = sp;
    f.meta = std::move(dyn);
    return &f;
}

void Coroutine::pop_frame() {
    if (frames.empty()) {
        throw std::runtime_error("Coroutine::pop_frame: empty frame stack");
    }
    uint8_t* saved_sp = frames.back().saved_sp;
    frames.pop_back();
    if (!frames.empty()) {
        frames.back().pop_child_entry();
    }
    frame_stack.reset(saved_sp);
}

PointerLayout Coroutine::close_current_frame(ShapeArena& shapes, bool is_mut) {
    if (frames.size() < 2) {
        throw std::runtime_error("Coroutine::close_current_frame: no parent frame");
    }
    uint8_t* m = scratch_stack.mark();
    std::span<const uint8_t> packed;
    uint64_t closed_shape_addr = pack_closed_frame(frames.back(), shapes, scratch_stack, packed);
    pop_frame();
    PointerLayout res = frames.back().allocate_val(closed_shape_addr, packed, is_mut);
    scratch_stack.reset(m);
    return res;
}

PointerLayout Coroutine::root_frame_pointer() const noexcept {
    return frames.empty() ? PointerLayout{} : frames[0].frame_pointer();
}

Coroutine::FoundSlot Coroutine::find_slot_in_chain(uint64_t addr) noexcept {
    for (size_t i = frames.size(); i-- > 0;) {
        if (FieldEntry* fe = frames[i].find_direct_slot(addr)) {
            return FoundSlot{&frames[i], fe};
        }
    }
    return FoundSlot{};
}

void Coroutine::drop_in_chain(const PointerLayout& ptr) {
    for (size_t i = frames.size(); i-- > 0;) {
        if (frames[i].drop_direct(ptr)) {
            return;
        }
    }
    throw std::runtime_error("#drop: target is not a direct child slot in active construction chain");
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
