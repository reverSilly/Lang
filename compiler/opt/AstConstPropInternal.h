#pragma once

#include "AstConstProp.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace reverSilly::Lang::Opt::Detail {

inline const Runtime::ShapeLayout* sl_of(uint64_t addr) noexcept {
    return reinterpret_cast<const Runtime::ShapeLayout*>(addr);
}
inline uint64_t addr_of(const Runtime::ShapeLayout* sl) noexcept {
    return reinterpret_cast<uint64_t>(sl);
}

inline AbstractValue weaken_to_shape(const Runtime::ShapeLayout* sl) {
    if (!sl) return AbstractValue::top();
    return sl->size == 0 ? AbstractValue::constant(Runtime::Value{addr_of(sl), nullptr})
                         : AbstractValue::shaped(sl);
}

inline bool is_plain_shaped(const AbstractValue& v, const Runtime::ShapeLayout* sl) noexcept {
    if (!sl) return v.is_top();
    if (sl->size == 0) {
        const auto* cv = std::get_if<Runtime::Value>(&v.data);
        return cv && cv->shape_addr == addr_of(sl) && cv->ptr == nullptr;
    }
    const auto* sv = std::get_if<ShapedValue>(&v.data);
    return sv && sv->layout == sl && sv->known_fields.empty() && sv->lost_origins.empty();
}

template <typename T>
AbstractValue push_const(Utility::VirtualStack& pool, uint64_t shape_addr, T val) {
    try {
        return AbstractValue::constant(Runtime::Value{shape_addr, pool.push(&val, sizeof(T), alignof(T))});
    } catch (const std::runtime_error&) {
        return AbstractValue::shaped(sl_of(shape_addr));
    }
}

template <typename T>
std::optional<T> read_const(const AbstractValue& av, uint64_t expected_shape) noexcept {
    const auto* cv = std::get_if<Runtime::Value>(&av.data);
    if (!cv || cv->shape_addr != expected_shape || !cv->ptr) return std::nullopt;
    T out{};
    std::memcpy(&out, cv->ptr, sizeof(T));
    return out;
}

AbstractValue persist_val(const Runtime::RuntimeContext& rt, Utility::VirtualStack& pool, Runtime::Value v);
bool is_host_ptr_field(const Runtime::ShapeArena& shapes, uint64_t parent_shape, uint64_t offset) noexcept;
using SlotKey = uint64_t;

inline constexpr SlotKey make_slot_key(uint32_t frame_id, uint32_t alloc_id) noexcept {
    return (static_cast<uint64_t>(frame_id) << 32) | static_cast<uint64_t>(alloc_id);
}
inline constexpr SlotKey make_frame_key(uint32_t frame_id) noexcept {
    return make_slot_key(frame_id, 0);
}
inline constexpr uint32_t slot_key_frame(SlotKey k) noexcept {
    return static_cast<uint32_t>(k >> 32);
}
inline constexpr uint32_t slot_key_alloc(SlotKey k) noexcept {
    return static_cast<uint32_t>(k);
}

struct EscapeSink {
    // Frame-level escape/loss uses alloc_id == 0 (next_alloc_id starts at 1).
    std::unordered_set<SlotKey> escaped;
    std::unordered_set<SlotKey> lost_provenance;
    std::unordered_set<SlotKey> live_slots;
    std::unordered_set<uint32_t> live_frames;
    std::unordered_map<SlotKey, std::unordered_set<SlotKey>> deps;
    std::unordered_set<const Ast::Expr*> escaped_protos;
    std::vector<const Ast::Expr*> escaped_proto_queue;
    const Runtime::ShapeArena* shapes = nullptr;
    const Runtime::ProtoDescArena* proto_descs = nullptr;

    void mark_frame_escaped(uint32_t fid);
    void mark_slot_escaped(SlotKey k);
    void mark_frame_lost_provenance(uint32_t fid);
    void mark_slot_lost_provenance(SlotKey k);
    void mark_slot_live(SlotKey k) { live_slots.insert(k); }
    void mark_frame_live(uint32_t fid) { live_frames.insert(fid); }
    void mark_proto_escaped(const Ast::Expr* ast) {
        if (ast && escaped_protos.insert(ast).second) {
            escaped_proto_queue.push_back(ast);
        }
    }
    void record_store(SlotKey dst, const AbstractValue& val);
    bool is_frame_escaped(uint32_t fid) const noexcept { return escaped.contains(make_frame_key(fid)); }
    bool is_slot_escaped(SlotKey k) const noexcept {
        return escaped.contains(k) || is_frame_escaped(slot_key_frame(k));
    }
    bool is_frame_lost_provenance(uint32_t fid) const noexcept {
        return lost_provenance.contains(make_frame_key(fid));
    }
    bool is_slot_lost_provenance(SlotKey k) const noexcept {
        return lost_provenance.contains(k) || is_frame_lost_provenance(slot_key_frame(k));
    }
    bool is_slot_aliased_or_escaped(SlotKey k) const noexcept {
        return is_slot_escaped(k) || is_slot_lost_provenance(k);
    }
    bool is_slot_dead(SlotKey k) const noexcept {
        return !live_slots.contains(k) && !live_frames.contains(slot_key_frame(k)) &&
               !is_slot_escaped(k) && !is_slot_lost_provenance(k);
    }
    void mark_value_escaped(const AbstractValue& v);
    void mark_value_lost_provenance(const AbstractValue& v);
};

AbstractValue field_at_idx(const AbstractValue& av, Runtime::ShapeArena& shapes,
                           const Runtime::ShapeLayout* sl, uint32_t idx,
                           EscapeSink* sink = nullptr);
AbstractValue read_field_at(const AbstractValue& root, Runtime::ShapeArena& shapes,
                            const std::vector<uint32_t>& path,
                            EscapeSink* sink = nullptr);
AbstractValue write_field_at(Utility::VirtualStack& pool, const ConstPropOptions& opts,
                             const AbstractValue& root, Runtime::ShapeArena& shapes,
                             const std::vector<uint32_t>& path, const AbstractValue& new_val,
                             size_t depth = 0, EscapeSink* sink = nullptr);

bool same_complete_frame_shape(const AbstractFrameShape& sa, const AbstractFrameShape& sb) noexcept;
bool same_bound_frame_shape(const AbstractFrameShape& sa, const AbstractFrameShape& sb) noexcept;
bool abstract_values_equal(const Runtime::ShapeArena& shapes, const AbstractValue& a, const AbstractValue& b) noexcept;
AbstractValue join_values(Runtime::ShapeArena& shapes, const ConstPropOptions& opts,
                          const AbstractValue& a, const AbstractValue& b, size_t depth = 0,
                          EscapeSink* sink = nullptr);

enum class FlowState : uint8_t { Normal, Broke, Unreachable };

struct AbstractSlot {
    uint32_t alloc_id = 0;
    AbstractValue value = AbstractValue::bottom();
};

struct FrameEnv : AbstractFrameShape {
    uint32_t frame_id = 0;
    uint32_t next_alloc_id = 1;
    // Parallel to dyn.entries: slot_vals[i] stores the abstract slot for dyn.entries[i].
    std::vector<AbstractSlot> slot_vals;
    FlowState flow = FlowState::Normal;
    AbstractValue break_acc = AbstractValue::bottom();
    mutable std::shared_ptr<const AbstractFrameShape> cached_shape_;

    AbstractSlot* find_slot_val(uint64_t offset) noexcept {
        auto idx = dyn.find_offset_idx(offset);
        return idx ? &slot_vals[*idx] : nullptr;
    }
    const AbstractSlot* find_slot_val(uint64_t offset) const noexcept {
        auto idx = dyn.find_offset_idx(offset);
        return idx ? &slot_vals[*idx] : nullptr;
    }
    AbstractSlot& slot_for(const Runtime::FieldEntry& fe) noexcept {
        return slot_vals[static_cast<size_t>(&fe - dyn.entries.data())];
    }
    const AbstractSlot& slot_for(const Runtime::FieldEntry& fe) const noexcept {
        return slot_vals[static_cast<size_t>(&fe - dyn.entries.data())];
    }

    bool is_closed_world() const noexcept { return is_complete(); }
    void invalidate_shape_cache() noexcept { cached_shape_.reset(); }
    std::shared_ptr<const AbstractFrameShape> snapshot_shape() const {
        if (!cached_shape_) {
            cached_shape_ = std::make_shared<const AbstractFrameShape>(
                static_cast<const AbstractFrameShape&>(*this));
        }
        return cached_shape_;
    }

    uint64_t alloc_slot(uint64_t shape_addr, Runtime::SlotState state, bool is_mut,
                        AbstractValue val, uint32_t& out_alloc_id);
    void alloc_unknown_placeholder();
    bool drop_slot(uint64_t offset, uint64_t expected_shape_addr);
    bool has_external_effect = false;
    uint32_t min_mutated_depth = UINT32_MAX;
    void clobber_all(EscapeSink* sink = nullptr);
    bool needs_weaken_mut() const noexcept;
    void weaken_mut_slots(const Runtime::ShapeArena& shapes, EscapeSink* sink = nullptr);
};

inline bool frame_meta_would_change(const FrameEnv& d, const FrameEnv& o) noexcept {
    return o.next_alloc_id > d.next_alloc_id ||
           o.dyn.peak_size > d.dyn.peak_size ||
           o.dyn.open_shape.align > d.dyn.open_shape.align ||
           (o.has_untracked_layout && !d.has_untracked_layout) ||
           (o.has_untracked_binds && !d.has_untracked_binds) ||
           (o.has_external_effect && !d.has_external_effect) ||
           o.min_mutated_depth < d.min_mutated_depth;
}

struct FrameStack {
    std::vector<std::shared_ptr<FrameEnv>> frames;

    FrameEnv& detach(size_t idx) {
        auto& p = frames[idx];
        if (p.use_count() > 1) p = std::make_shared<FrameEnv>(*p);
        return *p;
    }
    const FrameEnv& frame(size_t idx) const noexcept { return *frames[idx]; }
    FrameEnv& frame_mut(size_t idx) { return detach(idx); }
    const FrameEnv& cur() const noexcept { return *frames.back(); }
    FrameEnv& cur_mut() { return detach(frames.size() - 1); }
    void push_frame(FrameEnv env) {
        frames.push_back(std::make_shared<FrameEnv>(std::move(env)));
    }
    FrameEnv pop_frame() {
        std::shared_ptr<FrameEnv> p = std::move(frames.back());
        frames.pop_back();
        if (p.use_count() == 1) return std::move(*p);
        return *p;
    }
    const FrameEnv* find(uint32_t fid) const noexcept {
        for (size_t i = frames.size(); i-- > 0;)
            if (frames[i]->frame_id == fid) return frames[i].get();
        return nullptr;
    }
    FrameEnv* find_mut(uint32_t fid) {
        for (size_t i = frames.size(); i-- > 0;)
            if (frames[i]->frame_id == fid) return &detach(i);
        return nullptr;
    }
    void mark_external_effect() {
        if (!frames.empty() && !frames.back()->has_external_effect) {
            cur_mut().has_external_effect = true;
        }
    }
    void mark_outer_mutation(uint32_t target_fid) {
        size_t target_idx = frames.size();
        for (size_t i = frames.size(); i-- > 0;) {
            if (frames[i]->frame_id == target_fid) { target_idx = i; break; }
        }
        if (target_idx == frames.size()) {
            mark_external_effect();
            return;
        }
        const uint32_t d = static_cast<uint32_t>(target_idx);
        for (size_t i = frames.size(); i-- > target_idx + 1;) {
            if (frames[i]->min_mutated_depth > d) detach(i).min_mutated_depth = d;
        }
    }
    void clobber_all_frames(EscapeSink* sink = nullptr) {
        for (size_t i = 0; i < frames.size(); ++i) {
            FrameEnv& f = detach(i);
            f.has_external_effect = true;
            f.clobber_all(sink);
        }
    }
    void clobber_escaped_frames(const Runtime::ShapeArena& shapes, EscapeSink* sink = nullptr) {
        if (!sink || frames.empty()) {
            clobber_all_frames(sink);
            return;
        }
        sink->mark_frame_escaped(frames.back()->frame_id);
        std::vector<bool> full_clobbered(frames.size(), false);
        bool changed = true;
        while (changed) {
            changed = false;
            const size_t before_esc = sink->escaped.size();
            for (size_t idx = frames.size(); idx-- > 0;) {
                const FrameEnv& cf = *frames[idx];
                if (sink->is_frame_escaped(cf.frame_id)) {
                    if (!full_clobbered[idx]) {
                        full_clobbered[idx] = true;
                        FrameEnv& f = detach(idx);
                        f.has_external_effect = true;
                        f.clobber_all(sink);
                        changed = true;
                    }
                    continue;
                }
                bool any_slot_esc = false;
                for (const auto& slot : cf.slot_vals) {
                    if (sink->is_slot_aliased_or_escaped(make_slot_key(cf.frame_id, slot.alloc_id))) {
                        any_slot_esc = true;
                        break;
                    }
                }
                if (any_slot_esc) {
                    FrameEnv& f = detach(idx);
                    f.has_external_effect = true;
                    f.has_untracked_layout = true;
                    f.has_untracked_binds = true;
                    f.invalidate_shape_cache();
                    for (auto& slot : f.slot_vals) {
                        if (sink->is_slot_aliased_or_escaped(make_slot_key(f.frame_id, slot.alloc_id))) {
                            sink->mark_value_escaped(slot.value);
                            slot.value = weaken_to_shape(slot.value.shape_layout(shapes));
                        }
                    }
                }
            }
            if (sink->escaped.size() != before_esc) changed = true;
        }
    }
    void weaken_all_mut(const Runtime::ShapeArena& shapes, EscapeSink* sink = nullptr) {
        for (size_t i = 0; i < frames.size(); ++i) {
            if (frames[i]->needs_weaken_mut()) detach(i).weaken_mut_slots(shapes, sink);
        }
    }
};

struct CloseOutcome {
    AbstractValue value = AbstractValue::top();
    Runtime::DynamicFrame::ClosedLayout closed{};
};

CloseOutcome close_static_frame(Runtime::RuntimeContext& rt, Utility::VirtualStack& pool,
                                const ConstPropOptions& opts, const FrameEnv& frame);

AbstractValue merge_branch_stacks(Runtime::ShapeArena& shapes, const ConstPropOptions& opts,
                                  FrameStack& dst, const FrameStack& t_fs, const FrameStack& e_fs,
                                  const AbstractValue& t_val, const AbstractValue& e_val,
                                  EscapeSink* sink = nullptr);
bool frame_stacks_equal(const Runtime::ShapeArena& shapes, const FrameStack& a, const FrameStack& b) noexcept;
void join_loop_stacks(Runtime::ShapeArena& shapes, const ConstPropOptions& opts,
                      FrameStack& dst, const FrameStack& back, bool widen,
                      EscapeSink* sink = nullptr);

enum class SlotAccessKind : uint8_t { None, Op };

struct ExprRecord {
    bool visited = false;
    AbstractValue summary = AbstractValue::bottom();
    bool pure = true;
    bool may_trap_self = false;
    struct SlotTargetSet {
        std::vector<SlotKey> slots;
        bool unknown = false;

        void record_slot(SlotKey k, EscapeSink& escape) {
            if (unknown) {
                escape.mark_slot_live(k);
                return;
            }
            for (SlotKey existing : slots) {
                if (existing == k) return;
            }
            if (slots.size() >= 8) {
                unknown = true;
                for (SlotKey existing : slots) escape.mark_slot_live(existing);
                escape.mark_slot_live(k);
                slots.clear();
                return;
            }
            slots.push_back(k);
        }

        void record_unknown(EscapeSink& escape) {
            unknown = true;
            for (SlotKey existing : slots) escape.mark_slot_live(existing);
            slots.clear();
        }
    };

    SlotAccessKind slot_access = SlotAccessKind::None;
    SlotTargetSet targets;
    std::vector<SlotTargetSet> seed_sites;

    void record_slot_op(SlotKey k, EscapeSink& escape) {
        slot_access = SlotAccessKind::Op;
        targets.record_slot(k, escape);
    }

    void record_slot_op_unknown(EscapeSink& escape) {
        slot_access = SlotAccessKind::Op;
        targets.record_unknown(escape);
    }
};

struct RewritePlan {
    std::unordered_map<const Ast::Expr*, ExprRecord> records;
    EscapeSink escape;
};

struct RewriteOutcome {
    Ast::ExprPtr root;
    bool changed = false;
    std::unordered_map<const Ast::Expr*, Ast::ExprPtr> memo;
};

RewriteOutcome rewrite_ast(const Runtime::RuntimeContext& rt,
                           const std::unordered_map<const Ast::Expr*, ExprRecord>& records,
                           const EscapeSink& escape,
                           ConstPropStats& stats,
                           const Ast::ExprPtr& root);

} // namespace reverSilly::Lang::Opt::Detail
