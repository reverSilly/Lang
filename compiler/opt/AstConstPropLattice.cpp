#include "AstConstPropInternal.h"

#include "../utility/Overloaded.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace reverSilly::Lang::Opt {

using namespace Runtime;

const ShapeLayout* AbstractValue::shape_layout(const ShapeArena& shapes) const noexcept {
    return std::visit(Utility::Overloaded{
        [](const Bottom&) -> const ShapeLayout* { return nullptr; },
        [](const Top&) -> const ShapeLayout* { return nullptr; },
        [](const Value& v) -> const ShapeLayout* { return v.shape(); },
        [&](const SymbolicFrame&) -> const ShapeLayout* {
            return reinterpret_cast<const ShapeLayout*>(shapes.pointer_shape);
        },
        [&](const SymbolicSlot&) -> const ShapeLayout* {
            return reinterpret_cast<const ShapeLayout*>(shapes.pointer_shape);
        },
        [](const ShapedValue& sv) -> const ShapeLayout* { return sv.layout; },
    }, data);
}

namespace Detail {

// ============================================================================
// 1. Constant Byte Pool & Field Access Helpers
// ============================================================================

AbstractValue persist_value(const RuntimeContext& rt, Utility::VirtualStack& pool, Value v) {
    const ShapeLayout* sl = v.shape();
    if (!sl) {
        return AbstractValue::top();
    }
    if (sl->size == 0) {
        return AbstractValue::constant(Value{v.shape_addr, nullptr});
    }
    if (!v.ptr) {
        return AbstractValue::shaped(sl);
    }
    if (pool.contains(v.ptr) || rt.shapes.owns(reinterpret_cast<uint64_t>(v.ptr))) {
        return AbstractValue::constant(v);
    }
    try {
        uint8_t* dst = pool.push(v.ptr, sl->size, sl->align);
        return AbstractValue::constant(Value{v.shape_addr, dst});
    } catch (const std::runtime_error&) {
        return AbstractValue::shaped(sl);
    }
}

AbstractValue make_unit(const RuntimeContext& rt) noexcept {
    return AbstractValue::constant(Value{rt.shapes.unit_shape, nullptr});
}

AbstractValue make_raw1(const RuntimeContext& rt, Utility::VirtualStack& pool, bool b) {
    return make_const_scalar<uint8_t>(pool, rt.shapes.raw1_shape, b ? 1 : 0);
}

AbstractValue make_null_ptr(const RuntimeContext& rt, Utility::VirtualStack& pool) {
    PointerLayout p{};
    return make_const_scalar<PointerLayout>(pool, rt.shapes.pointer_shape, p);
}

AbstractValue make_shape_ptr(const RuntimeContext& rt, Utility::VirtualStack& pool,
                             const ShapeLayout* sl) {
    PointerLayout p{shape_addr_of(sl), rt.shapes.shape_meta, 0, {}};
    return make_const_scalar<PointerLayout>(pool, rt.shapes.pointer_shape, p);
}

bool is_all_unknown_shaped(const AbstractValue& v) noexcept {
    const auto* sv = std::get_if<ShapedValue>(&v.data);
    return sv && sv->known_fields.empty();
}

Value slice_const_field(Value base, const FieldEntry& fe) noexcept {
    const ShapeLayout* sub_sl = shape_ptr_of(fe.sub_shape_addr());
    if (!sub_sl || sub_sl->size == 0) {
        return Value{fe.sub_shape_addr(), nullptr};
    }
    return Value{fe.sub_shape_addr(), base.ptr + fe.offset()};
}

AbstractValue read_field_at(const AbstractValue& root, const std::vector<uint32_t>& path,
                            size_t depth) {
    if (depth >= path.size()) {
        return root;
    }
    const uint32_t idx = path[depth];
    if (const auto* cv = std::get_if<Value>(&root.data)) {
        const ShapeLayout* sl = cv->shape();
        if (!sl || idx >= sl->fields.count) {
            return AbstractValue::top();
        }
        const FieldEntry& fe = sl->fields.entries_begin()[idx];
        return read_field_at(AbstractValue::constant(slice_const_field(*cv, fe)), path, depth + 1);
    }
    if (const auto* sv = std::get_if<ShapedValue>(&root.data)) {
        if (!sv->layout || idx >= sv->layout->fields.count) {
            return AbstractValue::top();
        }
        const FieldEntry& fe = sv->layout->fields.entries_begin()[idx];
        const ShapeLayout* sub_sl = shape_ptr_of(fe.sub_shape_addr());
        auto it = std::lower_bound(
            sv->known_fields.begin(), sv->known_fields.end(), idx,
            [](const auto& kv, uint32_t key) { return kv.first < key; });
        if (it != sv->known_fields.end() && it->first == idx) {
            return read_field_at(it->second, path, depth + 1);
        }
        if (sub_sl && sub_sl->size == 0) {
            return read_field_at(AbstractValue::constant(Value{fe.sub_shape_addr(), nullptr}),
                                 path, depth + 1);
        }
        return read_field_at(AbstractValue::shaped(sub_sl), path, depth + 1);
    }
    return AbstractValue::top();
}

namespace {

void set_sparse_field(std::vector<std::pair<uint32_t, AbstractValue>>& known,
                      uint32_t idx, AbstractValue val) {
    auto it = std::lower_bound(
        known.begin(), known.end(), idx,
        [](const auto& kv, uint32_t key) { return kv.first < key; });
    const bool drop = val.is_top() || val.is_bottom() || is_all_unknown_shaped(val);
    if (drop) {
        if (it != known.end() && it->first == idx) {
            known.erase(it);
        }
        return;
    }
    if (it != known.end() && it->first == idx) {
        it->second = std::move(val);
    } else {
        known.emplace(it, idx, std::move(val));
    }
}

void collect_ast_protos_in_value(const Ast::AstValue& av, std::vector<const Ast::Expr*>& out,
                                 std::unordered_set<const Ast::Expr*>& seen_protos) {
    if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av.data)) {
        if (ap->ast && seen_protos.insert(ap->ast.get()).second) {
            out.push_back(ap->ast.get());
        }
    } else if (const auto* sv = std::get_if<Ast::StructVal>(&av.data)) {
        for (const auto& f : sv->fields) {
            collect_ast_protos_in_value(f.value, out, seen_protos);
        }
    }
}

} // namespace

AbstractValue write_field_at(const RuntimeContext& rt, Utility::VirtualStack& pool,
                             const ConstPropOptions& opts,
                             const AbstractValue& root, const std::vector<uint32_t>& path,
                             const AbstractValue& new_val, size_t depth) {
    if (depth >= path.size()) {
        return new_val;
    }
    const uint32_t idx = path[depth];
    if (const auto* cv = std::get_if<Value>(&root.data)) {
        const ShapeLayout* sl = cv->shape();
        if (!sl || idx >= sl->fields.count) {
            return AbstractValue::top();
        }
        const FieldEntry& fe = sl->fields.entries_begin()[idx];
        AbstractValue sub_cur = AbstractValue::constant(slice_const_field(*cv, fe));
        AbstractValue sub_next = write_field_at(rt, pool, opts, sub_cur, path, new_val, depth + 1);
        if (const auto* sub_cv = std::get_if<Value>(&sub_next.data)) {
            if (sl->size == 0) {
                return root;
            }
            try {
                uint8_t* dst = pool.push(cv->ptr, sl->size, sl->align);
                const ShapeLayout* sub_sl = sub_cv->shape();
                if (sub_sl && sub_sl->size > 0 && sub_cv->ptr) {
                    std::memcpy(dst + fe.offset(), sub_cv->ptr, sub_sl->size);
                }
                return AbstractValue::constant(Value{cv->shape_addr, dst});
            } catch (const std::runtime_error&) {
                return AbstractValue::shaped(sl);
            }
        }
        if (depth >= opts.max_struct_depth || sl->fields.count > opts.max_struct_fields) {
            return AbstractValue::shaped(sl);
        }
        std::vector<std::pair<uint32_t, AbstractValue>> known;
        known.reserve(sl->fields.count);
        const FieldEntry* arr = sl->fields.entries_begin();
        for (uint32_t i = 0; i < sl->fields.count; ++i) {
            if (i == idx) {
                if (!sub_next.is_top() && !sub_next.is_bottom() && !is_all_unknown_shaped(sub_next)) {
                    known.emplace_back(i, sub_next);
                }
            } else {
                known.emplace_back(i, AbstractValue::constant(slice_const_field(*cv, arr[i])));
            }
        }
        return AbstractValue::shaped(sl, std::move(known));
    }
    if (const auto* sv = std::get_if<ShapedValue>(&root.data)) {
        const ShapeLayout* sl = sv->layout;
        if (!sl || idx >= sl->fields.count) {
            return AbstractValue::top();
        }
        if (depth >= opts.max_struct_depth || sl->fields.count > opts.max_struct_fields) {
            return AbstractValue::shaped(sl);
        }
        ShapedValue out = *sv;
        const FieldEntry& fe = sl->fields.entries_begin()[idx];
        const ShapeLayout* sub_sl = shape_ptr_of(fe.sub_shape_addr());
        AbstractValue sub_cur = read_field_at(root, {idx}, 0);
        if (sub_cur.is_top()) {
            sub_cur = AbstractValue::shaped(sub_sl);
        }
        AbstractValue sub_next = write_field_at(rt, pool, opts, sub_cur, path, new_val, depth + 1);
        set_sparse_field(out.known_fields, idx, std::move(sub_next));
        return AbstractValue{std::move(out)};
    }
    return AbstractValue::top();
}

// ============================================================================
// 2. Lattice Join
// ============================================================================

AbstractValue join_values(const ShapeArena& shapes, const ConstPropOptions& opts,
                          const AbstractValue& a, const AbstractValue& b, size_t depth) {
    if (a.is_bottom()) return b;
    if (b.is_bottom()) return a;
    if (a.is_top() || b.is_top()) return AbstractValue::top();

    const ShapeLayout* sl_a = a.shape_layout(shapes);
    const ShapeLayout* sl_b = b.shape_layout(shapes);
    if (!sl_a || sl_a != sl_b) {
        return AbstractValue::top();
    }

    if (sl_a->size == 0) {
        return AbstractValue::constant(Value{shape_addr_of(sl_a), nullptr});
    }

    if (const auto* ca = std::get_if<Value>(&a.data)) {
        if (const auto* cb = std::get_if<Value>(&b.data)) {
            if (ca->ptr == cb->ptr ||
                (ca->ptr && cb->ptr && std::memcmp(ca->ptr, cb->ptr, sl_a->size) == 0)) {
                return a;
            }
            if (sl_a->is_leaf() || depth >= opts.max_struct_depth ||
                sl_a->fields.count > opts.max_struct_fields) {
                return AbstractValue::shaped(sl_a);
            }
            std::vector<std::pair<uint32_t, AbstractValue>> known;
            const FieldEntry* arr = sl_a->fields.entries_begin();
            for (uint32_t i = 0; i < sl_a->fields.count; ++i) {
                AbstractValue fa = AbstractValue::constant(slice_const_field(*ca, arr[i]));
                AbstractValue fb = AbstractValue::constant(slice_const_field(*cb, arr[i]));
                AbstractValue fj = join_values(shapes, opts, fa, fb, depth + 1);
                if (!fj.is_top() && !fj.is_bottom() && !is_all_unknown_shaped(fj)) {
                    known.emplace_back(i, std::move(fj));
                }
            }
            return AbstractValue::shaped(sl_a, std::move(known));
        }
        if (const auto* sb = std::get_if<ShapedValue>(&b.data)) {
            if (sb->known_fields.empty() || depth >= opts.max_struct_depth ||
                sl_a->fields.count > opts.max_struct_fields) {
                return AbstractValue::shaped(sl_a);
            }
            std::vector<std::pair<uint32_t, AbstractValue>> known;
            const FieldEntry* arr = sl_a->fields.entries_begin();
            for (const auto& [idx, fb] : sb->known_fields) {
                if (idx >= sl_a->fields.count) continue;
                AbstractValue fa = AbstractValue::constant(slice_const_field(*ca, arr[idx]));
                AbstractValue fj = join_values(shapes, opts, fa, fb, depth + 1);
                if (!fj.is_top() && !fj.is_bottom() && !is_all_unknown_shaped(fj)) {
                    known.emplace_back(idx, std::move(fj));
                }
            }
            return AbstractValue::shaped(sl_a, std::move(known));
        }
        return AbstractValue::shaped(sl_a);
    }

    if (const auto* sa = std::get_if<ShapedValue>(&a.data)) {
        if (std::holds_alternative<Value>(b.data)) {
            return join_values(shapes, opts, b, a, depth);
        }
        if (const auto* sb = std::get_if<ShapedValue>(&b.data)) {
            if (sa->known_fields.empty() || sb->known_fields.empty() ||
                depth >= opts.max_struct_depth || sl_a->fields.count > opts.max_struct_fields) {
                return AbstractValue::shaped(sl_a);
            }
            std::vector<std::pair<uint32_t, AbstractValue>> known;
            size_t i = 0, j = 0;
            while (i < sa->known_fields.size() && j < sb->known_fields.size()) {
                if (sa->known_fields[i].first < sb->known_fields[j].first) {
                    ++i;
                } else if (sa->known_fields[i].first > sb->known_fields[j].first) {
                    ++j;
                } else {
                    AbstractValue fj = join_values(
                        shapes, opts, sa->known_fields[i].second, sb->known_fields[j].second,
                        depth + 1);
                    if (!fj.is_top() && !fj.is_bottom() && !is_all_unknown_shaped(fj)) {
                        known.emplace_back(sa->known_fields[i].first, std::move(fj));
                    }
                    ++i;
                    ++j;
                }
            }
            return AbstractValue::shaped(sl_a, std::move(known));
        }
        return AbstractValue::shaped(sl_a);
    }

    if (const auto* fa = std::get_if<SymbolicFrame>(&a.data)) {
        if (const auto* fb = std::get_if<SymbolicFrame>(&b.data)) {
            if (*fa == *fb) return a;
        }
        return AbstractValue::shaped(sl_a);
    }

    if (const auto* pa = std::get_if<SymbolicSlot>(&a.data)) {
        if (const auto* pb = std::get_if<SymbolicSlot>(&b.data)) {
            if (*pa == *pb) return a;
        }
        return AbstractValue::shaped(sl_a);
    }

    return AbstractValue::shaped(sl_a);
}

// ============================================================================
// 3. Frame Environment & Branch Merge / Static Closure
// ============================================================================

uint32_t FrameEnv::alloc_slot(bool is_live, bool is_mut, AbstractValue val) {
    uint32_t id = next_slot_id++;
    uint32_t seq = next_alloc_seq++;
    slots.emplace(id, SlotEntry{seq, 0, is_live, is_mut, std::move(val)});
    return id;
}

void FrameEnv::drop_slot(uint32_t slot_id) {
    auto it = slots.find(slot_id);
    if (it == slots.end()) return;
    if (it->second.sym != 0) {
        auto fit = field_map.find(it->second.sym);
        if (fit != field_map.end() && fit->second == slot_id) {
            field_map.erase(fit);
        }
    }
    slots.erase(it);
}

void FrameEnv::clobber_all() {
    mode = Mode::Dynamic;
    slots.clear();
    field_map.clear();
}

void FrameEnv::weaken_mut_slots_keep_shape(const ShapeArena& shapes) {
    for (auto& [_, entry] : slots) {
        if (!entry.is_mut) continue;
        const ShapeLayout* sl = entry.value.shape_layout(shapes);
        if (!sl) {
            entry.value = AbstractValue::top();
        } else if (sl->size == 0) {
            entry.value = AbstractValue::constant(Value{shape_addr_of(sl), nullptr});
        } else {
            entry.value = AbstractValue::shaped(sl);
        }
    }
}

FrameEnv* FrameStack::find(uint32_t fid) {
    for (auto it = active_frames.rbegin(); it != active_frames.rend(); ++it) {
        if (it->frame_id == fid) return &(*it);
    }
    return nullptr;
}

void FrameStack::weaken_all_mut_slots(const ShapeArena& shapes) {
    for (auto& f : active_frames) {
        f.weaken_mut_slots_keep_shape(shapes);
    }
}

AbstractValue close_static_frame(RuntimeContext& rt, Utility::VirtualStack& pool,
                                 const ConstPropOptions& opts, const FrameEnv& frame) {
    if (frame.mode != FrameEnv::Mode::Static) {
        return AbstractValue::top();
    }
    std::vector<const SlotEntry*> live_bound;
    live_bound.reserve(frame.slots.size());
    for (const auto& [_, entry] : frame.slots) {
        if (entry.is_live && entry.sym != 0) {
            live_bound.push_back(&entry);
        }
    }
    std::sort(live_bound.begin(), live_bound.end(),
              [](const SlotEntry* a, const SlotEntry* b) { return a->alloc_seq < b->alloc_seq; });

    std::vector<ShapeArena::FieldSpec> specs;
    specs.reserve(live_bound.size());
    bool all_const = true;
    for (const SlotEntry* e : live_bound) {
        const ShapeLayout* sl = e->value.shape_layout(rt.shapes);
        if (!sl) {
            return AbstractValue::top();
        }
        specs.push_back(ShapeArena::FieldSpec{
            e->sym, shape_addr_of(sl), static_cast<uint8_t>(e->is_mut ? 1 : 0)});
        if (!e->value.is_const()) {
            all_const = false;
        }
    }

    uint64_t closed_addr = rt.shapes.intern_struct_auto(specs);
    const ShapeLayout* closed_sl = shape_ptr_of(closed_addr);
    if (closed_sl->size == 0) {
        return AbstractValue::constant(Value{closed_addr, nullptr});
    }
    if (all_const) {
        try {
            uint8_t* dst = pool.alloc(closed_sl->size, closed_sl->align);
            std::memset(dst, 0, closed_sl->size);
            const FieldEntry* arr = closed_sl->fields.entries_begin();
            for (uint32_t i = 0; i < closed_sl->fields.count; ++i) {
                const auto& cv = std::get<Value>(live_bound[i]->value.data);
                const ShapeLayout* fsl = cv.shape();
                if (fsl && fsl->size > 0 && cv.ptr) {
                    std::memcpy(dst + arr[i].offset(), cv.ptr, fsl->size);
                }
            }
            return AbstractValue::constant(Value{closed_addr, dst});
        } catch (const std::runtime_error&) {
            return AbstractValue::shaped(closed_sl);
        }
    }

    if (closed_sl->fields.count > opts.max_struct_fields) {
        return AbstractValue::shaped(closed_sl);
    }
    std::vector<std::pair<uint32_t, AbstractValue>> known;
    for (uint32_t i = 0; i < live_bound.size(); ++i) {
        const auto& fv = live_bound[i]->value;
        if (!fv.is_top() && !fv.is_bottom() && !is_all_unknown_shaped(fv)) {
            known.emplace_back(i, fv);
        }
    }
    return AbstractValue::shaped(closed_sl, std::move(known));
}

AbstractValue merge_branch_stacks(const ShapeArena& shapes, const ConstPropOptions& opts,
                                  FrameStack& dst, const FrameStack& then_fs,
                                  const FrameStack& else_fs,
                                  const AbstractValue& then_val,
                                  const AbstractValue& else_val) {
    const auto t_flow = then_fs.current().flow;
    const auto e_flow = else_fs.current().flow;
    AbstractValue merged_break = join_values(
        shapes, opts, then_fs.current().break_acc, else_fs.current().break_acc);

    if (t_flow == FlowState::Normal && e_flow != FlowState::Normal) {
        dst = then_fs;
        dst.current().break_acc = std::move(merged_break);
        return then_val;
    }
    if (e_flow == FlowState::Normal && t_flow != FlowState::Normal) {
        dst = else_fs;
        dst.current().break_acc = std::move(merged_break);
        return else_val;
    }
    if (t_flow != FlowState::Normal && e_flow != FlowState::Normal) {
        dst.current().break_acc = std::move(merged_break);
        dst.current().flow = (t_flow == FlowState::Broke || e_flow == FlowState::Broke)
                                 ? FlowState::Broke
                                 : FlowState::Diverged;
        return AbstractValue::bottom();
    }

    const size_t n = std::min({dst.active_frames.size(),
                               then_fs.active_frames.size(),
                               else_fs.active_frames.size()});
    std::unordered_set<uint64_t> invalidated_new_slots;
    for (size_t fi = 0; fi < n; ++fi) {
        const uint32_t pre_next_slot = dst.active_frames[fi].next_slot_id;
        const FrameEnv& tf = then_fs.active_frames[fi];
        const FrameEnv& ef = else_fs.active_frames[fi];
        FrameEnv out;
        out.frame_id = dst.active_frames[fi].frame_id;
        out.next_slot_id = std::max(tf.next_slot_id, ef.next_slot_id);
        out.next_alloc_seq = std::max(tf.next_alloc_seq, ef.next_alloc_seq);
        out.mode = (tf.mode == FrameEnv::Mode::Static && ef.mode == FrameEnv::Mode::Static)
                       ? FrameEnv::Mode::Static
                       : FrameEnv::Mode::Dynamic;
        out.flow = FlowState::Normal;
        out.break_acc = (fi + 1 == n)
                            ? merged_break
                            : join_values(shapes, opts, tf.break_acc, ef.break_acc);

        for (const auto& [sid, ts] : tf.slots) {
            auto eit = ef.slots.find(sid);
            if (eit == ef.slots.end()) {
                out.mode = FrameEnv::Mode::Dynamic;
                if (sid >= pre_next_slot) {
                    invalidated_new_slots.insert((uint64_t(out.frame_id) << 32) | sid);
                }
                continue;
            }
            const SlotEntry& es = eit->second;
            if (ts.is_live == es.is_live && ts.is_mut == es.is_mut &&
                ts.sym == es.sym && ts.alloc_seq == es.alloc_seq) {
                SlotEntry merged_slot = ts;
                merged_slot.value = join_values(shapes, opts, ts.value, es.value);
                out.slots.emplace(sid, std::move(merged_slot));
                if (ts.sym != 0) {
                    out.field_map[ts.sym] = sid;
                }
            } else {
                out.mode = FrameEnv::Mode::Dynamic;
                if (sid >= pre_next_slot) {
                    invalidated_new_slots.insert((uint64_t(out.frame_id) << 32) | sid);
                }
            }
        }
        for (const auto& [sid, _] : ef.slots) {
            if (!tf.slots.contains(sid)) {
                out.mode = FrameEnv::Mode::Dynamic;
                if (sid >= pre_next_slot) {
                    invalidated_new_slots.insert((uint64_t(out.frame_id) << 32) | sid);
                }
            }
        }
        dst.active_frames[fi] = std::move(out);
    }

    AbstractValue joined = join_values(shapes, opts, then_val, else_val);
    if (const auto* ss = std::get_if<SymbolicSlot>(&joined.data)) {
        if (invalidated_new_slots.contains((uint64_t(ss->frame_id) << 32) | ss->slot_id)) {
            return AbstractValue::shaped(shape_ptr_of(shapes.pointer_shape));
        }
    }
    return joined;
}

// ============================================================================
// 4. AST Structural Utilities
// ============================================================================

size_t count_expr_nodes(const Ast::Expr* expr, size_t limit) {
    if (!expr) return 0;
    size_t count = 0;
    std::vector<const Ast::Expr*> stack{expr};
    while (!stack.empty() && count <= limit) {
        const Ast::Expr* e = stack.back();
        stack.pop_back();
        if (!e) continue;
        ++count;
        if (const auto* seq = std::get_if<Ast::SequenceExpr>(&e->node)) {
            for (const auto& item : seq->items) stack.push_back(item.get());
        } else if (const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node)) {
            for (const auto& arg : b->args) stack.push_back(arg.get());
        }
    }
    return count;
}

BodyScanInfo scan_proto_body(const Ast::Expr* expr) {
    BodyScanInfo info;
    if (!expr) return info;
    std::unordered_set<const Ast::Expr*> visited;
    std::vector<const Ast::Expr*> stack{expr};
    while (!stack.empty()) {
        const Ast::Expr* e = stack.back();
        stack.pop_back();
        if (!e || !visited.insert(e).second) continue;
        if (const auto* seq = std::get_if<Ast::SequenceExpr>(&e->node)) {
            for (const auto& item : seq->items) stack.push_back(item.get());
        } else if (const auto* b = std::get_if<Ast::BuiltinExpr>(&e->node)) {
            if (b->kind == Ast::BuiltinKind::Bind) info.has_direct_bind = true;
            if (b->kind == Ast::BuiltinKind::Evaluate || b->kind == Ast::BuiltinKind::Branch) {
                info.has_eval_or_branch = true;
            }
            for (const auto& arg : b->args) stack.push_back(arg.get());
        }
    }
    return info;
}

void collect_ast_protos(const Ast::Expr* expr, std::vector<const Ast::Expr*>& out,
                        std::unordered_set<const Ast::Expr*>& seen_exprs,
                        std::unordered_set<const Ast::Expr*>& seen_protos) {
    if (!expr || !seen_exprs.insert(expr).second) return;
    if (const auto* ve = std::get_if<Ast::ValueExpr>(&expr->node)) {
        collect_ast_protos_in_value(ve->value, out, seen_protos);
    } else if (const auto* seq = std::get_if<Ast::SequenceExpr>(&expr->node)) {
        for (const auto& item : seq->items) {
            collect_ast_protos(item.get(), out, seen_exprs, seen_protos);
        }
    } else if (const auto* b = std::get_if<Ast::BuiltinExpr>(&expr->node)) {
        for (const auto& arg : b->args) {
            collect_ast_protos(arg.get(), out, seen_exprs, seen_protos);
        }
    }
}

} // namespace Detail
} // namespace reverSilly::Lang::Opt
