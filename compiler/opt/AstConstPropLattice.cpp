#include "AstConstPropInternal.h"

#include "../utility/Overloaded.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <unordered_set>

namespace reverSilly::Lang::Opt {

using namespace Runtime;

const ShapeLayout* AbstractValue::shape_layout(const ShapeArena& shapes) const noexcept {
    return std::visit(Utility::Overloaded{
        [](const Bottom&) -> const ShapeLayout* { return nullptr; },
        [](const Top&) -> const ShapeLayout* { return nullptr; },
        [](const Value& v) -> const ShapeLayout* { return v.shape(); },
        [&](const SymbolicFrame&) -> const ShapeLayout* { return reinterpret_cast<const ShapeLayout*>(shapes.pointer_shape); },
        [&](const SymbolicSlot&) -> const ShapeLayout* { return reinterpret_cast<const ShapeLayout*>(shapes.pointer_shape); },
        [&](const SymbolicAddr&) -> const ShapeLayout* { return reinterpret_cast<const ShapeLayout*>(shapes.raw8_shape); },
        [&](const SymbolicProto&) -> const ShapeLayout* { return reinterpret_cast<const ShapeLayout*>(shapes.prototype_shape); },
        [](const ShapedValue& sv) -> const ShapeLayout* { return sv.layout; },
    }, data);
}

namespace Detail {

namespace {

bool is_trivial_unknown(const AbstractValue& v) noexcept {
    if (v.is_top() || v.is_bottom()) return true;
    const auto* sv = std::get_if<ShapedValue>(&v.data);
    return sv && sv->known_fields.empty();
}

Value slice_field(Value base, const FieldEntry& fe) noexcept {
    const ShapeLayout* sub = sl_of(fe.sub_shape_addr());
    return (!sub || sub->size == 0) ? Value{fe.sub_shape_addr(), nullptr}
                                    : Value{fe.sub_shape_addr(), base.ptr + fe.offset()};
}

} // namespace

namespace {

void collect_value_targets(const AbstractValue& v, std::vector<SlotKey>& out) {
    if (const auto* sf = std::get_if<SymbolicFrame>(&v.data)) {
        out.push_back(make_frame_key(sf->frame_id));
    } else if (const auto* ss = std::get_if<SymbolicSlot>(&v.data)) {
        out.push_back(make_slot_key(ss->frame_id, ss->alloc_id));
    } else if (const auto* sv = std::get_if<ShapedValue>(&v.data)) {
        for (const auto& [_, fv] : sv->known_fields) collect_value_targets(fv, out);
    }
}

void drain_escape_worklist(EscapeSink& sink, std::vector<SlotKey>& wl) {
    while (!wl.empty()) {
        const SlotKey k = wl.back();
        wl.pop_back();
        if (!sink.escaped.insert(k).second) continue;
        if (slot_key_alloc(k) != 0) sink.live_slots.insert(k);
        if (auto it = sink.deps.find(k); it != sink.deps.end()) {
            for (SlotKey d : it->second) wl.push_back(d);
            sink.deps.erase(it);
        }
    }
}

} // namespace

void EscapeSink::mark_frame_escaped(uint32_t fid) {
    const SlotKey k = make_frame_key(fid);
    if (escaped.contains(k)) return;
    std::vector<SlotKey> wl{k};
    drain_escape_worklist(*this, wl);
}

void EscapeSink::mark_slot_escaped(SlotKey k) {
    live_slots.insert(k);
    if (escaped.contains(k)) return;
    std::vector<SlotKey> wl{k};
    drain_escape_worklist(*this, wl);
}

void EscapeSink::record_store(SlotKey dst, const AbstractValue& val) {
    std::vector<SlotKey> targets;
    collect_value_targets(val, targets);
    if (targets.empty()) return;
    if (is_slot_escaped(dst)) {
        drain_escape_worklist(*this, targets);
        return;
    }
    const uint32_t dst_fid = slot_key_frame(dst);
    const SlotKey dst_fk = make_frame_key(dst_fid);
    auto& sd = deps[dst];
    auto& fd = deps[dst_fk];
    for (SlotKey t : targets) {
        if (t != dst) sd.insert(t);
        if (slot_key_frame(t) != dst_fid) fd.insert(t);
    }
}

void EscapeSink::mark_value_escaped(const AbstractValue& v) {
    if (const auto* sf = std::get_if<SymbolicFrame>(&v.data)) {
        mark_frame_escaped(sf->frame_id);
    } else if (const auto* ss = std::get_if<SymbolicSlot>(&v.data)) {
        if (ss->alloc_id != 0) mark_slot_escaped(make_slot_key(ss->frame_id, ss->alloc_id));
        else mark_frame_escaped(ss->frame_id);
    } else if (const auto* sv = std::get_if<ShapedValue>(&v.data)) {
        for (const auto& [_, fv] : sv->known_fields) mark_value_escaped(fv);
    }
}

AbstractValue field_at_idx(const AbstractValue& av, ShapeArena& shapes, const ShapeLayout* sl, uint32_t idx, EscapeSink* sink) {
    if (!sl || idx >= sl->fields.count) return AbstractValue::top();
    const FieldEntry& fe = sl->fields.entries_begin()[idx];
    const uint64_t sh_addr = addr_of(sl);
    if (const auto* cv = std::get_if<Value>(&av.data)) {
        Value sub_v = slice_field(*cv, fe);
        if (is_host_ptr_field(shapes, sh_addr, fe.offset()) && sub_v.ptr) {
            uint64_t raw = 0;
            std::memcpy(&raw, sub_v.ptr, sizeof(raw));
            if (raw != 0) {
                const bool is_shape_ptr = (sh_addr == shapes.pointer_shape) && shapes.owns(raw);
                return AbstractValue::sym_addr(is_shape_ptr ? sl_of(raw) : nullptr);
            }
        }
        return AbstractValue::constant(sub_v);
    }
    if (sh_addr == shapes.pointer_shape) {
        if (const auto* ss = std::get_if<SymbolicSlot>(&av.data)) {
            if (fe.offset() == offsetof(PointerLayout, addr)) {
                if (sink) sink->mark_value_escaped(av);
                return ss->alloc_id != 0
                    ? AbstractValue::sym_addr(nullptr)
                    : AbstractValue::shaped(sl_of(shapes.raw8_shape));
            }
            if (sink) {
                if (ss->alloc_id != 0) sink->mark_slot_live(make_slot_key(ss->frame_id, ss->alloc_id));
                else sink->mark_frame_escaped(ss->frame_id);
            }
            if (fe.offset() == offsetof(PointerLayout, shape_ptr)) {
                return ss->alloc_id != 0
                    ? AbstractValue::sym_addr(ss->target_shape)
                    : AbstractValue::shaped(sl_of(shapes.raw8_shape));
            }
        } else if (const auto* sf = std::get_if<SymbolicFrame>(&av.data)) {
            if (fe.offset() == offsetof(PointerLayout, addr)) {
                if (sink) sink->mark_frame_escaped(sf->frame_id);
                return AbstractValue::sym_addr(nullptr);
            }
            if (fe.offset() == offsetof(PointerLayout, shape_ptr)) {
                if (sink) sink->mark_frame_escaped(sf->frame_id);
                return AbstractValue::sym_addr(sf->intern_open_shape(shapes));
            }
        }
    }
    if (const auto* sv = std::get_if<ShapedValue>(&av.data)) {
        auto it = std::lower_bound(sv->known_fields.begin(), sv->known_fields.end(), idx,
                                   [](const auto& kv, uint32_t k) { return kv.first < k; });
        if (it != sv->known_fields.end() && it->first == idx) return it->second;
    }
    const ShapeLayout* sub = sl_of(fe.sub_shape_addr());
    return (sub && sub->size == 0) ? AbstractValue::constant(Value{fe.sub_shape_addr(), nullptr})
                                   : AbstractValue::shaped(sub);
}

namespace {

void set_sparse_field(std::vector<ShapedField>& known,
                      uint32_t idx, AbstractValue val) {
    auto it = std::lower_bound(known.begin(), known.end(), idx,
                               [](const auto& kv, uint32_t k) { return kv.first < k; });
    if (is_trivial_unknown(val)) {
        if (it != known.end() && it->first == idx) known.erase(it);
    } else if (it != known.end() && it->first == idx) {
        it->second = std::move(val);
    } else {
        known.emplace(it, idx, std::move(val));
    }
}

void merge_frame_meta(FrameEnv& d, const FrameEnv& o) {
    d.next_alloc_id = std::max(d.next_alloc_id, o.next_alloc_id);
    d.dyn.peak_size = std::max(d.dyn.peak_size, o.dyn.peak_size);
    d.dyn.open_shape.align = std::max(d.dyn.open_shape.align, o.dyn.open_shape.align);
    d.dyn.invalidate_open_shape_cache();
    d.has_untracked_layout |= o.has_untracked_layout;
    d.has_untracked_binds |= o.has_untracked_binds;
    d.has_external_effect |= o.has_external_effect;
    d.invalidate_shape_cache();
}

FrameEnv join_frame_env(ShapeArena& shapes, const ConstPropOptions& opts,
                        uint32_t pre_alloc_id, const FrameEnv& tf, const FrameEnv& ef,
                        bool is_top_frame, const AbstractValue& top_merged_brk,
                        std::unordered_set<uint64_t>& bad_new_slots, EscapeSink* sink) {
    FrameEnv out = tf;
    out.next_alloc_id = std::max(tf.next_alloc_id, ef.next_alloc_id);
    out.has_untracked_layout |= ef.has_untracked_layout;
    out.has_untracked_binds |= ef.has_untracked_binds;
    out.has_external_effect |= ef.has_external_effect;
    out.dyn.open_shape.size = std::max(tf.dyn.open_shape.size, ef.dyn.open_shape.size);
    out.dyn.peak_size = std::max(tf.dyn.peak_size, ef.dyn.peak_size);
    out.dyn.open_shape.align = std::max(tf.dyn.open_shape.align, ef.dyn.open_shape.align);
    out.dyn.invalidate_open_shape_cache();
    out.invalidate_shape_cache();
    out.break_acc = is_top_frame ? top_merged_brk
                                 : join_values(shapes, opts, tf.break_acc, ef.break_acc, 0, sink);

    for (const FieldEntry& tfe : tf.dyn.entries) {
        const uint64_t off = tfe.offset();
        const FieldEntry* efe = ef.dyn.find_direct_slot(off);
        auto ts = tf.slot_vals.find(off), es = ef.slot_vals.find(off);
        if (efe && ts != tf.slot_vals.end() && es != ef.slot_vals.end() &&
            tfe.sym == efe->sym && tfe.state == efe->state &&
            tfe.sub_shape_addr() == efe->sub_shape_addr() && tfe.mutability() == efe->mutability()) {
            if (ts->second.alloc_id != es->second.alloc_id && sink) {
                sink->mark_slot_escaped(make_slot_key(out.frame_id, ts->second.alloc_id));
                sink->mark_slot_escaped(make_slot_key(out.frame_id, es->second.alloc_id));
            }
            out.slot_vals[off] = {std::min(ts->second.alloc_id, es->second.alloc_id),
                                  join_values(shapes, opts, ts->second.value, es->second.value, 0, sink)};
        } else {
            out.has_untracked_layout = true;
            if (tfe.sym != 0 || (efe && efe->sym != 0)) out.has_untracked_binds = true;
            if (sink) {
                if (ts != tf.slot_vals.end()) {
                    sink->mark_slot_escaped(make_slot_key(out.frame_id, ts->second.alloc_id));
                    sink->mark_value_escaped(ts->second.value);
                }
                if (es != ef.slot_vals.end()) {
                    sink->mark_slot_escaped(make_slot_key(out.frame_id, es->second.alloc_id));
                    sink->mark_value_escaped(es->second.value);
                }
            }
            out.drop_slot(off, tfe.sub_shape_addr());
            if (ts != tf.slot_vals.end() && ts->second.alloc_id >= pre_alloc_id)
                bad_new_slots.insert((uint64_t(out.frame_id) << 32) | ts->second.alloc_id);
            if (es != ef.slot_vals.end() && es->second.alloc_id >= pre_alloc_id)
                bad_new_slots.insert((uint64_t(out.frame_id) << 32) | es->second.alloc_id);
        }
    }
    for (const FieldEntry& efe : ef.dyn.entries) {
        if (tf.dyn.find_direct_slot(efe.offset())) continue;
        out.has_untracked_layout = true;
        if (efe.sym != 0) out.has_untracked_binds = true;
        if (auto es = ef.slot_vals.find(efe.offset()); es != ef.slot_vals.end()) {
            if (sink) {
                sink->mark_slot_escaped(make_slot_key(out.frame_id, es->second.alloc_id));
                sink->mark_value_escaped(es->second.value);
            }
            if (es->second.alloc_id >= pre_alloc_id)
                bad_new_slots.insert((uint64_t(out.frame_id) << 32) | es->second.alloc_id);
        }
    }
    return out;
}

} // namespace

// ============================================================================
// 1. Constant Pool & Field Helpers
// ============================================================================

AbstractValue persist_val(const RuntimeContext& rt, Utility::VirtualStack& pool, Value v) {
    const ShapeLayout* sl = v.shape();
    if (!sl) return AbstractValue::top();
    if (sl->size == 0) return AbstractValue::constant(Value{v.shape_addr, nullptr});
    if (!v.ptr) return AbstractValue::shaped(sl);
    if (pool.contains(v.ptr) || rt.shapes.owns(reinterpret_cast<uint64_t>(v.ptr))) return AbstractValue::constant(v);
    try {
        return AbstractValue::constant(Value{v.shape_addr, pool.push(v.ptr, sl->size, sl->align)});
    } catch (const std::runtime_error&) {
        return AbstractValue::shaped(sl);
    }
}

bool is_host_ptr_field(const ShapeArena& shapes, uint64_t parent_shape, uint64_t offset) noexcept {
    if (parent_shape == shapes.pointer_shape) {
        return offset == offsetof(PointerLayout, addr) || offset == offsetof(PointerLayout, shape_ptr);
    }
    if (parent_shape == shapes.field_map_shape) {
        return offset == offsetof(FieldMapInline, entries_ptr) || offset == offsetof(FieldMapInline, buckets_ptr);
    }
    return false;
}

AbstractValue read_field_at(const AbstractValue& root, ShapeArena& shapes,
                            const std::vector<uint32_t>& path, EscapeSink* sink) {
    AbstractValue cur = root;
    for (uint32_t idx : path) {
        cur = field_at_idx(cur, shapes, cur.shape_layout(shapes), idx, sink);
        if (cur.is_top()) break;
    }
    return cur;
}

AbstractValue write_field_at(Utility::VirtualStack& pool, const ConstPropOptions& opts,
                             const AbstractValue& root, ShapeArena& shapes,
                             const std::vector<uint32_t>& path, const AbstractValue& new_val,
                             size_t depth, EscapeSink* sink) {
    if (depth >= path.size()) return new_val;
    const ShapeLayout* sl = root.shape_layout(shapes);
    const uint32_t idx = path[depth];
    if (!sl || idx >= sl->fields.count) {
        if (sink) { sink->mark_value_escaped(root); sink->mark_value_escaped(new_val); }
        return AbstractValue::top();
    }

    const FieldEntry& fe = sl->fields.entries_begin()[idx];
    AbstractValue sub_next = write_field_at(pool, opts, field_at_idx(root, shapes, sl, idx, sink), shapes, path, new_val, depth + 1, sink);

    if (const auto* cv = std::get_if<Value>(&root.data)) {
        if (const auto* sub_cv = std::get_if<Value>(&sub_next.data)) {
            if (sl->size == 0) return root;
            try {
                uint8_t* dst = pool.push(cv->ptr, sl->size, sl->align);
                if (const ShapeLayout* s = sub_cv->shape(); s && s->size > 0 && sub_cv->ptr) {
                    std::memcpy(dst + fe.offset(), sub_cv->ptr, s->size);
                }
                return AbstractValue::constant(Value{cv->shape_addr, dst});
            } catch (const std::runtime_error&) {
                return AbstractValue::shaped(sl);
            }
        }
    }
    if (depth >= opts.max_struct_depth || sl->fields.count > opts.max_struct_fields) {
        if (sink) { sink->mark_value_escaped(root); sink->mark_value_escaped(sub_next); }
        return AbstractValue::shaped(sl);
    }
    std::vector<ShapedField> known;
    if (const auto* sv = std::get_if<ShapedValue>(&root.data)) {
        known = sv->known_fields;
    } else if (const auto* cv = std::get_if<Value>(&root.data)) {
        known.reserve(sl->fields.count);
        for (uint32_t i = 0; i < sl->fields.count; ++i) {
            if (i != idx) known.emplace_back(i, AbstractValue::constant(slice_field(*cv, sl->fields.entries_begin()[i])));
        }
    }
    set_sparse_field(known, idx, std::move(sub_next));
    return AbstractValue::shaped(sl, std::move(known));
}

// ============================================================================
// 2. Lattice Join
// ============================================================================

bool same_complete_frame_shape(const AbstractFrameShape& sa, const AbstractFrameShape& sb) noexcept {
    if (!sa.is_complete() || !sb.is_complete() || sa.dyn.open_shape.size != sb.dyn.open_shape.size ||
        sa.dyn.open_shape.align != sb.dyn.open_shape.align || sa.dyn.entries.size() != sb.dyn.entries.size()) return false;
    for (const FieldEntry& fe : sa.dyn.entries) {
        const FieldEntry* oe = sb.dyn.find_direct_slot(fe.offset());
        if (!oe || oe->sym != fe.sym || oe->state != fe.state ||
            oe->sub_shape_addr() != fe.sub_shape_addr() || oe->mutability() != fe.mutability()) return false;
    }
    return true;
}

AbstractValue join_values(ShapeArena& shapes, const ConstPropOptions& opts,
                          const AbstractValue& a, const AbstractValue& b, size_t depth,
                          EscapeSink* sink) {
    if (a.is_bottom()) return b;
    if (b.is_bottom()) return a;
    if (a.is_top() || b.is_top()) {
        if (sink) { sink->mark_value_escaped(a); sink->mark_value_escaped(b); }
        return AbstractValue::top();
    }

    const ShapeLayout* sl = a.shape_layout(shapes);
    if (!sl || sl != b.shape_layout(shapes)) {
        if (sink) { sink->mark_value_escaped(a); sink->mark_value_escaped(b); }
        return AbstractValue::top();
    }
    if (sl->size == 0) return AbstractValue::constant(Value{addr_of(sl), nullptr});

    if (const auto* fa = std::get_if<SymbolicFrame>(&a.data)) {
        const auto* fb = std::get_if<SymbolicFrame>(&b.data);
        if (!fb || fa->frame_id != fb->frame_id) {
            if (sink) { sink->mark_value_escaped(a); sink->mark_value_escaped(b); }
            return AbstractValue::shaped(sl);
        }
        if (fa->shape == fb->shape) return a;
        if (!fa->shape || !fb->shape) return AbstractValue::sym_frame(fa->frame_id);
        const auto& sa = *fa->shape;
        const auto& sb = *fb->shape;
        if (same_complete_frame_shape(sa, sb)) return a;
        auto out = std::make_shared<AbstractFrameShape>();
        out->has_untracked_layout = true;
        for (const FieldEntry& fe : sa.dyn.entries) {
            if (!fe.is_bound()) continue;
            const FieldEntry* oe = sb.dyn.field(fe.sym);
            if (!oe || oe->offset() != fe.offset() || oe->state != fe.state ||
                oe->sub_shape_addr() != fe.sub_shape_addr() || oe->mutability() != fe.mutability()) continue;
            const ShapeLayout* fsl = sl_of(fe.sub_shape_addr());
            const uint64_t al = (fsl && fsl->align) ? fsl->align : 1;
            const uint64_t end = fe.offset() + ((fsl && fsl->size) ? fsl->size : 1);
            out->dyn.append_slot(fe.offset(), fe.sub_shape_addr(), al, std::max(out->dyn.open_shape.size, end),
                                 fe.slot_state(), fe.mutability() != 0);
            (void)out->dyn.bind(fe.sym, fe.offset(), fe.sub_shape_addr());
        }
        out->has_untracked_binds = sa.has_untracked_binds || sb.has_untracked_binds ||
            out->dyn.bound_count != sa.dyn.bound_count || out->dyn.bound_count != sb.dyn.bound_count;
        return AbstractValue::sym_frame(fa->frame_id, std::move(out));
    }
    if (const auto* pa = std::get_if<SymbolicSlot>(&a.data)) {
        const auto* pb = std::get_if<SymbolicSlot>(&b.data);
        if (pb && pa->frame_id == pb->frame_id && pa->offset == pb->offset &&
            pa->alloc_id == pb->alloc_id && pa->field_path == pb->field_path &&
            pa->target_shape == pb->target_shape && pa->mutability == pb->mutability) {
            return a;
        }
        if (sink) { sink->mark_value_escaped(a); sink->mark_value_escaped(b); }
        return AbstractValue::shaped(sl);
    }
    if (const auto* aa = std::get_if<SymbolicAddr>(&a.data)) {
        if (const auto* ab = std::get_if<SymbolicAddr>(&b.data)) {
            return AbstractValue::sym_addr(aa->shape == ab->shape ? aa->shape : nullptr);
        }
        if (auto cv = read_const<uint64_t>(b, shapes.raw8_shape); cv && *cv != 0) {
            return AbstractValue::sym_addr(nullptr);
        }
        return AbstractValue::shaped(sl);
    }
    if (std::holds_alternative<SymbolicAddr>(b.data)) {
        if (auto cv = read_const<uint64_t>(a, shapes.raw8_shape); cv && *cv != 0) {
            return AbstractValue::sym_addr(nullptr);
        }
        return AbstractValue::shaped(sl);
    }
    if (const auto* pa = std::get_if<SymbolicProto>(&a.data)) {
        const auto* pb = std::get_if<SymbolicProto>(&b.data);
        if (pb && pa->desc == pb->desc) return a;
        return AbstractValue::shaped(sl);
    }
    if (std::holds_alternative<SymbolicProto>(b.data)) {
        return AbstractValue::shaped(sl);
    }

    const auto* ca = std::get_if<Value>(&a.data);
    const auto* cb = std::get_if<Value>(&b.data);
    if (ca && cb && (ca->ptr == cb->ptr || (ca->ptr && cb->ptr && std::memcmp(ca->ptr, cb->ptr, sl->size) == 0))) {
        return a;
    }
    const auto* sa = std::get_if<ShapedValue>(&a.data);
    const auto* sb = std::get_if<ShapedValue>(&b.data);
    if ((!ca && !sa) || (!cb && !sb) || sl->is_leaf() ||
        depth >= opts.max_struct_depth || sl->fields.count > opts.max_struct_fields ||
        (sa && sa->known_fields.empty()) || (sb && sb->known_fields.empty())) {
        if (sink) { sink->mark_value_escaped(a); sink->mark_value_escaped(b); }
        return AbstractValue::shaped(sl);
    }

    std::vector<ShapedField> known;
    auto merge_idx = [&](uint32_t idx) {
        AbstractValue fj = join_values(shapes, opts, field_at_idx(a, shapes, sl, idx, sink), field_at_idx(b, shapes, sl, idx, sink), depth + 1, sink);
        if (!is_trivial_unknown(fj)) known.emplace_back(idx, std::move(fj));
    };
    if (sa && sb) {
        size_t i = 0, j = 0;
        while (i < sa->known_fields.size() && j < sb->known_fields.size()) {
            if (sa->known_fields[i].first < sb->known_fields[j].first) {
                if (sink) sink->mark_value_escaped(sa->known_fields[i].second);
                ++i;
            } else if (sa->known_fields[i].first > sb->known_fields[j].first) {
                if (sink) sink->mark_value_escaped(sb->known_fields[j].second);
                ++j;
            } else { merge_idx(sa->known_fields[i].first); ++i; ++j; }
        }
        if (sink) {
            while (i < sa->known_fields.size()) sink->mark_value_escaped(sa->known_fields[i++].second);
            while (j < sb->known_fields.size()) sink->mark_value_escaped(sb->known_fields[j++].second);
        }
    } else if (sa || sb) {
        for (const auto& [idx, _] : (sa ? sa->known_fields : sb->known_fields)) {
            if (idx < sl->fields.count) merge_idx(idx);
        }
    } else {
        for (uint32_t i = 0; i < sl->fields.count; ++i) merge_idx(i);
    }
    return AbstractValue::shaped(sl, std::move(known));
}

// ============================================================================
// 3. Frame Environment, Closure & Branch Merge
// ============================================================================

uint64_t FrameEnv::alloc_slot(uint64_t shape_addr, SlotState state, bool is_mut,
                              AbstractValue val, uint32_t& out_alloc_id) {
    const ShapeLayout* s = sl_of(shape_addr);
    const uint64_t al = (s && s->align) ? s->align : 1;
    const uint64_t off = align_up(dyn.open_shape.size, al);
    dyn.append_slot(off, shape_addr, al, off + ((s && s->size) ? s->size : 1), state, is_mut);
    out_alloc_id = next_alloc_id++;
    slot_vals.insert_or_assign(off, AbstractSlot{out_alloc_id, std::move(val)});
    invalidate_shape_cache();
    return off;
}

void FrameEnv::alloc_unknown_placeholder() {
    has_untracked_layout = true;
    dyn.open_shape.size += 1;
    dyn.invalidate_open_shape_cache();
    dyn.peak_size = std::max(dyn.peak_size, dyn.open_shape.size);
    invalidate_shape_cache();
}

bool FrameEnv::drop_slot(uint64_t offset, uint64_t expected_shape_addr) {
    const uint64_t saved_size = dyn.open_shape.size;
    if (!dyn.drop_direct(offset, expected_shape_addr)) return false;
    if (has_untracked_layout && dyn.open_shape.size < saved_size) {
        dyn.open_shape.size = saved_size;
        dyn.invalidate_open_shape_cache();
    }
    slot_vals.erase(offset);
    invalidate_shape_cache();
    return true;
}

void FrameEnv::clobber_all(EscapeSink* sink) {
    has_untracked_layout = has_untracked_binds = true;
    if (sink) {
        sink->mark_frame_escaped(frame_id);
        for (const auto& [_, slot] : slot_vals) sink->mark_value_escaped(slot.value);
    }
    const uint64_t sz = dyn.open_shape.size, pk = dyn.peak_size, al = dyn.open_shape.align;
    dyn = DynamicFrame{};
    dyn.open_shape.size = sz; dyn.peak_size = pk; dyn.open_shape.align = al;
    dyn.invalidate_open_shape_cache();
    slot_vals.clear();
    invalidate_shape_cache();
}

void FrameEnv::weaken_mut_slots(const ShapeArena&, EscapeSink* sink) {
    for (const FieldEntry& fe : dyn.entries) {
        if (!fe.mutability() && fe.slot_state() == SlotState::Live) continue;
        if (fe.slot_state() == SlotState::Uninitialized) {
            has_untracked_layout = true;
            invalidate_shape_cache();
        }
        auto it = slot_vals.find(fe.offset());
        if (it == slot_vals.end()) continue;
        if (sink) sink->mark_value_escaped(it->second.value);
        const ShapeLayout* sl = sl_of(fe.sub_shape_addr());
        it->second.value = !sl ? AbstractValue::top()
                               : (sl->size == 0 ? AbstractValue::constant(Value{addr_of(sl), nullptr})
                                                : AbstractValue::shaped(sl));
    }
}

CloseOutcome close_static_frame(RuntimeContext& rt, Utility::VirtualStack& pool,
                                const ConstPropOptions& opts, const FrameEnv& frame) {
    if (!frame.is_closed_world()) return {};
    DynamicFrame::ClosedLayout cl = frame.dyn.intern_closed_shape(rt.shapes);
    const ShapeLayout* closed_sl = cl.shape;
    if (!closed_sl) return {};
    const uint64_t closed_addr = addr_of(closed_sl);
    if (closed_sl->size == 0) return {AbstractValue::constant(Value{closed_addr, nullptr}), std::move(cl)};

    const size_t n = cl.src_offsets.size();
    bool all_const = true;
    std::vector<const AbstractValue*> live_vals;
    live_vals.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        auto it = frame.slot_vals.find(cl.src_offsets[i]);
        if (it == frame.slot_vals.end()) return {};
        live_vals.push_back(&it->second.value);
        all_const = all_const && it->second.value.is_const();
    }

    if (all_const) {
        try {
            uint8_t* dst = pool.alloc(closed_sl->size, closed_sl->align);
            std::memset(dst, 0, closed_sl->size);
            const FieldEntry* arr = closed_sl->fields.entries_begin();
            for (size_t i = 0; i < n; ++i) {
                const auto& cv = std::get<Value>(live_vals[i]->data);
                if (const ShapeLayout* fsl = cv.shape(); fsl && fsl->size > 0 && cv.ptr) {
                    std::memcpy(dst + arr[i].offset(), cv.ptr, fsl->size);
                }
            }
            return {AbstractValue::constant(Value{closed_addr, dst}), std::move(cl)};
        } catch (const std::runtime_error&) {
            return {AbstractValue::shaped(closed_sl), std::move(cl)};
        }
    }
    if (closed_sl->fields.count > opts.max_struct_fields) return {AbstractValue::shaped(closed_sl), std::move(cl)};
    std::vector<ShapedField> known;
    for (size_t i = 0; i < n; ++i) {
        if (!is_trivial_unknown(*live_vals[i])) known.emplace_back(static_cast<uint32_t>(i), *live_vals[i]);
    }
    return {AbstractValue::shaped(closed_sl, std::move(known)), std::move(cl)};
}

AbstractValue merge_branch_stacks(ShapeArena& shapes, const ConstPropOptions& opts,
                                  FrameStack& dst, const FrameStack& t_fs, const FrameStack& e_fs,
                                  const AbstractValue& t_val, const AbstractValue& e_val,
                                  EscapeSink* sink) {
    const auto tf_flow = t_fs.cur().flow, ef_flow = e_fs.cur().flow;
    const size_t n = std::min({dst.frames.size(), t_fs.frames.size(), e_fs.frames.size()});
    AbstractValue merged_brk = join_values(shapes, opts, t_fs.cur().break_acc, e_fs.cur().break_acc, 0, sink);
    std::unordered_set<uint64_t> bad_new_slots;

    const bool t_exits_to_parent = (tf_flow != FlowState::Unreachable) || !t_fs.cur().break_acc.is_bottom();
    const bool e_exits_to_parent = (ef_flow != FlowState::Unreachable) || !e_fs.cur().break_acc.is_bottom();

    // 1. Merge ancestor frames frames[0..n-2] orthogonally to top-frame fallthrough.
    for (size_t fi = 0; fi + 1 < n; ++fi) {
        const uint32_t pre_alloc_id = dst.frames[fi].next_alloc_id;
        if (t_exits_to_parent && e_exits_to_parent) {
            dst.frames[fi] = join_frame_env(shapes, opts, pre_alloc_id,
                                            t_fs.frames[fi], e_fs.frames[fi],
                                            false, merged_brk, bad_new_slots, sink);
        } else if (t_exits_to_parent) {
            dst.frames[fi] = t_fs.frames[fi];
            merge_frame_meta(dst.frames[fi], e_fs.frames[fi]);
        } else if (e_exits_to_parent) {
            dst.frames[fi] = e_fs.frames[fi];
            merge_frame_meta(dst.frames[fi], t_fs.frames[fi]);
        } else {
            merge_frame_meta(dst.frames[fi], t_fs.frames[fi]);
            merge_frame_meta(dst.frames[fi], e_fs.frames[fi]);
        }
    }

    auto sanitize_ret = [&](AbstractValue v) -> AbstractValue {
        if (const auto* ss = std::get_if<SymbolicSlot>(&v.data);
            ss && bad_new_slots.contains((uint64_t(ss->frame_id) << 32) | ss->alloc_id)) {
            if (sink) sink->mark_value_escaped(v);
            return AbstractValue::shaped(sl_of(shapes.pointer_shape));
        }
        return v;
    };

    // 2. Merge top frame frames[n-1] according to (tf_flow, ef_flow).
    const size_t top = n - 1;
    if (tf_flow == FlowState::Normal && ef_flow == FlowState::Normal) {
        const uint32_t pre_alloc_id = dst.frames[top].next_alloc_id;
        dst.frames[top] = join_frame_env(shapes, opts, pre_alloc_id,
                                         t_fs.frames[top], e_fs.frames[top],
                                         true, merged_brk, bad_new_slots, sink);
        dst.frames[top].flow = FlowState::Normal;
        return sanitize_ret(join_values(shapes, opts, t_val, e_val, 0, sink));
    }
    if (tf_flow == FlowState::Normal) {
        dst.frames[top] = t_fs.frames[top];
        merge_frame_meta(dst.frames[top], e_fs.frames[top]);
        dst.frames[top].break_acc = std::move(merged_brk);
        dst.frames[top].flow = FlowState::Normal;
        return sanitize_ret(t_val);
    }
    if (ef_flow == FlowState::Normal) {
        dst.frames[top] = e_fs.frames[top];
        merge_frame_meta(dst.frames[top], t_fs.frames[top]);
        dst.frames[top].break_acc = std::move(merged_brk);
        dst.frames[top].flow = FlowState::Normal;
        return sanitize_ret(e_val);
    }
    // Neither arm falls through (Broke/Unreachable combinations).
    merge_frame_meta(dst.frames[top], t_fs.frames[top]);
    merge_frame_meta(dst.frames[top], e_fs.frames[top]);
    dst.frames[top].break_acc = std::move(merged_brk);
    dst.frames[top].flow = (tf_flow == FlowState::Broke || ef_flow == FlowState::Broke)
                               ? FlowState::Broke
                               : FlowState::Unreachable;
    return AbstractValue::bottom();
}

bool abstract_values_equal(const ShapeArena& shapes, const AbstractValue& a, const AbstractValue& b) noexcept {
    if (a.data.index() != b.data.index()) return false;
    if (a.is_bottom() || a.is_top()) return true;
    if (const auto* ca = std::get_if<Value>(&a.data)) {
        const auto& cb = std::get<Value>(b.data);
        if (ca->shape_addr != cb.shape_addr) return false;
        const ShapeLayout* sl = sl_of(ca->shape_addr);
        if (!sl || sl->size == 0) return true;
        if (ca->ptr == cb.ptr) return true;
        return ca->ptr && cb.ptr && std::memcmp(ca->ptr, cb.ptr, sl->size) == 0;
    }
    if (const auto* fa = std::get_if<SymbolicFrame>(&a.data)) {
        const auto& fb = std::get<SymbolicFrame>(b.data);
        if (fa->frame_id != fb.frame_id) return false;
        if (fa->shape == fb.shape) return true;
        return fa->shape && fb.shape && same_complete_frame_shape(*fa->shape, *fb.shape);
    }
    if (const auto* sa = std::get_if<SymbolicSlot>(&a.data)) {
        return *sa == std::get<SymbolicSlot>(b.data);
    }
    if (const auto* aa = std::get_if<SymbolicAddr>(&a.data)) {
        return *aa == std::get<SymbolicAddr>(b.data);
    }
    if (const auto* pa = std::get_if<SymbolicProto>(&a.data)) {
        return *pa == std::get<SymbolicProto>(b.data);
    }
    const auto& sha = std::get<ShapedValue>(a.data);
    const auto& shb = std::get<ShapedValue>(b.data);
    if (sha.layout != shb.layout || sha.known_fields.size() != shb.known_fields.size()) return false;
    for (size_t i = 0; i < sha.known_fields.size(); ++i) {
        if (sha.known_fields[i].first != shb.known_fields[i].first ||
            !abstract_values_equal(shapes, sha.known_fields[i].second, shb.known_fields[i].second)) {
            return false;
        }
    }
    return true;
}

bool frame_stacks_equal(const ShapeArena& shapes, const FrameStack& a, const FrameStack& b) noexcept {
    if (a.frames.size() != b.frames.size()) return false;
    for (size_t fi = 0; fi < a.frames.size(); ++fi) {
        const FrameEnv &fa = a.frames[fi], &fb = b.frames[fi];
        if (fa.frame_id != fb.frame_id ||
            fa.has_untracked_layout != fb.has_untracked_layout ||
            fa.has_untracked_binds != fb.has_untracked_binds ||
            fa.has_external_effect != fb.has_external_effect ||
            (!fa.has_untracked_layout && (
                fa.dyn.open_shape.size != fb.dyn.open_shape.size ||
                fa.dyn.open_shape.align != fb.dyn.open_shape.align ||
                fa.dyn.peak_size != fb.dyn.peak_size)) ||
            fa.dyn.entries.size() != fb.dyn.entries.size() ||
            !abstract_values_equal(shapes, fa.break_acc, fb.break_acc)) {
            return false;
        }
        for (const FieldEntry& fea : fa.dyn.entries) {
            const FieldEntry* feb = fb.dyn.find_direct_slot(fea.offset());
            if (!feb || fea.sym != feb->sym || fea.state != feb->state ||
                fea.sub_shape_addr() != feb->sub_shape_addr() || fea.mutability() != feb->mutability()) {
                return false;
            }
            auto sa = fa.slot_vals.find(fea.offset()), sb = fb.slot_vals.find(fea.offset());
            if ((sa == fa.slot_vals.end()) != (sb == fb.slot_vals.end())) return false;
            if (sa != fa.slot_vals.end() && !abstract_values_equal(shapes, sa->second.value, sb->second.value)) {
                return false;
            }
        }
    }
    return true;
}

void join_loop_stacks(ShapeArena& shapes, const ConstPropOptions& opts,
                      FrameStack& dst, const FrameStack& back, bool widen,
                      EscapeSink* sink) {
    const size_t n = std::min(dst.frames.size(), back.frames.size());
    for (size_t fi = 0; fi < n; ++fi) {
        FrameEnv& df = dst.frames[fi];
        const FrameEnv& bf = back.frames[fi];
        df.next_alloc_id = std::max(df.next_alloc_id, bf.next_alloc_id);
        df.has_untracked_layout |= bf.has_untracked_layout;
        df.has_untracked_binds |= bf.has_untracked_binds;
        df.has_external_effect |= bf.has_external_effect;
        df.dyn.open_shape.size = std::max(df.dyn.open_shape.size, bf.dyn.open_shape.size);
        df.dyn.peak_size = std::max(df.dyn.peak_size, bf.dyn.peak_size);
        df.dyn.open_shape.align = std::max(df.dyn.open_shape.align, bf.dyn.open_shape.align);
        df.dyn.invalidate_open_shape_cache();
        df.invalidate_shape_cache();
        df.break_acc = join_values(shapes, opts, df.break_acc, bf.break_acc, 0, sink);

        std::vector<std::pair<uint64_t, uint64_t>> to_drop;
        for (const FieldEntry& dfe : df.dyn.entries) {
            const uint64_t off = dfe.offset();
            const FieldEntry* bfe = bf.dyn.find_direct_slot(off);
            auto ds = df.slot_vals.find(off); auto bs = bf.slot_vals.find(off);
            if (bfe && ds != df.slot_vals.end() && bs != bf.slot_vals.end() &&
                ds->second.alloc_id == bs->second.alloc_id &&
                dfe.sym == bfe->sym && dfe.state == bfe->state &&
                dfe.sub_shape_addr() == bfe->sub_shape_addr() && dfe.mutability() == bfe->mutability()) {
                AbstractValue joined = join_values(shapes, opts, ds->second.value, bs->second.value, 0, sink);
                if (widen && !abstract_values_equal(shapes, ds->second.value, joined)) {
                    if (sink) sink->mark_value_escaped(joined);
                    const ShapeLayout* sl = joined.shape_layout(shapes);
                    if (!sl) joined = AbstractValue::top();
                    else if (sl->size > 0) joined = AbstractValue::shaped(sl);
                }
                ds->second.value = std::move(joined);
            } else {
                df.has_untracked_layout = true;
                if (dfe.sym != 0 || (bfe && bfe->sym != 0)) df.has_untracked_binds = true;
                if (sink) {
                    if (ds != df.slot_vals.end()) sink->mark_value_escaped(ds->second.value);
                    if (bs != bf.slot_vals.end()) sink->mark_value_escaped(bs->second.value);
                }
                to_drop.emplace_back(off, dfe.sub_shape_addr());
            }
        }
        for (auto [off, sh] : to_drop) {
            df.drop_slot(off, sh);
        }
        for (const FieldEntry& bfe : bf.dyn.entries) {
            if (!df.dyn.find_direct_slot(bfe.offset())) {
                df.has_untracked_layout = true;
                if (bfe.sym != 0) df.has_untracked_binds = true;
                if (sink) {
                    if (auto bs = bf.slot_vals.find(bfe.offset()); bs != bf.slot_vals.end()) {
                        sink->mark_value_escaped(bs->second.value);
                    }
                }
            }
        }
    }
}

} // namespace Detail
} // namespace reverSilly::Lang::Opt
