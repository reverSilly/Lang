#include "FrameStack.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace reverSilly::Lang::Runtime {

namespace {

void bucket_erase_backward_shift(DynamicFrame& d, SymbolId sym, uint32_t target_idx) noexcept {
    const uint32_t mask = d.open_shape.fields.bucket_mask;
    uint32_t pos = FieldMapInline::bucket_index(sym, mask);
    while (d.buckets[pos] != target_idx) {
        if (d.buckets[pos] == FieldMapInline::kEmptyBucket) return;
        pos = (pos + 1) & mask;
    }
    uint32_t cur = (pos + 1) & mask;
    while (d.buckets[cur] != FieldMapInline::kEmptyBucket) {
        const uint32_t cur_idx = d.buckets[cur];
        const uint32_t home = FieldMapInline::bucket_index(d.entries[cur_idx].sym, mask);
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
    uint32_t slot = FieldMapInline::bucket_index(sym, mask);
    while (d.buckets[slot] != FieldMapInline::kEmptyBucket) {
        if (d.buckets[slot] == old_idx) {
            d.buckets[slot] = new_idx;
            return;
        }
        slot = (slot + 1) & mask;
    }
}

} // namespace

// ============================================================================
// DynamicFrame (shared open-frame shape & slot state machine)
// ============================================================================

DynamicFrame::DynamicFrame(const DynamicFrame& other)
    : frame_stack(other.frame_stack),
      open_shape(other.open_shape),
      entries(other.entries),
      buckets(other.buckets),
      offset_to_idx(other.offset_to_idx),
      alloc_order(other.alloc_order),
      peak_size(other.peak_size),
      bound_count(other.bound_count),
      has_active_child(other.has_active_child) {
    rebind_views();
}

DynamicFrame& DynamicFrame::operator=(const DynamicFrame& other) {
    if (this == &other) return *this;
    frame_stack = other.frame_stack;
    open_shape = other.open_shape;
    entries = other.entries;
    buckets = other.buckets;
    offset_to_idx = other.offset_to_idx;
    alloc_order = other.alloc_order;
    peak_size = other.peak_size;
    bound_count = other.bound_count;
    has_active_child = other.has_active_child;
    rebind_views();
    return *this;
}

DynamicFrame::DynamicFrame(DynamicFrame&& other) noexcept
    : frame_stack(other.frame_stack),
      open_shape(other.open_shape),
      entries(std::move(other.entries)),
      buckets(std::move(other.buckets)),
      offset_to_idx(std::move(other.offset_to_idx)),
      alloc_order(std::move(other.alloc_order)),
      peak_size(other.peak_size),
      bound_count(other.bound_count),
      has_active_child(other.has_active_child) {
    rebind_views();
    other.open_shape.fields = FieldMapInline{};
    other.bound_count = 0;
    other.has_active_child = false;
}

DynamicFrame& DynamicFrame::operator=(DynamicFrame&& other) noexcept {
    if (this == &other) return *this;
    frame_stack = other.frame_stack;
    open_shape = other.open_shape;
    entries = std::move(other.entries);
    buckets = std::move(other.buckets);
    offset_to_idx = std::move(other.offset_to_idx);
    alloc_order = std::move(other.alloc_order);
    peak_size = other.peak_size;
    bound_count = other.bound_count;
    has_active_child = other.has_active_child;
    rebind_views();
    other.open_shape.fields = FieldMapInline{};
    other.bound_count = 0;
    other.has_active_child = false;
    return *this;
}

void DynamicFrame::rebind_views() noexcept {
    if (entries.empty()) {
        open_shape.fields = FieldMapInline{};
        buckets.clear();
        return;
    }
    open_shape.fields.entries_ptr = reinterpret_cast<uint64_t>(entries.data());
    open_shape.fields.count = static_cast<uint32_t>(entries.size());
    if (!buckets.empty()) {
        open_shape.fields.buckets_ptr = reinterpret_cast<uint64_t>(buckets.data());
        open_shape.fields.bucket_mask = static_cast<uint32_t>(buckets.size() - 1);
    } else {
        open_shape.fields.buckets_ptr = 0;
        open_shape.fields.bucket_mask = 0;
    }
}

void DynamicFrame::rebuild_fields() {
    open_shape.fields = build_field_map_view(entries, buckets);
}

void DynamicFrame::sync_fields_on_append() {
    const uint32_t n = static_cast<uint32_t>(entries.size());
    open_shape.fields.entries_ptr = reinterpret_cast<uint64_t>(entries.data());
    open_shape.fields.count = n;
    if (n > FieldMapInline::kLinearThreshold && open_shape.fields.buckets_ptr == 0) {
        rebuild_fields();
    }
}

void DynamicFrame::sync_fields_on_pop_tail() {
    if (entries.empty()) {
        open_shape.fields = FieldMapInline{};
        buckets.clear();
    } else {
        open_shape.fields.count = static_cast<uint32_t>(entries.size());
    }
}

const FieldEntry& DynamicFrame::append_slot(
    uint64_t offset,
    uint64_t shape_addr,
    uint64_t alloc_align,
    uint64_t new_size,
    SlotState state,
    bool is_mut) {
    const size_t idx = entries.size();
    entries.push_back(FieldEntry{
        0ULL,
        static_cast<uint8_t>(state),
        {},
        PointerLayout{offset, shape_addr, static_cast<uint8_t>(is_mut ? 1 : 0)},
    });
    offset_to_idx.emplace(offset, idx);
    alloc_order.emplace_back(offset, new_size);
    sync_fields_on_append();
    open_shape.size = new_size;
    if (new_size > peak_size) peak_size = new_size;
    if (alloc_align > open_shape.align) open_shape.align = alloc_align;
    return entries[idx];
}

uint64_t DynamicFrame::allocate_virtual(uint64_t shape_addr, SlotState state, bool is_mut) {
    if (shape_addr == 0) {
        const uint64_t off = open_shape.size;
        open_shape.size = off + 1;
        if (open_shape.size > peak_size) peak_size = open_shape.size;
        return off;
    }
    const auto* s = reinterpret_cast<const ShapeLayout*>(shape_addr);
    const uint64_t alloc_al = (s->align == 0) ? 1 : s->align;
    const uint64_t off = align_up(open_shape.size, alloc_al);
    const uint64_t end = off + (s->size ? s->size : 1);
    append_slot(off, shape_addr, alloc_al, end, state, is_mut);
    return off;
}

bool DynamicFrame::bind(SymbolId sym, uint64_t offset, uint64_t expected_shape_addr) {
    auto it = offset_to_idx.find(offset);
    if (it == offset_to_idx.end()) return false;
    const size_t idx = it->second;
    if (entries[idx].sub_shape_addr() != expected_shape_addr) return false;
    if (entries[idx].is_bound()) return false;
    if (open_shape.fields.find(sym) != nullptr) return false;

    entries[idx].sym = sym;
    ++bound_count;
    if (open_shape.fields.buckets_ptr != 0) {
        if (bound_count * 2 > buckets.size()) {
            rebuild_fields();
        } else {
            uint32_t slot = FieldMapInline::bucket_index(sym, open_shape.fields.bucket_mask);
            while (buckets[slot] != FieldMapInline::kEmptyBucket) {
                slot = (slot + 1) & open_shape.fields.bucket_mask;
            }
            buckets[slot] = static_cast<uint32_t>(idx);
        }
    }
    return true;
}

FieldEntry* DynamicFrame::find_direct_slot(uint64_t offset) noexcept {
    auto it = offset_to_idx.find(offset);
    return (it == offset_to_idx.end()) ? nullptr : &entries[it->second];
}

const FieldEntry* DynamicFrame::find_direct_slot(uint64_t offset) const noexcept {
    auto it = offset_to_idx.find(offset);
    return (it == offset_to_idx.end()) ? nullptr : &entries[it->second];
}

void DynamicFrame::mark_slot_live(uint64_t offset) noexcept {
    auto it = offset_to_idx.find(offset);
    if (it != offset_to_idx.end() && entries[it->second].slot_state() != SlotState::Live) {
        entries[it->second].state = static_cast<uint8_t>(SlotState::Live);
    }
}

void DynamicFrame::touch(uint64_t offset, uint64_t expected_shape_addr) {
    auto it = offset_to_idx.find(offset);
    if (it == offset_to_idx.end()) {
        throw std::runtime_error("#touch: target is not a direct child slot of #this");
    }
    FieldEntry& fe = entries[it->second];
    if (fe.sub_shape_addr() != expected_shape_addr) {
        throw std::runtime_error("#touch: target is not a direct child slot of #this");
    }
    if (fe.slot_state() == SlotState::Uninitialized) {
        fe.state = static_cast<uint8_t>(SlotState::Live);
        return;
    }
    throw std::runtime_error("#touch: target slot is already Live");
}

bool DynamicFrame::drop_direct(uint64_t offset, uint64_t expected_shape_addr, uint8_t* base_ptr) {
    auto it = offset_to_idx.find(offset);
    if (it == offset_to_idx.end()) {
        return false;
    }
    const size_t idx = it->second;
    if (entries[idx].sub_shape_addr() != expected_shape_addr) {
        return false;
    }
    const SymbolId sym = entries[idx].sym;
    offset_to_idx.erase(it);

    if (sym != 0) {
        --bound_count;
        if (open_shape.fields.buckets_ptr != 0) {
            bucket_erase_backward_shift(*this, sym, static_cast<uint32_t>(idx));
        }
    }

    const size_t last_slot = has_active_child ? (entries.size() - 2) : (entries.size() - 1);
    if (idx != last_slot) {
        entries[idx] = entries[last_slot];
        const FieldEntry& moved = entries[idx];
        offset_to_idx[moved.offset()] = idx;
        if (moved.is_bound() && open_shape.fields.buckets_ptr != 0) {
            bucket_update_index(
                *this, moved.sym, static_cast<uint32_t>(last_slot), static_cast<uint32_t>(idx));
        }
    }
    if (has_active_child) {
        entries[last_slot] = entries.back();
    }
    entries.pop_back();
    sync_fields_on_pop_tail();

    // O(1) amortized Tail-Reclaim via monotonic alloc_order stack.
    while (!alloc_order.empty() && !offset_to_idx.contains(alloc_order.back().first)) {
        alloc_order.pop_back();
    }
    if (!has_active_child) {
        const uint64_t high_water = alloc_order.empty() ? 0 : alloc_order.back().second;
        if (high_water < open_shape.size) {
            open_shape.size = high_water;
            if (frame_stack && base_ptr) {
                frame_stack->reset(base_ptr + high_water);
            }
        }
    }
    return true;
}

void DynamicFrame::clear_slots_keep_cursor() noexcept {
    entries.clear();
    buckets.clear();
    offset_to_idx.clear();
    alloc_order.clear();
    bound_count = 0;
    has_active_child = false;
    open_shape.fields = FieldMapInline{};
}

DynamicFrame::ClosedLayout DynamicFrame::intern_closed_shape(ShapeArena& shapes) const {
    std::vector<const FieldEntry*> live_slots;
    live_slots.reserve(bound_count);
    for (const FieldEntry& fe : entries) {
        if (fe.is_bound() && fe.slot_state() == SlotState::Live) {
            live_slots.push_back(&fe);
        }
    }
    // Sort by original offset ascending, then recompute compact aligned offsets via intern_struct_auto.
    std::sort(live_slots.begin(), live_slots.end(), [](const FieldEntry* a, const FieldEntry* b) {
        return a->offset() < b->offset();
    });

    std::vector<ShapeArena::FieldSpec> specs;
    std::vector<uint64_t> src_offsets;
    specs.reserve(live_slots.size());
    src_offsets.reserve(live_slots.size());
    for (const FieldEntry* fe : live_slots) {
        specs.push_back({fe->sym, fe->sub_shape_addr(), fe->mutability()});
        src_offsets.push_back(fe->offset());
    }

    const uint64_t closed_addr = shapes.intern_struct_auto(specs);
    return ClosedLayout{reinterpret_cast<const ShapeLayout*>(closed_addr), std::move(src_offsets)};
}

// ============================================================================
// FrameDesc (thin runtime wrapper over static ShapeLayout* or DynamicFrame)
// ============================================================================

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

PointerLayout FrameDesc::frame_pointer(ShapeArena& shapes) const {
    if (const auto* s = std::get_if<const ShapeLayout*>(&meta)) {
        return PointerLayout{frame_addr(), reinterpret_cast<uint64_t>(*s), 1};
    }
    const DynamicFrame* d = dynamic();
    return d ? PointerLayout{frame_addr(), d->intern_open_shape(shapes), 1} : PointerLayout{};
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
    d->sync_fields_on_append();
}

void FrameDesc::pop_child_entry() {
    DynamicFrame* d = dynamic();
    if (!d || !d->has_active_child) return;
    d->has_active_child = false;
    d->entries.pop_back();
    d->sync_fields_on_pop_tail();
}

PointerLayout FrameDesc::allocate(uint64_t shape_addr, bool is_mut) {
    DynamicFrame& d = require_dynamic("FrameDesc::allocate");
    const auto* s = reinterpret_cast<const ShapeLayout*>(shape_addr);
    if (!s) throw std::invalid_argument("FrameDesc::allocate: null shape");
    // Open-frame ZST gets a 1-byte bump for unique address; eliminated upon frame close.
    const uint64_t alloc_al = s->align ? s->align : 1;
    uint8_t* mem = d.frame_stack->alloc(s->size ? s->size : 1, alloc_al);
    if (s->size > 0) std::memset(mem, 0, static_cast<size_t>(s->size));
    const uint64_t off = reinterpret_cast<uint64_t>(mem) - frame_addr();
    const uint64_t new_size = static_cast<uint64_t>(d.frame_stack->mark() - base_ptr);
    return entry_pointer(d.append_slot(off, shape_addr, alloc_al, new_size, SlotState::Uninitialized, is_mut));
}

PointerLayout FrameDesc::allocate_val(
    uint64_t shape_addr, std::span<const uint8_t> bytes, bool is_mut) {
    DynamicFrame& d = require_dynamic("FrameDesc::allocate_val");
    const auto* s = reinterpret_cast<const ShapeLayout*>(shape_addr);
    if (!s) throw std::invalid_argument("FrameDesc::allocate_val: null shape");
    if (bytes.size() != s->size) throw std::runtime_error("FrameDesc::allocate_val: size mismatch");
    const uint64_t alloc_al = s->align ? s->align : 1;
    uint8_t* mem = d.frame_stack->alloc(s->size ? s->size : 1, alloc_al);
    if (!bytes.empty()) std::memcpy(mem, bytes.data(), bytes.size());
    const uint64_t off = reinterpret_cast<uint64_t>(mem) - frame_addr();
    const uint64_t new_size = static_cast<uint64_t>(d.frame_stack->mark() - base_ptr);
    return entry_pointer(d.append_slot(off, shape_addr, alloc_al, new_size, SlotState::Live, is_mut));
}

PointerLayout FrameDesc::register_live_slot(uint8_t* mem, uint64_t shape_addr, bool is_mut) {
    DynamicFrame& d = require_dynamic("FrameDesc::register_live_slot");
    const auto* s = reinterpret_cast<const ShapeLayout*>(shape_addr);
    if (!s) throw std::invalid_argument("FrameDesc::register_live_slot: null shape");
    if (s->size == 0) {
        uint8_t* min_end = mem + 1;
        if (min_end > d.frame_stack->mark()) {
            d.frame_stack->alloc(static_cast<uint64_t>(min_end - d.frame_stack->mark()), 1);
        }
    }
    const uint64_t alloc_al = s->align ? s->align : 1;
    const uint64_t off = reinterpret_cast<uint64_t>(mem) - frame_addr();
    const uint64_t new_size = static_cast<uint64_t>(d.frame_stack->mark() - base_ptr);
    return entry_pointer(d.append_slot(off, shape_addr, alloc_al, new_size, SlotState::Live, is_mut));
}

bool FrameDesc::bind(SymbolId sym, const PointerLayout& ptr) {
    DynamicFrame* d = dynamic();
    if (!d || ptr.addr < frame_addr()) return false;
    return d->bind(sym, ptr.addr - frame_addr(), ptr.shape_ptr);
}

PointerLayout FrameDesc::field(SymbolId sym) const noexcept {
    const ShapeLayout* sh = reinterpret_cast<const ShapeLayout*>(open_shape());
    if (!sh) return PointerLayout{};
    const FieldEntry* fe = sh->fields.find(sym);
    return fe ? entry_pointer(*fe) : PointerLayout{};
}

FieldEntry* FrameDesc::find_direct_slot(uint64_t addr) noexcept {
    DynamicFrame* d = dynamic();
    if (!d || addr < frame_addr()) return nullptr;
    return d->find_direct_slot(addr - frame_addr());
}

void FrameDesc::mark_slot_live(uint64_t addr) {
    DynamicFrame* d = dynamic();
    if (!d || addr < frame_addr()) return;
    d->mark_slot_live(addr - frame_addr());
}

void FrameDesc::touch(const PointerLayout& ptr) {
    DynamicFrame& d = require_dynamic("#touch");
    if (ptr.addr < frame_addr()) {
        throw std::runtime_error("#touch: target is not a direct child slot of #this");
    }
    d.touch(ptr.addr - frame_addr(), ptr.shape_ptr);
}

bool FrameDesc::drop_direct(const PointerLayout& ptr) {
    DynamicFrame* d = dynamic();
    if (!d || ptr.addr < frame_addr()) return false;
    return d->drop_direct(ptr.addr - frame_addr(), ptr.shape_ptr, base_ptr);
}

// ============================================================================
// Coroutine & CoroutinePool
// ============================================================================

Coroutine::~Coroutine() {
    release_resources();
}

void Coroutine::release_resources() noexcept {
    frames.clear();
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

namespace {

uint8_t* reserve_aligned_dst(
    Utility::VirtualStack& stack, uint8_t* dst_ptr, uint64_t size, uint64_t align) {
    const uintptr_t a = (align == 0) ? 1 : static_cast<uintptr_t>(align);
    const uintptr_t u = reinterpret_cast<uintptr_t>(dst_ptr);
    uint8_t* aligned_dst = reinterpret_cast<uint8_t*>((u + a - 1) & ~(a - 1));
    uint8_t* obj_end = aligned_dst + size;
    if (obj_end > stack.mark()) {
        stack.alloc(static_cast<uint64_t>(obj_end - stack.mark()), 1);
    }
    return aligned_dst;
}

void pop_frame_and_reset(Coroutine& coro, uint8_t* new_sp) {
    coro.frames.pop_back();
    if (!coro.frames.empty()) {
        coro.frames.back().pop_child_entry();
    }
    coro.frame_stack.reset(new_sp);
}

template <typename Meta>
FrameDesc& push_frame_impl(
    Coroutine& coro, uint8_t* base_ptr, uint8_t* saved_sp, uint64_t child_shape_addr, Meta&& meta) {
    if (!coro.frames.empty()) {
        FrameDesc& parent = coro.frames.back();
        parent.push_child_entry(reinterpret_cast<uint64_t>(base_ptr) - parent.frame_addr(), child_shape_addr);
    }
    FrameDesc& f = coro.frames.emplace_back();
    f.base_ptr = base_ptr;
    f.saved_sp = saved_sp;
    f.meta = std::forward<Meta>(meta);
    return f;
}

// Unified two-pass in-place frame close (RFC-002 §2.3):
//   Pass 1 (forward): compact live bound fields tightly to dst_ptr (tight_off[i] <= src_off[i])
//   Pass 2 (backward): expand & align to aligned_dst = align_up(dst_ptr, closed_align) + zero padding
// Works identically for all 4 dynamic/static parent-child combinations with zero branches.
Value close_frame_two_pass(
    Coroutine& coro,
    const ShapeLayout* closed_shape,
    std::span<const uint64_t> src_offsets,
    uint8_t* dst_ptr) {
    if (coro.frames.empty()) {
        throw std::runtime_error("Coroutine::close_frame_two_pass: empty frame stack");
    }
    if (!closed_shape) {
        throw std::runtime_error("Coroutine::close_frame_two_pass: null closed_shape");
    }
    FrameDesc& child = coro.frames.back();
    uint8_t* const base = child.base_ptr;
    uint8_t* const saved_sp = child.saved_sp;
    const uint64_t total_sz = closed_shape->size;
    const FieldEntry* closed_entries = closed_shape->fields.entries_begin();
    const size_t n = src_offsets.size();

    uint8_t* const aligned_dst = reserve_aligned_dst(coro.frame_stack, dst_ptr, total_sz, closed_shape->align);
    uint8_t* const obj_end = aligned_dst + total_sz;

    if (total_sz > 0) {
        // Pass 1: forward compact (no internal padding; moves strictly toward lower addresses).
        std::vector<uint64_t> tight_offs(n);
        uint64_t cur_tight = 0;
        for (size_t i = 0; i < n; ++i) {
            tight_offs[i] = cur_tight;
            const auto* sub = reinterpret_cast<const ShapeLayout*>(closed_entries[i].sub_shape_addr());
            const uint64_t fsz = sub ? sub->size : 0;
            if (fsz > 0) {
                uint8_t* src = base + src_offsets[i];
                uint8_t* dst = dst_ptr + cur_tight;
                if (dst != src) std::memmove(dst, src, static_cast<size_t>(fsz));
                cur_tight += fsz;
            }
        }
        // Pass 2: backward expand to aligned_dst + final field offsets, zeroing inter-field padding.
        uint64_t prev_end = total_sz;
        for (size_t i = n; i-- > 0;) {
            const auto* sub = reinterpret_cast<const ShapeLayout*>(closed_entries[i].sub_shape_addr());
            const uint64_t fsz = sub ? sub->size : 0;
            const uint64_t coff = closed_entries[i].offset();
            if (prev_end > coff + fsz) {
                std::memset(aligned_dst + coff + fsz, 0, static_cast<size_t>(prev_end - (coff + fsz)));
            }
            if (fsz > 0) {
                uint8_t* src = dst_ptr + tight_offs[i];
                uint8_t* dst = aligned_dst + coff;
                if (dst != src) std::memmove(dst, src, static_cast<size_t>(fsz));
            }
            prev_end = coff;
        }
        if (prev_end > 0) std::memset(aligned_dst, 0, static_cast<size_t>(prev_end));
    }

    pop_frame_and_reset(coro, (obj_end > saved_sp) ? obj_end : saved_sp);
    return Value{reinterpret_cast<uint64_t>(closed_shape), aligned_dst};
}

} // namespace

FrameDesc* Coroutine::push_frame() {
    uint8_t* sp = frame_stack.mark();
    auto dyn = std::make_unique<DynamicFrame>();
    dyn->frame_stack = &frame_stack;
    dyn->open_shape.size = 0;
    dyn->open_shape.align = 1;
    const uint64_t child_shape_addr = reinterpret_cast<uint64_t>(&dyn->open_shape);
    return &push_frame_impl(*this, sp, sp, child_shape_addr, std::move(dyn));
}

uint8_t* Coroutine::push_static_frame(
    uint64_t body_size, uint64_t align, const ShapeLayout* open_shape) {
    uint8_t* saved_sp = frame_stack.mark();
    uint8_t* base_ptr = frame_stack.alloc(body_size, align ? align : 1);
    push_frame_impl(*this, base_ptr, saved_sp, reinterpret_cast<uint64_t>(open_shape), open_shape);
    return base_ptr;
}

void Coroutine::pop_frame() {
    if (frames.empty()) throw std::runtime_error("Coroutine::pop_frame: empty frame stack");
    pop_frame_and_reset(*this, frames.back().saved_sp);
}

Value Coroutine::finish_frame_break(const Value& break_val, uint8_t* dst_ptr) {
    if (frames.empty()) throw std::runtime_error("Coroutine::finish_frame_break: empty frame stack");
    uint8_t* const saved_sp = frames.back().saved_sp;
    const auto* s = break_val.shape();
    const uint64_t bsz = s ? s->size : 0;
    const uint64_t bal = (s && s->align) ? s->align : 1;

    uint8_t* const aligned_dst = reserve_aligned_dst(frame_stack, dst_ptr, bsz, bal);
    uint8_t* const obj_end = aligned_dst + bsz;
    if (bsz > 0 && break_val.ptr != nullptr && aligned_dst != break_val.ptr) {
        std::memmove(aligned_dst, break_val.ptr, static_cast<size_t>(bsz));
    }

    pop_frame_and_reset(*this, (obj_end > saved_sp) ? obj_end : saved_sp);
    return Value{break_val.shape_addr, aligned_dst};
}

Value Coroutine::finish_frame_close(ShapeArena& shapes, uint8_t* dst_ptr) {
    if (frames.empty()) {
        throw std::runtime_error("Coroutine::finish_frame_close: empty frame stack");
    }
    const DynamicFrame* d = frames.back().dynamic();
    if (!d) {
        const auto* unit_sl = reinterpret_cast<const ShapeLayout*>(shapes.unit_shape);
        return close_frame_two_pass(*this, unit_sl, {}, dst_ptr);
    }
    DynamicFrame::ClosedLayout closed = d->intern_closed_shape(shapes);
    return close_frame_two_pass(*this, closed.shape, closed.src_offsets, dst_ptr);
}

Value Coroutine::finish_static_frame_close(
    const ShapeLayout* closed_shape,
    std::span<const uint64_t> src_offsets,
    uint8_t* dst_ptr) {
    return close_frame_two_pass(*this, closed_shape, src_offsets, dst_ptr);
}

PointerLayout Coroutine::close_current_frame(ShapeArena& shapes, bool is_mut) {
    if (frames.size() < 2) {
        throw std::runtime_error("Coroutine::close_current_frame: no parent frame");
    }
    uint8_t* dst = frames.back().saved_sp;
    Value placed = finish_frame_close(shapes, dst);
    return frames.back().register_live_slot(placed.ptr, placed.shape_addr, is_mut);
}

PointerLayout Coroutine::root_frame_pointer(ShapeArena& shapes) const {
    return frames.empty() ? PointerLayout{} : frames[0].frame_pointer(shapes);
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

CoroutinePool::Slot* CoroutinePool::resolve_slot(uint64_t handle, uint32_t* out_idx) const noexcept {
    if (handle == 0) return nullptr;
    const uint32_t idx = static_cast<uint32_t>(handle & 0xFFFFFFFFULL);
    const uint32_t gen = static_cast<uint32_t>(handle >> 32);
    if (idx >= slots_.size()) return nullptr;
    auto& s = const_cast<Slot&>(slots_[idx]);
    if (!s.coro || s.generation != gen) return nullptr;
    if (out_idx) *out_idx = idx;
    return &s;
}

Coroutine* CoroutinePool::resolve(uint64_t handle) const noexcept {
    Slot* s = resolve_slot(handle);
    return s ? s->coro.get() : nullptr;
}

bool CoroutinePool::destroy(uint64_t handle) {
    uint32_t idx = 0;
    Slot* s = resolve_slot(handle, &idx);
    if (!s) return false;
    if (s->coro->state == CoroutineState::Running) {
        throw std::runtime_error("CoroutinePool::destroy: cannot destroy a Running coroutine");
    }
    s->coro.reset();
    if (++s->generation == 0) s->generation = 1;
    free_list_.push_back(idx);
    return true;
}

} // namespace reverSilly::Lang::Runtime
