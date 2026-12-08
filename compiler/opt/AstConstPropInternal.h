#pragma once

#include "AstConstProp.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace reverSilly::Lang::Opt::Detail {

inline const Runtime::ShapeLayout* sl_of(uint64_t addr) noexcept {
    return reinterpret_cast<const Runtime::ShapeLayout*>(addr);
}
inline uint64_t addr_of(const Runtime::ShapeLayout* sl) noexcept {
    return reinterpret_cast<uint64_t>(sl);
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
AbstractValue field_at_idx(const AbstractValue& av, Runtime::ShapeArena& shapes,
                           const Runtime::ShapeLayout* sl, uint32_t idx);
AbstractValue read_field_at(const AbstractValue& root, Runtime::ShapeArena& shapes,
                            const std::vector<uint32_t>& path);
AbstractValue write_field_at(Utility::VirtualStack& pool, const ConstPropOptions& opts,
                             const AbstractValue& root, Runtime::ShapeArena& shapes,
                             const std::vector<uint32_t>& path, const AbstractValue& new_val,
                             size_t depth = 0);

bool same_complete_frame_shape(const AbstractFrameShape& sa, const AbstractFrameShape& sb) noexcept;
bool abstract_values_equal(const Runtime::ShapeArena& shapes, const AbstractValue& a, const AbstractValue& b) noexcept;
AbstractValue join_values(Runtime::ShapeArena& shapes, const ConstPropOptions& opts,
                          const AbstractValue& a, const AbstractValue& b, size_t depth = 0);

enum class FlowState : uint8_t { Normal, Broke, Diverged };

struct AbstractSlot {
    uint32_t alloc_id = 0;
    AbstractValue value = AbstractValue::bottom();
};

struct FrameEnv : AbstractFrameShape {
    uint32_t frame_id = 0;
    uint32_t next_alloc_id = 1;
    std::unordered_map<uint64_t, AbstractSlot> slot_vals;
    FlowState flow = FlowState::Normal;
    AbstractValue break_acc = AbstractValue::bottom();

    bool is_closed_world() const noexcept { return is_complete(); }

    uint64_t alloc_slot(uint64_t shape_addr, Runtime::SlotState state, bool is_mut,
                        AbstractValue val, uint32_t& out_alloc_id);
    void alloc_unknown_placeholder();
    bool drop_slot(uint64_t offset, uint64_t expected_shape_addr);
    void clobber_all();
    void weaken_mut_slots(const Runtime::ShapeArena& shapes);
};

struct FrameStack {
    std::vector<FrameEnv> frames;

    FrameEnv& cur() { return frames.back(); }
    const FrameEnv& cur() const { return frames.back(); }
    FrameEnv* find(uint32_t fid) {
        for (auto it = frames.rbegin(); it != frames.rend(); ++it)
            if (it->frame_id == fid) return &(*it);
        return nullptr;
    }
    const FrameEnv* find(uint32_t fid) const {
        for (auto it = frames.rbegin(); it != frames.rend(); ++it)
            if (it->frame_id == fid) return &(*it);
        return nullptr;
    }
    void clobber_all_frames() { for (auto& f : frames) f.clobber_all(); }
    void weaken_all_mut(const Runtime::ShapeArena& shapes) { for (auto& f : frames) f.weaken_mut_slots(shapes); }
};

struct CloseOutcome {
    AbstractValue value = AbstractValue::top();
    Runtime::DynamicFrame::ClosedLayout closed{};
};

CloseOutcome close_static_frame(Runtime::RuntimeContext& rt, Utility::VirtualStack& pool,
                                const ConstPropOptions& opts, const FrameEnv& frame);

AbstractValue merge_branch_stacks(Runtime::ShapeArena& shapes, const ConstPropOptions& opts,
                                  FrameStack& dst, const FrameStack& t_fs, const FrameStack& e_fs,
                                  const AbstractValue& t_val, const AbstractValue& e_val);
bool frame_stacks_equal(const Runtime::ShapeArena& shapes, const FrameStack& a, const FrameStack& b) noexcept;
void join_loop_stacks(Runtime::ShapeArena& shapes, const ConstPropOptions& opts,
                      FrameStack& dst, const FrameStack& back, bool widen);

enum class BranchDec : uint8_t { Unvisited, FoldToThen, FoldToElse, KeepOriginal };

struct ExprRecord {
    bool visited = false;
    AbstractValue summary = AbstractValue::bottom();
    bool pure = true;
    BranchDec branch_dec = BranchDec::Unvisited;
    bool cond_raw1 = true;
    bool then_proto = true;
    bool else_proto = true;
};

struct RewriteOutcome {
    Ast::ExprPtr root;
    bool changed = false;
    std::unordered_map<const Ast::Expr*, Ast::ExprPtr> memo;
};

RewriteOutcome rewrite_ast(const Runtime::RuntimeContext& rt,
                           const std::unordered_map<const Ast::Expr*, ExprRecord>& records,
                           ConstPropStats& stats,
                           const Ast::ExprPtr& root);

} // namespace reverSilly::Lang::Opt::Detail
