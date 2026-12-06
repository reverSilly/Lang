#include "AstConstProp.h"

#include "../runtime/AstValueBridge.h"
#include "../runtime/PureOps.h"
#include "../utility/Overloaded.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <optional>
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
        [](const ShapedValue& sv) -> const ShapeLayout* { return sv.layout; },
    }, data);
}

namespace {

inline const ShapeLayout* sl_of(uint64_t addr) noexcept { return reinterpret_cast<const ShapeLayout*>(addr); }
inline uint64_t addr_of(const ShapeLayout* sl) noexcept { return reinterpret_cast<uint64_t>(sl); }

// ============================================================================
// 1. Constant Pool, Scalar Codec & Field Helpers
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

template <typename T>
AbstractValue push_const(Utility::VirtualStack& pool, uint64_t shape_addr, T val) {
    try {
        return AbstractValue::constant(Value{shape_addr, pool.push(&val, sizeof(T), alignof(T))});
    } catch (const std::runtime_error&) {
        return AbstractValue::shaped(sl_of(shape_addr));
    }
}

template <typename T>
std::optional<T> read_const(const AbstractValue& av, uint64_t expected_shape) noexcept {
    const auto* cv = std::get_if<Value>(&av.data);
    if (!cv || cv->shape_addr != expected_shape || !cv->ptr) return std::nullopt;
    T out{};
    std::memcpy(&out, cv->ptr, sizeof(T));
    return out;
}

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

bool is_host_ptr_field(const ShapeArena& shapes, uint64_t parent_shape, uint64_t offset) noexcept {
    if (parent_shape == shapes.pointer_shape) {
        return offset == offsetof(PointerLayout, addr) || offset == offsetof(PointerLayout, shape_ptr);
    }
    if (parent_shape == shapes.field_map_shape) {
        return offset == offsetof(FieldMapInline, entries_ptr) || offset == offsetof(FieldMapInline, buckets_ptr);
    }
    return false;
}

AbstractValue field_at_idx(const AbstractValue& av, const ShapeArena& shapes, const ShapeLayout* sl, uint32_t idx) {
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
            if (fe.offset() == offsetof(PointerLayout, addr)) return AbstractValue::sym_addr(nullptr);
            if (fe.offset() == offsetof(PointerLayout, shape_ptr)) return AbstractValue::sym_addr(ss->target_shape);
        } else if (std::holds_alternative<SymbolicFrame>(av.data)) {
            if (fe.offset() == offsetof(PointerLayout, addr)) return AbstractValue::sym_addr(nullptr);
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

AbstractValue read_field_at(const AbstractValue& root, const ShapeArena& shapes,
                            const std::vector<uint32_t>& path) {
    AbstractValue cur = root;
    for (uint32_t idx : path) {
        cur = field_at_idx(cur, shapes, cur.shape_layout(shapes), idx);
        if (cur.is_top()) break;
    }
    return cur;
}

void set_sparse_field(std::vector<std::pair<uint32_t, AbstractValue>>& known,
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

AbstractValue write_field_at(Utility::VirtualStack& pool, const ConstPropOptions& opts,
                             const AbstractValue& root, const ShapeArena& shapes,
                             const std::vector<uint32_t>& path, const AbstractValue& new_val,
                             size_t depth = 0) {
    if (depth >= path.size()) return new_val;
    const ShapeLayout* sl = root.shape_layout(shapes);
    const uint32_t idx = path[depth];
    if (!sl || idx >= sl->fields.count) return AbstractValue::top();

    const FieldEntry& fe = sl->fields.entries_begin()[idx];
    AbstractValue sub_next = write_field_at(pool, opts, field_at_idx(root, shapes, sl, idx), shapes, path, new_val, depth + 1);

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
        return AbstractValue::shaped(sl);
    }
    std::vector<std::pair<uint32_t, AbstractValue>> known;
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

AbstractValue join_values(const ShapeArena& shapes, const ConstPropOptions& opts,
                          const AbstractValue& a, const AbstractValue& b, size_t depth = 0) {
    if (a.is_bottom()) return b;
    if (b.is_bottom()) return a;
    if (a.is_top() || b.is_top()) return AbstractValue::top();

    const ShapeLayout* sl = a.shape_layout(shapes);
    if (!sl || sl != b.shape_layout(shapes)) return AbstractValue::top();
    if (sl->size == 0) return AbstractValue::constant(Value{addr_of(sl), nullptr});

    if (const auto* fa = std::get_if<SymbolicFrame>(&a.data)) {
        const auto* fb = std::get_if<SymbolicFrame>(&b.data);
        return (fb && *fa == *fb) ? a : AbstractValue::shaped(sl);
    }
    if (const auto* pa = std::get_if<SymbolicSlot>(&a.data)) {
        const auto* pb = std::get_if<SymbolicSlot>(&b.data);
        return (pb && *pa == *pb) ? a : AbstractValue::shaped(sl);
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
        return AbstractValue::shaped(sl);
    }

    // Unified sparse field-wise intersection across Value / ShapedValue combinations.
    std::vector<std::pair<uint32_t, AbstractValue>> known;
    auto merge_idx = [&](uint32_t idx) {
        AbstractValue fj = join_values(shapes, opts, field_at_idx(a, shapes, sl, idx), field_at_idx(b, shapes, sl, idx), depth + 1);
        if (!is_trivial_unknown(fj)) known.emplace_back(idx, std::move(fj));
    };
    if (sa && sb) {
        for (size_t i = 0, j = 0; i < sa->known_fields.size() && j < sb->known_fields.size();) {
            if (sa->known_fields[i].first < sb->known_fields[j].first) ++i;
            else if (sa->known_fields[i].first > sb->known_fields[j].first) ++j;
            else { merge_idx(sa->known_fields[i].first); ++i; ++j; }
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
// 3. Frame Environment, Static Closure & Branch Merge
// ============================================================================

enum class FlowState : uint8_t { Normal, Broke, Diverged };

struct SlotEntry {
    uint32_t alloc_seq = 0;
    SymbolId sym = 0;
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

    uint32_t alloc_slot(bool is_live, bool is_mut, AbstractValue val) {
        uint32_t id = next_slot_id++;
        slots.emplace(id, SlotEntry{next_alloc_seq++, 0, is_live, is_mut, std::move(val)});
        return id;
    }

    void drop_slot(uint32_t sid) {
        auto it = slots.find(sid);
        if (it == slots.end()) return;
        if (it->second.sym != 0) {
            if (auto fit = field_map.find(it->second.sym); fit != field_map.end() && fit->second == sid) {
                field_map.erase(fit);
            }
        }
        slots.erase(it);
    }

    void clobber_all() { mode = Mode::Dynamic; slots.clear(); field_map.clear(); }

    void weaken_mut_slots(const ShapeArena& shapes) {
        for (auto& [_, e] : slots) {
            if (!e.is_mut) continue;
            const ShapeLayout* sl = e.value.shape_layout(shapes);
            e.value = !sl ? AbstractValue::top()
                          : (sl->size == 0 ? AbstractValue::constant(Value{addr_of(sl), nullptr})
                                           : AbstractValue::shaped(sl));
        }
    }
};

struct FrameStack {
    std::vector<FrameEnv> frames;
    uint32_t next_frame_id = 1;

    FrameEnv& cur() { return frames.back(); }
    const FrameEnv& cur() const { return frames.back(); }
    FrameEnv* find(uint32_t fid) {
        for (auto it = frames.rbegin(); it != frames.rend(); ++it) {
            if (it->frame_id == fid) return &(*it);
        }
        return nullptr;
    }
    // Two-tier soundness contract:
    // - clobber_all_frames: unknown Lang calls/blocks/drops may #write or #drop ancestor frames via __parent.
    // - weaken_all_mut: #write, FFI, and #resume cannot #drop active coroutine frames (Coroutine::drop_in_chain).
    void clobber_all_frames() {
        for (auto& f : frames) f.clobber_all();
    }
    void weaken_all_mut(const ShapeArena& shapes) {
        for (auto& f : frames) f.weaken_mut_slots(shapes);
    }
};

AbstractValue close_static_frame(RuntimeContext& rt, Utility::VirtualStack& pool,
                                 const ConstPropOptions& opts, const FrameEnv& frame) {
    if (frame.mode != FrameEnv::Mode::Static) return AbstractValue::top();
    std::vector<const SlotEntry*> live;
    for (const auto& [_, e] : frame.slots) {
        if (e.is_live && e.sym != 0) live.push_back(&e);
    }
    std::sort(live.begin(), live.end(), [](const SlotEntry* a, const SlotEntry* b) { return a->alloc_seq < b->alloc_seq; });

    std::vector<ShapeArena::FieldSpec> specs;
    specs.reserve(live.size());
    bool all_const = true;
    for (const SlotEntry* e : live) {
        const ShapeLayout* sl = e->value.shape_layout(rt.shapes);
        if (!sl) return AbstractValue::top();
        specs.push_back({e->sym, addr_of(sl), static_cast<uint8_t>(e->is_mut ? 1 : 0)});
        all_const = all_const && e->value.is_const();
    }

    uint64_t closed_addr = rt.shapes.intern_struct_auto(specs);
    const ShapeLayout* closed_sl = sl_of(closed_addr);
    if (closed_sl->size == 0) return AbstractValue::constant(Value{closed_addr, nullptr});
    if (all_const) {
        try {
            uint8_t* dst = pool.alloc(closed_sl->size, closed_sl->align);
            std::memset(dst, 0, closed_sl->size);
            const FieldEntry* arr = closed_sl->fields.entries_begin();
            for (uint32_t i = 0; i < closed_sl->fields.count; ++i) {
                const auto& cv = std::get<Value>(live[i]->value.data);
                if (const ShapeLayout* fsl = cv.shape(); fsl && fsl->size > 0 && cv.ptr) {
                    std::memcpy(dst + arr[i].offset(), cv.ptr, fsl->size);
                }
            }
            return AbstractValue::constant(Value{closed_addr, dst});
        } catch (const std::runtime_error&) {
            return AbstractValue::shaped(closed_sl);
        }
    }
    if (closed_sl->fields.count > opts.max_struct_fields) return AbstractValue::shaped(closed_sl);
    std::vector<std::pair<uint32_t, AbstractValue>> known;
    for (uint32_t i = 0; i < live.size(); ++i) {
        if (!is_trivial_unknown(live[i]->value)) known.emplace_back(i, live[i]->value);
    }
    return AbstractValue::shaped(closed_sl, std::move(known));
}

AbstractValue merge_branch_stacks(const ShapeArena& shapes, const ConstPropOptions& opts,
                                  FrameStack& dst, const FrameStack& t_fs, const FrameStack& e_fs,
                                  const AbstractValue& t_val, const AbstractValue& e_val) {
    const auto tf_flow = t_fs.cur().flow, ef_flow = e_fs.cur().flow;
    AbstractValue merged_brk = join_values(shapes, opts, t_fs.cur().break_acc, e_fs.cur().break_acc);
    if (tf_flow == FlowState::Normal && ef_flow != FlowState::Normal) {
        dst = t_fs; dst.cur().break_acc = std::move(merged_brk); return t_val;
    }
    if (ef_flow == FlowState::Normal && tf_flow != FlowState::Normal) {
        dst = e_fs; dst.cur().break_acc = std::move(merged_brk); return e_val;
    }
    if (tf_flow != FlowState::Normal && ef_flow != FlowState::Normal) {
        dst.cur().break_acc = std::move(merged_brk);
        dst.cur().flow = (tf_flow == FlowState::Broke || ef_flow == FlowState::Broke) ? FlowState::Broke : FlowState::Diverged;
        return AbstractValue::bottom();
    }

    const size_t n = std::min({dst.frames.size(), t_fs.frames.size(), e_fs.frames.size()});
    std::unordered_set<uint64_t> bad_new_slots;
    for (size_t fi = 0; fi < n; ++fi) {
        const uint32_t pre_sid = dst.frames[fi].next_slot_id;
        const FrameEnv &tf = t_fs.frames[fi], &ef = e_fs.frames[fi];
        FrameEnv out;
        out.frame_id = dst.frames[fi].frame_id;
        out.next_slot_id = std::max(tf.next_slot_id, ef.next_slot_id);
        out.next_alloc_seq = std::max(tf.next_alloc_seq, ef.next_alloc_seq);
        out.mode = (tf.mode == FrameEnv::Mode::Static && ef.mode == FrameEnv::Mode::Static &&
                    tf.slots.size() == ef.slots.size())
                       ? FrameEnv::Mode::Static : FrameEnv::Mode::Dynamic;
        out.break_acc = (fi + 1 == n) ? merged_brk : join_values(shapes, opts, tf.break_acc, ef.break_acc);

        for (const auto& [sid, ts] : tf.slots) {
            auto eit = ef.slots.find(sid);
            if (eit != ef.slots.end() && ts.is_live == eit->second.is_live &&
                ts.is_mut == eit->second.is_mut && ts.sym == eit->second.sym && ts.alloc_seq == eit->second.alloc_seq) {
                SlotEntry m = ts;
                m.value = join_values(shapes, opts, ts.value, eit->second.value);
                if (ts.sym != 0) out.field_map[ts.sym] = sid;
                out.slots.emplace(sid, std::move(m));
            } else {
                out.mode = FrameEnv::Mode::Dynamic;
                if (sid >= pre_sid) bad_new_slots.insert((uint64_t(out.frame_id) << 32) | sid);
            }
        }
        for (const auto& [sid, _] : ef.slots) {
            if (!tf.slots.contains(sid) && sid >= pre_sid) {
                bad_new_slots.insert((uint64_t(out.frame_id) << 32) | sid);
            }
        }
        dst.frames[fi] = std::move(out);
    }
    AbstractValue joined = join_values(shapes, opts, t_val, e_val);
    if (const auto* ss = std::get_if<SymbolicSlot>(&joined.data);
        ss && bad_new_slots.contains((uint64_t(ss->frame_id) << 32) | ss->slot_id)) {
        return AbstractValue::shaped(sl_of(shapes.pointer_shape));
    }
    return joined;
}

// ============================================================================
// 4. AST Structural Utilities
// ============================================================================

struct ScanResult { bool has_direct_bind = false; bool has_drop = false; };

ScanResult scan_expr(const Ast::Expr* root) {
    ScanResult res;
    if (!root) return res;
    std::unordered_set<const Ast::Expr*> seen;
    std::vector<std::pair<const Ast::Expr*, bool>> stk{{root, true}};
    while (!stk.empty()) {
        auto [e, direct] = stk.back();
        stk.pop_back();
        if (!e || !seen.insert(e).second) continue;
        if (const auto* ve = std::get_if<Ast::ValueExpr>(&e->node)) {
            if (const auto* ap = std::get_if<Ast::AstProtoVal>(&ve->value.data); ap && ap->ast) {
                stk.push_back({ap->ast.get(), false});
            }
        } else if (const auto* seq = std::get_if<Ast::SequenceExpr>(&e->node)) {
            for (const auto& i : seq->items) stk.push_back({i.get(), direct});
        } else if (const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node)) {
            if (direct && b->kind == Ast::BuiltinKind::Bind) res.has_direct_bind = true;
            if (b->kind == Ast::BuiltinKind::Drop) res.has_drop = true;
            for (const auto& a : b->args) stk.push_back({a.get(), direct});
        }
    }
    return res;
}

void collect_protos_val(const Ast::AstValue& av, std::vector<const Ast::Expr*>& out,
                        std::unordered_set<const Ast::Expr*>& seen) {
    if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av.data)) {
        if (ap->ast && seen.insert(ap->ast.get()).second) out.push_back(ap->ast.get());
    } else if (const auto* sv = std::get_if<Ast::StructVal>(&av.data)) {
        for (const auto& f : sv->fields) collect_protos_val(f.value, out, seen);
    }
}

void collect_protos(const Ast::Expr* e, std::vector<const Ast::Expr*>& out,
                    std::unordered_set<const Ast::Expr*>& seen_e,
                    std::unordered_set<const Ast::Expr*>& seen_p) {
    if (!e || !seen_e.insert(e).second) return;
    if (const auto* ve = std::get_if<Ast::ValueExpr>(&e->node)) collect_protos_val(ve->value, out, seen_p);
    else if (const auto* seq = std::get_if<Ast::SequenceExpr>(&e->node)) {
        for (const auto& i : seq->items) collect_protos(i.get(), out, seen_e, seen_p);
    } else if (const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node)) {
        for (const auto& a : b->args) collect_protos(a.get(), out, seen_e, seen_p);
    }
}

// ============================================================================
// 5. Phase 1 Abstract Interpreter
// ============================================================================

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

struct EvalRes { AbstractValue val = AbstractValue::bottom(); bool pure = false; };

int expected_arity(Ast::BuiltinKind k) noexcept {
    using K = Ast::BuiltinKind;
    switch (k) {
        case K::This: case K::Caller: case K::In: return 0;
        case K::Shape: case K::Touch: case K::Drop: case K::Deref:
        case K::Break: case K::Destroy: case K::CoroRootFrame: case K::Evaluate: return 1;
        case K::Allocate: case K::AllocateVal: case K::Bind:
        case K::Field: case K::Write: case K::Resume: return 2;
        case K::Branch: case K::New: return 3;
        case K::Block: return -1;
    }
    return -1;
}

class Analyzer {
public:
    RuntimeContext& rt;
    Utility::VirtualStack& pool;
    const ConstPropOptions& opts;
    ConstPropStats& stats;
    std::vector<Diagnostic>& diagnostics;
    std::unordered_map<const Ast::Expr*, ExprRecord> records;

    Analyzer(RuntimeContext& r, Utility::VirtualStack& p, const ConstPropOptions& o,
             ConstPropStats& st, std::vector<Diagnostic>& diags)
        : rt(r), pool(p), opts(o), stats(st), diagnostics(diags) {}

    void run(const Ast::ExprPtr& root) {
        if (!root) return;
        {
            FrameStack fs;
            fs.frames.push_back(FrameEnv{});
            eval_expr(root.get(), fs, 0);
        }
        std::vector<const Ast::Expr*> protos;
        std::unordered_set<const Ast::Expr*> seen_e, seen_p;
        collect_protos(root.get(), protos, seen_e, seen_p);
        for (size_t i = 0; i < protos.size(); ++i) {
            collect_protos(protos[i], protos, seen_e, seen_p);
        }
        // Collect non-callee-position AstProtoVals that may escape into unknown indirect calls.
        std::unordered_set<const Ast::Expr*> escaped_seen_e;
        collect_escaped_protos(root.get(), false, escaped_seen_e);
        for (const Ast::Expr* body : protos) collect_escaped_protos(body, false, escaped_seen_e);

        std::unordered_set<const Ast::Expr*> dyn_done;
        bool progress = true;
        while (progress) {
            progress = false;
            for (const Ast::Expr* body : protos) {
                if (dyn_done.contains(body)) continue;
                const bool visited = records.contains(body) && records[body].visited;
                if (!visited || (has_unknown_call_ && escaped_protos_.contains(body))) {
                    dyn_done.insert(body);
                    progress = true;
                    FrameStack fs;
                    FrameEnv env;
                    env.mode = FrameEnv::Mode::Dynamic;
                    fs.frames.push_back(std::move(env));
                    eval_expr(body, fs, 1);
                }
            }
        }
    }

private:
    std::vector<const Ast::Expr*> active_protos_;
    std::unordered_set<const Ast::Expr*> self_rec_protos_;
    std::unordered_set<const Ast::Expr*> escaped_protos_;
    bool has_unknown_call_ = false;

    void collect_escaped_val(const Ast::AstValue& av) {
        if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av.data)) {
            if (ap->ast) escaped_protos_.insert(ap->ast.get());
        } else if (const auto* sv = std::get_if<Ast::StructVal>(&av.data)) {
            for (const auto& f : sv->fields) collect_escaped_val(f.value);
        }
    }

    void collect_escaped_protos(const Ast::Expr* e, bool is_direct_callee, std::unordered_set<const Ast::Expr*>& seen) {
        if (!e) return;
        if (const auto* ve = std::get_if<Ast::ValueExpr>(&e->node)) {
            if (!is_direct_callee) collect_escaped_val(ve->value);
            return;
        }
        if (!seen.insert(e).second) return;
        if (const auto* seq = std::get_if<Ast::SequenceExpr>(&e->node)) {
            for (const auto& i : seq->items) collect_escaped_protos(i.get(), false, seen);
        } else if (const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node)) {
            for (size_t i = 0; i < b->args.size(); ++i) {
                const bool callee =
                    (i == 0 && (b->kind == Ast::BuiltinKind::Evaluate || b->kind == Ast::BuiltinKind::Block)) ||
                    ((i == 1 || i == 2) && b->kind == Ast::BuiltinKind::Branch);
                collect_escaped_protos(b->args[i].get(), callee, seen);
            }
        }
    }

    AbstractValue unit_val() const noexcept { return AbstractValue::constant(Value{rt.shapes.unit_shape, nullptr}); }

    void record_expr(const Ast::Expr* e, const AbstractValue& val, bool pure) {
        auto& r = records[e];
        if (!r.visited) { r.visited = true; r.summary = val; r.pure = pure; }
        else { r.summary = join_values(rt.shapes, opts, r.summary, val); r.pure = r.pure && pure; }
    }

    EvalRes trap(const Ast::Expr* e, Diagnostic::Kind kind, std::string msg, FrameStack& fs, size_t depth) {
        fs.cur().flow = FlowState::Diverged;
        if (opts.trap_policy != TrapPolicy::PreserveRuntimeTrap) {
            const bool hi = (kind == Diagnostic::Kind::DivByZero ||
                             kind == Diagnostic::Kind::WriteToImmutable ||
                             kind == Diagnostic::Kind::WriteShapeMismatch);
            if (depth == 0 || hi) {
                auto sev = (depth == 0 && opts.trap_policy == TrapPolicy::RejectUnconditional)
                               ? Diagnostic::Severity::Error : Diagnostic::Severity::Warning;
                diagnostics.push_back({sev, kind, e, std::move(msg)});
                ++stats.diagnostics_emitted;
            }
        }
        return {AbstractValue::bottom(), false};
    }

    struct ResolvedSlot { FrameEnv* frame = nullptr; SlotEntry* slot = nullptr; bool trapped = false; };
    ResolvedSlot resolve_slot(const Ast::Expr* e, const SymbolicSlot& ss, FrameStack& fs,
                              size_t depth, bool require_cur_frame, bool require_direct) {
        if ((require_cur_frame && ss.frame_id != fs.cur().frame_id) ||
            (require_direct && !ss.field_path.empty())) {
            trap(e, Diagnostic::Kind::DerefUninitOrDropped, "invalid slot target", fs, depth);
            return {nullptr, nullptr, true};
        }
        FrameEnv* f = fs.find(ss.frame_id);
        if (!f) {
            trap(e, Diagnostic::Kind::DerefUninitOrDropped, "access to dead frame slot", fs, depth);
            return {nullptr, nullptr, true};
        }
        if (auto it = f->slots.find(ss.slot_id); it != f->slots.end()) {
            return {f, &it->second, false};
        }
        if (f->mode == FrameEnv::Mode::Static) {
            trap(e, Diagnostic::Kind::DerefUninitOrDropped, "access to dropped slot", fs, depth);
            return {f, nullptr, true};
        }
        return {f, nullptr, false};
    }

    EvalRes eval_expr(const Ast::Expr* expr, FrameStack& fs, size_t depth) {
        if (!expr) return {AbstractValue::top(), false};
        EvalRes res = std::visit(Utility::Overloaded{
            [&](const Ast::ValueExpr& ve) -> EvalRes {
                uint8_t* m = rt.mark();
                AbstractValue av = persist_val(rt, pool, intern_ast_value(rt, ve.value));
                rt.reset(m);
                return {std::move(av), true};
            },
            [&](const Ast::SequenceExpr& seq) -> EvalRes {
                if (seq.items.empty()) return {AbstractValue::top(), false};
                bool pure = true;
                AbstractValue last = AbstractValue::top();
                for (const auto& item : seq.items) {
                    EvalRes r = eval_expr(item.get(), fs, depth);
                    pure = pure && r.pure;
                    if (fs.cur().flow != FlowState::Normal) return {AbstractValue::bottom(), false};
                    last = std::move(r.val);
                }
                return {std::move(last), pure};
            },
            [&](const Ast::BuiltinExpr& b) -> EvalRes { return eval_builtin(expr, b, fs, depth); },
        }, expr->node);
        record_expr(expr, res.val, res.pure);
        return res;
    }

    EvalRes eval_builtin(const Ast::Expr* expr, const Ast::BuiltinExpr& b, FrameStack& fs, size_t depth) {
        std::vector<EvalRes> args;
        args.reserve(b.args.size());
        bool args_pure = true;
        for (const auto& arg : b.args) {
            EvalRes r = eval_expr(arg.get(), fs, depth);
            args_pure = args_pure && r.pure;
            if (fs.cur().flow != FlowState::Normal) return {AbstractValue::bottom(), false};
            args.push_back(std::move(r));
        }

        const int arity = expected_arity(b.kind);
        if ((arity >= 0 && args.size() != static_cast<size_t>(arity)) ||
            (b.kind == Ast::BuiltinKind::Block && (args.size() < 2 || (args.size() - 2) % 3 != 0))) {
            return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "builtin arity mismatch", fs, depth);
        }

        const auto ptr_sl = sl_of(rt.shapes.pointer_shape);
        const auto raw1_sl = sl_of(rt.shapes.raw1_shape);
        const auto sym_sl = sl_of(rt.shapes.symbol_shape);

        using K = Ast::BuiltinKind;
        switch (b.kind) {
            case K::This:          return {AbstractValue::sym_frame(fs.cur().frame_id), args_pure};
            case K::Caller:        return {AbstractValue::shaped(sl_of(rt.shapes.handle_shape)), args_pure};
            case K::In:            return {AbstractValue::shaped(ptr_sl), args_pure};
            case K::New:           return {AbstractValue::shaped(sl_of(rt.shapes.handle_shape)), false};
            case K::Destroy:       return {AbstractValue::shaped(raw1_sl), false};
            case K::CoroRootFrame: return {AbstractValue::shaped(ptr_sl), false};
            case K::Resume:        fs.weaken_all_mut(rt.shapes); return {unit_val(), false};

            case K::Shape: {
                const ShapeLayout* sl = args[0].val.shape_layout(rt.shapes);
                if (!sl) return {AbstractValue::shaped(ptr_sl), args_pure};
                return {push_const(pool, rt.shapes.pointer_shape, PointerLayout{addr_of(sl), rt.shapes.shape_meta, 0, {}}), args_pure};
            }

            case K::Allocate:
            case K::AllocateVal: {
                auto mb = read_const<uint8_t>(args[1].val, rt.shapes.raw1_shape);
                const ShapeLayout* sl = nullptr;
                AbstractValue init;
                if (b.kind == K::Allocate) {
                    if (auto sp = read_const<PointerLayout>(args[0].val, rt.shapes.pointer_shape);
                        sp && rt.shapes.is_valid_shape_ptr(*sp)) {
                        sl = sl_of(sp->addr);
                        init = (sl->size == 0) ? AbstractValue::constant(Value{sp->addr, nullptr}) : AbstractValue::shaped(sl);
                    }
                } else {
                    sl = args[0].val.shape_layout(rt.shapes);
                    init = args[0].val;
                }
                if (sl && mb) {
                    uint32_t sid = fs.cur().alloc_slot(b.kind == K::AllocateVal, *mb != 0, std::move(init));
                    return {AbstractValue::sym_slot({fs.cur().frame_id, sid, {}, sl, static_cast<uint8_t>(*mb != 0)}), false};
                }
                fs.cur().mode = FrameEnv::Mode::Dynamic;
                return {AbstractValue::shaped(ptr_sl), false};
            }

            case K::Touch: {
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    auto r = resolve_slot(expr, *ss, fs, depth, true, true);
                    if (r.trapped) return {AbstractValue::bottom(), false};
                    if (r.slot) {
                        if (r.slot->is_live) return trap(expr, Diagnostic::Kind::DerefUninitOrDropped, "#touch on live slot", fs, depth);
                        r.slot->is_live = true;
                    }
                }
                return {unit_val(), false};
            }

            case K::Bind: {
                auto sym = read_const<SymbolId>(args[0].val, rt.shapes.symbol_shape);
                const auto* ss = std::get_if<SymbolicSlot>(&args[1].val.data);
                if (sym && ss && ss->field_path.empty()) {
                    auto& cur = fs.cur();
                    auto it = cur.slots.find(ss->slot_id);
                    if (ss->frame_id != cur.frame_id || it == cur.slots.end() || it->second.sym != 0 || cur.field_map.contains(*sym)) {
                        return {cur.mode == FrameEnv::Mode::Static ? push_const<uint8_t>(pool, rt.shapes.raw1_shape, 0)
                                                                   : AbstractValue::shaped(raw1_sl), false};
                    }
                    cur.field_map[*sym] = ss->slot_id;
                    it->second.sym = *sym;
                    return {push_const<uint8_t>(pool, rt.shapes.raw1_shape, 1), false};
                }
                fs.cur().mode = FrameEnv::Mode::Dynamic;
                if (!sym) fs.cur().field_map.clear();
                return {AbstractValue::shaped(raw1_sl), false};
            }

            case K::Drop: {
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    auto r = resolve_slot(expr, *ss, fs, depth, false, true);
                    if (r.trapped) return {AbstractValue::bottom(), false};
                    if (r.slot) r.frame->drop_slot(ss->slot_id);
                } else {
                    fs.clobber_all_frames();
                }
                return {unit_val(), false};
            }

            case K::Field: {
                const ShapeLayout* p_sl = args[0].val.shape_layout(rt.shapes);
                const ShapeLayout* s_sl = args[1].val.shape_layout(rt.shapes);
                if ((p_sl && p_sl != ptr_sl) || (s_sl && s_sl != sym_sl)) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#field invalid arg shape", fs, depth);
                }
                const bool pure = args_pure && p_sl == ptr_sl && s_sl == sym_sl;
                auto sym = read_const<SymbolId>(args[1].val, rt.shapes.symbol_shape);
                if (!sym) return {AbstractValue::shaped(ptr_sl), pure};
                if (auto p = read_const<PointerLayout>(args[0].val, rt.shapes.pointer_shape)) {
                    PointerLayout sub = shape_field_of(*p, *sym);
                    if (!sub.is_null() && sub.addr >= p->addr &&
                        is_host_ptr_field(rt.shapes, p->shape_ptr, sub.addr - p->addr)) {
                        return {AbstractValue::shaped(ptr_sl), pure};
                    }
                    return {push_const(pool, rt.shapes.pointer_shape, sub), pure};
                }
                if (const auto* sf = std::get_if<SymbolicFrame>(&args[0].val.data)) {
                    FrameEnv* f = fs.find(sf->frame_id);
                    if (!f) return {AbstractValue::shaped(ptr_sl), pure};
                    if (auto fit = f->field_map.find(*sym); fit != f->field_map.end()) {
                        if (auto sit = f->slots.find(fit->second); sit != f->slots.end()) {
                            return {AbstractValue::sym_slot({sf->frame_id, fit->second, {},
                                        sit->second.value.shape_layout(rt.shapes), static_cast<uint8_t>(sit->second.is_mut)}), pure};
                        }
                    }
                    return {f->mode == FrameEnv::Mode::Static ? push_const(pool, rt.shapes.pointer_shape, PointerLayout{})
                                                              : AbstractValue::shaped(ptr_sl), pure};
                }
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data); ss && ss->target_shape) {
                    const FieldEntry* arr = ss->target_shape->fields.entries_begin();
                    for (uint32_t i = 0; i < ss->target_shape->fields.count; ++i) {
                        if (arr[i].sym == *sym) {
                            SymbolicSlot next = *ss;
                            next.field_path.push_back(i);
                            next.target_shape = sl_of(arr[i].sub_shape_addr());
                            next.mutability = (ss->mutability && arr[i].mutability()) ? 1 : 0;
                            return {AbstractValue::sym_slot(std::move(next)), pure};
                        }
                    }
                    return {push_const(pool, rt.shapes.pointer_shape, PointerLayout{}), pure};
                }
                return {AbstractValue::shaped(ptr_sl), pure};
            }

            case K::Deref: {
                if (const ShapeLayout* p_sl = args[0].val.shape_layout(rt.shapes); p_sl && p_sl != ptr_sl) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#deref arg not Pointer", fs, depth);
                }
                if (auto p = read_const<PointerLayout>(args[0].val, rt.shapes.pointer_shape)) {
                    if (p->is_null()) return trap(expr, Diagnostic::Kind::DerefNullPtr, "#deref null pointer", fs, depth);
                    if (p->shape_ptr != 0 && rt.shapes.owns(p->shape_ptr) && p->addr != 0) {
                        try {
                            uint8_t* m = rt.mark();
                            AbstractValue av = persist_val(rt, pool, rt.deref(*p));
                            rt.reset(m);
                            return {std::move(av), args_pure};
                        } catch (const std::runtime_error&) {
                            return {AbstractValue::shaped(sl_of(p->shape_ptr)), false};
                        }
                    }
                    return {AbstractValue::top(), false};
                }
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    auto r = resolve_slot(expr, *ss, fs, depth, false, false);
                    if (r.trapped) return {AbstractValue::bottom(), false};
                    if (!r.slot) return {ss->target_shape ? AbstractValue::shaped(ss->target_shape) : AbstractValue::top(), false};
                    if (!r.slot->is_live) return trap(expr, Diagnostic::Kind::DerefUninitOrDropped, "#deref uninit slot", fs, depth);
                    return {read_field_at(r.slot->value, rt.shapes, ss->field_path), args_pure};
                }
                return {AbstractValue::top(), false};
            }

            case K::Write: {
                if (const ShapeLayout* p_sl = args[0].val.shape_layout(rt.shapes); p_sl && p_sl != ptr_sl) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#write target not Pointer", fs, depth);
                }
                const ShapeLayout* val_sl = args[1].val.shape_layout(rt.shapes);
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    if (ss->target_shape && val_sl && ss->target_shape != val_sl) {
                        return trap(expr, Diagnostic::Kind::WriteShapeMismatch, "#write shape mismatch", fs, depth);
                    }
                    auto r = resolve_slot(expr, *ss, fs, depth, false, false);
                    if (r.trapped) return {AbstractValue::bottom(), false};
                    if (!r.slot) { fs.weaken_all_mut(rt.shapes); return {unit_val(), false}; }
                    if (ss->field_path.empty()) {
                        if (r.slot->is_live && !r.slot->is_mut) {
                            return trap(expr, Diagnostic::Kind::WriteToImmutable, "#write to immutable slot", fs, depth);
                        }
                        r.slot->is_live = true;
                        r.slot->value = (args[1].val.is_top() && ss->target_shape) ? AbstractValue::shaped(ss->target_shape) : args[1].val;
                    } else {
                        if (!r.slot->is_live) return trap(expr, Diagnostic::Kind::DerefUninitOrDropped, "#write uninit sub-field", fs, depth);
                        if (ss->mutability == 0) return trap(expr, Diagnostic::Kind::WriteToImmutable, "#write immutable sub-field", fs, depth);
                        r.slot->value = write_field_at(pool, opts, r.slot->value, rt.shapes, ss->field_path, args[1].val);
                    }
                    return {unit_val(), false};
                }
                if (auto p = read_const<PointerLayout>(args[0].val, rt.shapes.pointer_shape)) {
                    if (p->is_null()) return trap(expr, Diagnostic::Kind::DerefNullPtr, "#write null pointer", fs, depth);
                    if (p->mutability == 0) return trap(expr, Diagnostic::Kind::WriteToImmutable, "#write immutable pointer", fs, depth);
                }
                fs.weaken_all_mut(rt.shapes);
                return {unit_val(), false};
            }

            case K::Break:
                fs.cur().break_acc = join_values(rt.shapes, opts, fs.cur().break_acc, args[0].val);
                fs.cur().flow = FlowState::Broke;
                return {AbstractValue::bottom(), false};

            case K::Evaluate: {
                if (const ShapeLayout* s = args[0].val.shape_layout(rt.shapes);
                    s && s != sl_of(rt.shapes.prototype_shape)) {
                    return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#evaluate arg not Prototype", fs, depth);
                }
                EvalRes r = eval_proto(expr, args[0].val, fs, depth);
                return {std::move(r.val), args_pure && r.pure};
            }

            case K::Branch: return eval_branch(expr, args, args_pure, fs, depth);
            case K::Block:  return eval_block(args, fs, depth);
        }
        return {AbstractValue::top(), false};
    }

    EvalRes eval_branch(const Ast::Expr* expr, const std::vector<EvalRes>& args,
                        bool args_pure, FrameStack& fs, size_t depth) {
        const auto raw1_sl = sl_of(rt.shapes.raw1_shape);
        const auto proto_sl = sl_of(rt.shapes.prototype_shape);
        const ShapeLayout *c_sl = args[0].val.shape_layout(rt.shapes),
                          *t_sl = args[1].val.shape_layout(rt.shapes),
                          *e_sl = args[2].val.shape_layout(rt.shapes);
        if ((c_sl && c_sl != raw1_sl) || (t_sl && t_sl != proto_sl) || (e_sl && e_sl != proto_sl)) {
            return trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#branch invalid arg shape", fs, depth);
        }
        const bool c_ok = c_sl == raw1_sl, t_ok = t_sl == proto_sl, e_ok = e_sl == proto_sl;
        auto rec_br = [&](BranchDec d) {
            auto& r = records[expr];
            r.branch_dec = (r.branch_dec == BranchDec::Unvisited) ? d
                         : (r.branch_dec == d ? d : BranchDec::KeepOriginal);
            r.cond_raw1 = r.cond_raw1 && c_ok;
            r.then_proto = r.then_proto && t_ok;
            r.else_proto = r.else_proto && e_ok;
        };

        if (auto cond = read_const<uint8_t>(args[0].val, rt.shapes.raw1_shape)) {
            rec_br(*cond != 0 ? BranchDec::FoldToThen : BranchDec::FoldToElse);
            EvalRes arm = eval_proto(expr, *cond != 0 ? args[1].val : args[2].val, fs, depth);
            return {std::move(arm.val), args_pure && c_ok && t_ok && e_ok && arm.pure};
        }
        rec_br(BranchDec::KeepOriginal);
        FrameStack t_fs = fs, e_fs = fs;
        EvalRes t_res = eval_proto(expr, args[1].val, t_fs, depth + 1);
        EvalRes e_res = eval_proto(expr, args[2].val, e_fs, depth + 1);
        AbstractValue merged = merge_branch_stacks(rt.shapes, opts, fs, t_fs, e_fs, t_res.val, e_res.val);
        return {std::move(merged), args_pure && c_ok && t_ok && e_ok && t_res.pure && e_res.pure && fs.cur().flow == FlowState::Normal};
    }

    EvalRes eval_block(const std::vector<EvalRes>& args, FrameStack& fs, size_t depth) {
        const auto ptr_sl = sl_of(rt.shapes.pointer_shape);
        auto pid = read_const<uint64_t>(args[0].val, rt.shapes.prototype_shape);
        auto is_mut = read_const<uint8_t>(args[1].val, rt.shapes.raw1_shape);
        const PrototypeObject* obj = pid ? rt.prototypes.get(*pid) : nullptr;
        const auto* ap = obj ? std::get_if<AstProto>(&obj->payload) : nullptr;
        if (!ap || !ap->ast) {
            has_unknown_call_ = true;
            fs.clobber_all_frames();
            return {AbstractValue::shaped(ptr_sl), false};
        }

        if (std::find(active_protos_.begin(), active_protos_.end(), ap->ast.get()) != active_protos_.end()) {
            self_rec_protos_.insert(ap->ast.get());
            fs.cur().flow = FlowState::Diverged;
            return {AbstractValue::bottom(), false};
        }

        FrameEnv child;
        child.frame_id = fs.next_frame_id++;
        for (size_t i = 2; i < args.size(); i += 3) {
            auto sym = read_const<SymbolId>(args[i].val, rt.shapes.symbol_shape);
            auto sm = read_const<uint8_t>(args[i + 2].val, rt.shapes.raw1_shape);
            if (sym && sm && args[i + 1].val.shape_layout(rt.shapes) && !child.field_map.contains(*sym)) {
                uint32_t sid = child.alloc_slot(true, *sm != 0, args[i + 1].val);
                child.slots[sid].sym = *sym;
                child.field_map[*sym] = sid;
            } else {
                child.mode = FrameEnv::Mode::Dynamic;
            }
        }

        fs.frames.push_back(std::move(child));
        active_protos_.push_back(ap->ast.get());
        eval_expr(ap->ast.get(), fs, depth);
        active_protos_.pop_back();
        FrameEnv done = std::move(fs.frames.back());
        fs.frames.pop_back();

        if (done.flow == FlowState::Diverged && done.break_acc.is_bottom()) {
            fs.cur().flow = FlowState::Diverged;
            return {AbstractValue::bottom(), false};
        }
        AbstractValue bval = (done.flow == FlowState::Normal)
            ? join_values(rt.shapes, opts, done.break_acc, close_static_frame(rt, pool, opts, done))
            : done.break_acc;
        if (const ShapeLayout* res_sl = bval.shape_layout(rt.shapes); res_sl && is_mut) {
            uint32_t sid = fs.cur().alloc_slot(true, *is_mut != 0, std::move(bval));
            return {AbstractValue::sym_slot({fs.cur().frame_id, sid, {}, res_sl, static_cast<uint8_t>(*is_mut != 0)}), false};
        }
        fs.cur().mode = FrameEnv::Mode::Dynamic;
        return {AbstractValue::shaped(ptr_sl), false};
    }

    EvalRes eval_proto(const Ast::Expr* site, const AbstractValue& pval, FrameStack& fs, size_t depth) {
        auto pid = read_const<uint64_t>(pval, rt.shapes.prototype_shape);
        const PrototypeObject* obj = pid ? rt.prototypes.get(*pid) : nullptr;
        if (!obj) { has_unknown_call_ = true; fs.clobber_all_frames(); return {AbstractValue::top(), false}; }

        return std::visit(Utility::Overloaded{
            [&](const IntrinsicProto& ip) -> EvalRes { return eval_intrinsic_abs(site, ip.spec, fs, depth); },
            [&](const AstProto& ap) -> EvalRes {
                if (!ap.ast) return {AbstractValue::top(), false};
                const Ast::Expr* body = ap.ast.get();
                if (std::find(active_protos_.begin(), active_protos_.end(), body) != active_protos_.end()) {
                    self_rec_protos_.insert(body);
                    fs.cur().flow = FlowState::Diverged;
                    return {AbstractValue::bottom(), false};
                }
                ScanResult sc = scan_expr(body);

                const bool known_rec = self_rec_protos_.contains(body);
                FrameStack saved = known_rec ? FrameStack{} : fs;
                auto run_body = [&](bool pre_degrade) {
                    if (pre_degrade) {
                        if (sc.has_drop) {
                            fs.clobber_all_frames();
                        } else {
                            fs.weaken_all_mut(rt.shapes);
                            if (sc.has_direct_bind) fs.cur().mode = FrameEnv::Mode::Dynamic;
                        }
                    }
                    active_protos_.push_back(body);
                    EvalRes r = eval_expr(body, fs, depth);
                    active_protos_.pop_back();
                    return r;
                };
                EvalRes r = run_body(known_rec);
                if (!known_rec && self_rec_protos_.contains(body)) {
                    fs = std::move(saved);
                    return {run_body(true).val, false};
                }
                return {std::move(r.val), !known_rec && r.pure && fs.cur().flow == FlowState::Normal};
            },
            [&](const auto& ffi) -> EvalRes {
                if constexpr (std::is_same_v<std::decay_t<decltype(ffi)>, NativeProto>) {
                    has_unknown_call_ = true;
                    fs.clobber_all_frames();
                    return {AbstractValue::top(), false};
                } else {
                    fs.weaken_all_mut(rt.shapes);
                    uint64_t ret_addr = 0;
                    if constexpr (std::is_same_v<std::decay_t<decltype(ffi)>, FfiProto>) ret_addr = ffi.binding.ret_shape_addr;
                    else ret_addr = ffi.spec.ret_shape_addr;
                    return {ret_addr ? AbstractValue::shaped(sl_of(ret_addr)) : AbstractValue::top(), false};
                }
            },
        }, obj->payload);
    }

    // ========================================================================
    // 6. All 6 Core Intrinsic Classes (SSOT via Runtime::intrinsic_signature)
    // ========================================================================

    std::optional<Diagnostic::Kind> check_int_ub(const IntBinOp& op, Value av, Value bv) const noexcept {
        auto run = [&]<typename U>() -> std::optional<Diagnostic::Kind> {
            U a = 0, b = 0;
            std::memcpy(&a, av.ptr, sizeof(U));
            std::memcpy(&b, bv.ptr, sizeof(U));
            using K = IntBinKind;
            if ((op.op == K::SDiv || op.op == K::SRem) && (!scalar_div_nonzero(b) || !scalar_sdiv_no_overflow(a, b)))
                return Diagnostic::Kind::DivByZero;
            if ((op.op == K::UDiv || op.op == K::URem) && !scalar_div_nonzero(b))
                return Diagnostic::Kind::DivByZero;
            if ((op.op == K::Shl || op.op == K::AShr || op.op == K::LShr) && !scalar_shift_ok(b))
                return Diagnostic::Kind::ShiftOutOfRange;
            return std::nullopt;
        };
        if (op.width == 1) return run.template operator()<uint8_t>();
        if (op.width == 2) return run.template operator()<uint16_t>();
        if (op.width == 4) return run.template operator()<uint32_t>();
        if (op.width == 8) return run.template operator()<uint64_t>();
        return std::nullopt;
    }

    EvalRes eval_intrinsic_abs(const Ast::Expr* site, const IntrinsicSpec& spec, FrameStack& fs, size_t depth) {
        const auto& cur = fs.cur();
        const auto sig = intrinsic_signature(spec);
        std::array<std::pair<SymbolId, Value>, 3> seeds{};
        size_t seed_count = 0;
        bool all_const = true;

        std::array<const AbstractValue*, 3> abs_args{};
        size_t abs_count = 0;
        for (const auto& req : sig.params()) {
            auto fit = cur.field_map.find(req.sym);
            auto sit = (fit != cur.field_map.end()) ? cur.slots.find(fit->second) : cur.slots.end();
            if (sit == cur.slots.end() || !sit->second.is_live) {
                if (cur.mode == FrameEnv::Mode::Static) {
                    return trap(site, sit == cur.slots.end() ? Diagnostic::Kind::InvalidBuiltinArgShape
                                                             : Diagnostic::Kind::DerefUninitOrDropped,
                                "intrinsic: missing or uninit input slot", fs, depth);
                }
                all_const = false;
                abs_args[abs_count++] = nullptr;
                continue;
            }
            if (const ShapeLayout* sl = sit->second.value.shape_layout(rt.shapes)) {
                if ((req.shape && sl != req.shape) || (req.width != 0 && sl->size != req.width)) {
                    return trap(site, Diagnostic::Kind::InvalidBuiltinArgShape, "intrinsic: input slot shape/width mismatch", fs, depth);
                }
            }
            abs_args[abs_count++] = &sit->second.value;
            if (const auto* cv = std::get_if<Value>(&sit->second.value.data)) seeds[seed_count++] = {req.sym, *cv};
            else all_const = false;
        }
        if (!all_const) {
            if (const auto* cmp = std::get_if<CmpOp>(&spec);
                cmp && cmp->op == CmpKind::EqBytes && cmp->width == 8 && abs_args[0] && abs_args[1]) {
                const auto* aa = std::get_if<SymbolicAddr>(&abs_args[0]->data);
                const auto* ab = std::get_if<SymbolicAddr>(&abs_args[1]->data);
                if (aa && ab && aa->shape && ab->shape) {
                    ++stats.intrinsic_evals;
                    return {push_const<uint8_t>(pool, rt.shapes.raw1_shape, aa->shape == ab->shape ? 1 : 0), true};
                }
                auto z0 = read_const<uint64_t>(*abs_args[0], rt.shapes.raw8_shape);
                auto z1 = read_const<uint64_t>(*abs_args[1], rt.shapes.raw8_shape);
                if ((aa && z1 && *z1 == 0) || (ab && z0 && *z0 == 0)) {
                    ++stats.intrinsic_evals;
                    return {push_const<uint8_t>(pool, rt.shapes.raw1_shape, 0), true};
                }
            }
            return {sig.ret_shape ? AbstractValue::shaped(sig.ret_shape) : AbstractValue::top(), false};
        }
        if (const auto* ib = std::get_if<IntBinOp>(&spec)) {
            if (auto ub = check_int_ub(*ib, seeds[0].second, seeds[1].second)) {
                return trap(site, *ub, "intrinsic: integer UB", fs, depth);
            }
        }
        try {
            BlockScope scope(rt);
            for (size_t i = 0; i < seed_count; ++i) scope.bind_seed(seeds[i].first, seeds[i].second, false);
            Value out = eval_intrinsic(rt, spec);
            ++stats.intrinsic_evals;
            return {persist_val(rt, pool, out), true};
        } catch (const std::runtime_error& ex) {
            return trap(site, sig.may_oob ? Diagnostic::Kind::IndexOutOfBounds : Diagnostic::Kind::InvalidBuiltinArgShape,
                        ex.what(), fs, depth);
        }
    }
};

// ============================================================================
// 7. Phase 2 Single-Pass Immutable CoW Rewriter
// ============================================================================

class Rewriter {
public:
    const RuntimeContext& rt;
    const std::unordered_map<const Ast::Expr*, ExprRecord>& records;
    ConstPropStats& stats;
    bool changed = false;
    std::unordered_map<const Ast::Expr*, Ast::ExprPtr> memo;
    std::unordered_set<const Ast::Expr*> ancestor_protos;

    Rewriter(const RuntimeContext& r, const std::unordered_map<const Ast::Expr*, ExprRecord>& recs, ConstPropStats& st)
        : rt(r), records(recs), stats(st) {}

    const ExprRecord* rec_of(const Ast::Expr* e) const noexcept {
        auto it = records.find(e);
        return (it != records.end() && it->second.visited) ? &it->second : nullptr;
    }

    bool is_pure(const Ast::Expr* e) const noexcept {
        const auto* r = rec_of(e);
        return r && r->pure;
    }

    Ast::AstValue rewrite_val(const Ast::AstValue& av, bool& vc) {
        if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av.data)) {
            if (ap->ast && !ancestor_protos.contains(ap->ast.get())) {
                ancestor_protos.insert(ap->ast.get());
                Ast::ExprPtr nb = rewrite(ap->ast);
                ancestor_protos.erase(ap->ast.get());
                if (nb.get() != ap->ast.get()) { vc = true; return Ast::AstValue(Ast::AstProtoVal{std::move(nb)}); }
            }
        } else if (const auto* sv = std::get_if<Ast::StructVal>(&av.data)) {
            Ast::StructVal out = *sv;
            bool any = false;
            for (auto& f : out.fields) {
                bool fc = false;
                Ast::AstValue nv = rewrite_val(f.value, fc);
                if (fc) { f.value = std::move(nv); any = true; }
            }
            if (any) { vc = true; return Ast::AstValue(std::move(out)); }
        }
        return av;
    }

    Ast::ExprPtr rewrite_proto_target(const Ast::ExprPtr& target) {
        if (target && !std::holds_alternative<Ast::ValueExpr>(target->node) && is_pure(target.get())) {
            const auto* r = rec_of(target.get());
            if (auto pid = r ? read_const<uint64_t>(r->summary, rt.shapes.prototype_shape) : std::nullopt) {
                if (const auto* obj = rt.prototypes.get(*pid)) {
                    if (const auto* ap = std::get_if<AstProto>(&obj->payload);
                        ap && ap->ast && !ancestor_protos.contains(ap->ast.get())) {
                        ancestor_protos.insert(ap->ast.get());
                        Ast::ExprPtr rw = rewrite(ap->ast);
                        ancestor_protos.erase(ap->ast.get());
                        changed = true;
                        ++stats.folded_proto_targets;
                        return Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{std::move(rw)}));
                    }
                }
            }
        }
        return rewrite(target);
    }

    Ast::ExprPtr rewrite(const Ast::ExprPtr& expr) {
        if (!expr) return expr;
        if (auto it = memo.find(expr.get()); it != memo.end()) return it->second;
        const ExprRecord* rec = rec_of(expr.get());

        // Rule 2: Pure constant folding via Runtime::reify_ast_value.
        if (rec && !std::holds_alternative<Ast::ValueExpr>(expr->node) && rec->pure && rec->summary.is_const()) {
            try {
                bool vc = false;
                Ast::AstValue av = rewrite_val(reify_ast_value(rt, std::get<Value>(rec->summary.data)), vc);
                Ast::ExprPtr folded = Ast::make_expr<Ast::ValueExpr>(std::move(av));
                changed = true;
                ++stats.folded_constants;
                return memo.emplace(expr.get(), std::move(folded)).first->second;
            } catch (const std::runtime_error&) {}
        }

        Ast::ExprPtr res = expr;
        if (const auto* ve = std::get_if<Ast::ValueExpr>(&expr->node)) {
            bool vc = false;
            Ast::AstValue nv = rewrite_val(ve->value, vc);
            if (vc) { changed = true; res = Ast::make_expr<Ast::ValueExpr>(std::move(nv)); }
        } else if (const auto* seq = std::get_if<Ast::SequenceExpr>(&expr->node)) {
            bool any = false;
            std::vector<Ast::ExprPtr> items;
            items.reserve(seq->items.size());
            for (const auto& i : seq->items) {
                Ast::ExprPtr ni = rewrite(i);
                any = any || (ni.get() != i.get());
                items.push_back(std::move(ni));
            }
            if (any) { changed = true; res = Ast::make_expr<Ast::SequenceExpr>(std::move(items)); }
        } else if (const auto* b = std::get_if<Ast::BuiltinExpr>(&expr->node)) {
            // Rule 1: Constant #branch pruning (evaluation & validation separated).
            if (b->kind == Ast::BuiltinKind::Branch && b->args.size() == 3 && rec && rec->cond_raw1 &&
                (rec->branch_dec == BranchDec::FoldToThen || rec->branch_dec == BranchDec::FoldToElse)) {
                const bool take_then = rec->branch_dec == BranchDec::FoldToThen;
                const bool dead_ok = take_then ? rec->else_proto : rec->then_proto;
                const auto &cond_e = b->args[0], &live_e = b->args[take_then ? 1 : 2], &dead_e = b->args[take_then ? 2 : 1];
                if (dead_ok && (is_pure(live_e.get()) || is_pure(dead_e.get()))) {
                    Ast::ExprPtr eval_n = Ast::make_expr<Ast::BuiltinExpr>(
                        Ast::BuiltinKind::Evaluate, std::vector<Ast::ExprPtr>{rewrite_proto_target(live_e)});
                    changed = true;
                    ++stats.folded_branches;
                    if (is_pure(cond_e.get()) && is_pure(dead_e.get())) {
                        res = std::move(eval_n);
                    } else {
                        std::vector<Ast::ExprPtr> seq;
                        if (!is_pure(cond_e.get())) seq.push_back(rewrite(cond_e));
                        if (!is_pure(dead_e.get())) seq.push_back(rewrite(dead_e));
                        seq.push_back(std::move(eval_n));
                        res = Ast::make_expr<Ast::SequenceExpr>(std::move(seq));
                    }
                    return memo.emplace(expr.get(), std::move(res)).first->second;
                }
            }
            bool any = false;
            std::vector<Ast::ExprPtr> nargs;
            nargs.reserve(b->args.size());
            for (size_t i = 0; i < b->args.size(); ++i) {
                Ast::ExprPtr na = (i == 0 && (b->kind == Ast::BuiltinKind::Evaluate || b->kind == Ast::BuiltinKind::Block))
                                      ? rewrite_proto_target(b->args[i]) : rewrite(b->args[i]);
                any = any || (na.get() != b->args[i].get());
                nargs.push_back(std::move(na));
            }
            if (any) { changed = true; res = Ast::make_expr<Ast::BuiltinExpr>(b->kind, std::move(nargs)); }
        }
        return memo.emplace(expr.get(), std::move(res)).first->second;
    }
};

} // namespace

ConstPropResult const_propagation(const Ast::ExprPtr& root, const ConstPropOptions& opts) {
    ConstPropResult res;
    res.root = root;
    if (!opts.enabled || !root) return res;

    constexpr size_t kMiniStack = 1024ULL * 1024ULL;
    res.rt = std::make_shared<RuntimeContext>(kMiniStack, kMiniStack);
    res.const_pool = std::make_shared<Utility::VirtualStack>(opts.const_pool_reserve_bytes);

    Analyzer analyzer(*res.rt, *res.const_pool, opts, res.stats, res.diagnostics);
    analyzer.run(root);

    if (opts.analyze_only) {
        res.expr_summaries.reserve(analyzer.records.size());
        for (auto& [e, rec] : analyzer.records) {
            if (rec.visited) res.expr_summaries.emplace(e, std::move(rec.summary));
        }
        return res;
    }

    Rewriter rw(*res.rt, analyzer.records, res.stats);
    res.root = rw.rewrite(root);
    res.changed = rw.changed;
    res.expr_summaries.reserve(rw.memo.size());
    for (const auto& [old_p, new_e] : rw.memo) {
        if (auto it = analyzer.records.find(old_p); it != analyzer.records.end() && it->second.visited && new_e) {
            auto [sit, ins] = res.expr_summaries.emplace(new_e.get(), it->second.summary);
            if (!ins) sit->second = join_values(res.rt->shapes, opts, sit->second, it->second.summary);
        }
    }
    return res;
}

} // namespace reverSilly::Lang::Opt
