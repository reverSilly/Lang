#pragma once

#include "AstConstProp.h"

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace reverSilly::Lang::Opt::Detail {

using namespace Runtime;

inline const ShapeLayout* shape_ptr_of(uint64_t addr) noexcept {
    return reinterpret_cast<const ShapeLayout*>(addr);
}

inline uint64_t shape_addr_of(const ShapeLayout* sl) noexcept {
    return reinterpret_cast<uint64_t>(sl);
}

// ============================================================================
// Constant Byte Pool & Field Access Helpers
// ============================================================================

AbstractValue persist_value(const RuntimeContext& rt, Utility::VirtualStack& pool, Value v);

template <typename T>
AbstractValue make_const_scalar(Utility::VirtualStack& pool,
                                uint64_t shape_addr, T val) {
    try {
        uint8_t* dst = pool.push(&val, sizeof(T), alignof(T));
        return AbstractValue::constant(Value{shape_addr, dst});
    } catch (const std::runtime_error&) {
        return AbstractValue::shaped(shape_ptr_of(shape_addr));
    }
}

AbstractValue make_unit(const RuntimeContext& rt) noexcept;
AbstractValue make_raw1(const RuntimeContext& rt, Utility::VirtualStack& pool, bool b);
AbstractValue make_null_ptr(const RuntimeContext& rt, Utility::VirtualStack& pool);
AbstractValue make_shape_ptr(const RuntimeContext& rt, Utility::VirtualStack& pool,
                             const ShapeLayout* sl);

bool is_all_unknown_shaped(const AbstractValue& v) noexcept;
Value slice_const_field(Value base, const FieldEntry& fe) noexcept;

AbstractValue read_field_at(const AbstractValue& root, const std::vector<uint32_t>& path,
                            size_t depth = 0);

AbstractValue write_field_at(const RuntimeContext& rt, Utility::VirtualStack& pool,
                             const ConstPropOptions& opts,
                             const AbstractValue& root, const std::vector<uint32_t>& path,
                             const AbstractValue& new_val, size_t depth = 0);

AbstractValue join_values(const ShapeArena& shapes, const ConstPropOptions& opts,
                          const AbstractValue& a, const AbstractValue& b, size_t depth = 0);

// ============================================================================
// Frame Environment & FlowState
// ============================================================================

enum class FlowState : uint8_t {
    Normal,
    Broke,
    Diverged,
};

struct SlotEntry {
    uint32_t alloc_seq = 0; // Monotonic per-frame allocation sequence (mirrors DynamicFrame::offset)
    SymbolId sym = 0;       // 0 = unbound anonymous slot
    bool is_live = false;
    bool is_mut = false;
    AbstractValue value = AbstractValue::bottom();
};

struct FrameEnv {
    enum class Mode : uint8_t { Static, Dynamic };

    uint32_t frame_id = 0;
    uint32_t next_slot_id = 0;
    uint32_t next_alloc_seq = 0;
    Mode mode = Mode::Static;
    std::unordered_map<uint32_t, SlotEntry> slots;
    std::unordered_map<SymbolId, uint32_t> field_map;
    FlowState flow = FlowState::Normal;
    AbstractValue break_acc = AbstractValue::bottom();

    uint32_t alloc_slot(bool is_live, bool is_mut, AbstractValue val);
    void drop_slot(uint32_t slot_id);
    void clobber_all();
    void weaken_mut_slots_keep_shape(const ShapeArena& shapes);
};

struct FrameStack {
    std::vector<FrameEnv> active_frames;
    uint32_t next_frame_id = 1;

    FrameEnv& current() { return active_frames.back(); }
    const FrameEnv& current() const { return active_frames.back(); }
    FrameEnv* find(uint32_t fid);
    void weaken_all_mut_slots(const ShapeArena& shapes);
};

AbstractValue close_static_frame(RuntimeContext& rt, Utility::VirtualStack& pool,
                                 const ConstPropOptions& opts, const FrameEnv& frame);

AbstractValue merge_branch_stacks(const ShapeArena& shapes, const ConstPropOptions& opts,
                                  FrameStack& dst, const FrameStack& then_fs,
                                  const FrameStack& else_fs,
                                  const AbstractValue& then_val,
                                  const AbstractValue& else_val);

// ============================================================================
// AST Structural Utilities
// ============================================================================

struct BodyScanInfo {
    bool has_direct_bind = false;
    bool has_eval_or_branch = false;
};

size_t count_expr_nodes(const Ast::Expr* expr, size_t limit);
BodyScanInfo scan_proto_body(const Ast::Expr* expr);
void collect_ast_protos(const Ast::Expr* expr, std::vector<const Ast::Expr*>& out,
                        std::unordered_set<const Ast::Expr*>& seen_exprs,
                        std::unordered_set<const Ast::Expr*>& seen_protos);

} // namespace reverSilly::Lang::Opt::Detail
