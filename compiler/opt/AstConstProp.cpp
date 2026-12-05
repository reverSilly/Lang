#include "AstConstProp.h"
#include "AstConstPropInternal.h"

#include "../runtime/AstValueBridge.h"
#include "../runtime/PureOps.h"
#include "../utility/Overloaded.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <unordered_set>

namespace reverSilly::Lang::Opt {

using namespace Runtime;
using namespace Detail;

namespace {

// ============================================================================
// 1. Phase 1 Abstract Interpreter
// ============================================================================

enum class BranchDecision : uint8_t {
    Unvisited,
    FoldToThen,
    FoldToElse,
    KeepOriginal,
};

struct ExprRecord {
    bool visited = false;
    AbstractValue summary = AbstractValue::bottom();
    bool pure = true;
    BranchDecision branch_dec = BranchDecision::Unvisited;
    bool branch_cond_is_raw1 = true;
    bool branch_then_is_proto = true;
    bool branch_else_is_proto = true;
};

struct EvalRes {
    AbstractValue val = AbstractValue::bottom();
    bool pure = false;
};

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
            fs.active_frames.push_back(FrameEnv{});
            eval_expr(root.get(), fs, /*branch_depth=*/0);
        }

        // Cover all uncalled AstProtoVal bodies (#new coroutine bodies, closures, etc.)
        // with an independent root frame at branch_depth = 1.
        std::vector<const Ast::Expr*> all_protos;
        std::unordered_set<const Ast::Expr*> seen_exprs;
        std::unordered_set<const Ast::Expr*> seen_protos;
        collect_ast_protos(root.get(), all_protos, seen_exprs, seen_protos);
        for (size_t i = 0; i < all_protos.size(); ++i) {
            const Ast::Expr* body = all_protos[i];
            collect_ast_protos(body, all_protos, seen_exprs, seen_protos);
            auto it = records.find(body);
            if (it == records.end() || !it->second.visited) {
                FrameStack fs;
                fs.active_frames.push_back(FrameEnv{});
                eval_expr(body, fs, /*branch_depth=*/1);
            }
        }
    }

private:
    std::vector<const Ast::Expr*> active_protos_;
    std::unordered_set<const Ast::Expr*> self_recursive_protos_;

    void record_expr(const Ast::Expr* expr, const AbstractValue& val, bool pure) {
        auto& rec = records[expr];
        if (!rec.visited) {
            rec.visited = true;
            rec.summary = val;
            rec.pure = pure;
        } else {
            rec.summary = join_values(rt.shapes, opts, rec.summary, val);
            rec.pure = rec.pure && pure;
        }
    }

    void record_branch(const Ast::Expr* expr, BranchDecision dec,
                       bool cond_raw1, bool then_proto, bool else_proto) {
        auto& rec = records[expr];
        if (rec.branch_dec == BranchDecision::Unvisited) {
            rec.branch_dec = dec;
        } else if (rec.branch_dec != dec) {
            rec.branch_dec = BranchDecision::KeepOriginal;
        }
        rec.branch_cond_is_raw1 = rec.branch_cond_is_raw1 && cond_raw1;
        rec.branch_then_is_proto = rec.branch_then_is_proto && then_proto;
        rec.branch_else_is_proto = rec.branch_else_is_proto && else_proto;
    }

    bool is_high_confidence_bug(Diagnostic::Kind k) const noexcept {
        return k == Diagnostic::Kind::DivByZero ||
               k == Diagnostic::Kind::WriteToImmutable ||
               k == Diagnostic::Kind::WriteShapeMismatch;
    }

    void emit_trap(const Ast::Expr* expr, Diagnostic::Kind kind, std::string msg,
                   FrameStack& fs, size_t branch_depth) {
        fs.current().flow = FlowState::Diverged;
        if (opts.trap_policy == TrapPolicy::PreserveRuntimeTrap) {
            return;
        }
        if (branch_depth == 0) {
            auto sev = (opts.trap_policy == TrapPolicy::RejectUnconditional)
                           ? Diagnostic::Severity::Error
                           : Diagnostic::Severity::Warning;
            diagnostics.push_back(Diagnostic{sev, kind, expr, std::move(msg)});
            ++stats.diagnostics_emitted;
        } else if (is_high_confidence_bug(kind)) {
            diagnostics.push_back(Diagnostic{Diagnostic::Severity::Warning, kind, expr, std::move(msg)});
            ++stats.diagnostics_emitted;
        }
    }

    std::optional<uint8_t> as_const_raw1(const AbstractValue& v) const noexcept {
        const auto* cv = std::get_if<Value>(&v.data);
        if (!cv || cv->shape_addr != rt.shapes.raw1_shape || !cv->ptr) return std::nullopt;
        return *cv->ptr;
    }

    std::optional<SymbolId> as_const_symbol(const AbstractValue& v) const noexcept {
        const auto* cv = std::get_if<Value>(&v.data);
        if (!cv || cv->shape_addr != rt.shapes.symbol_shape || !cv->ptr) return std::nullopt;
        SymbolId sym = 0;
        std::memcpy(&sym, cv->ptr, sizeof(SymbolId));
        return sym;
    }

    std::optional<PointerLayout> as_const_pointer(const AbstractValue& v) const noexcept {
        const auto* cv = std::get_if<Value>(&v.data);
        if (!cv || cv->shape_addr != rt.shapes.pointer_shape || !cv->ptr) return std::nullopt;
        PointerLayout p{};
        std::memcpy(&p, cv->ptr, sizeof(PointerLayout));
        return p;
    }

    std::optional<uint64_t> as_const_proto_id(const AbstractValue& v) const noexcept {
        const auto* cv = std::get_if<Value>(&v.data);
        if (!cv || cv->shape_addr != rt.shapes.prototype_shape || !cv->ptr) return std::nullopt;
        uint64_t pid = 0;
        std::memcpy(&pid, cv->ptr, sizeof(uint64_t));
        return pid;
    }

    EvalRes eval_expr(const Ast::Expr* expr, FrameStack& fs, size_t branch_depth) {
        if (!expr) {
            return {AbstractValue::top(), false};
        }
        EvalRes res = std::visit(Utility::Overloaded{
            [&](const Ast::ValueExpr& ve) -> EvalRes {
                uint8_t* m = rt.mark();
                Value v = intern_ast_value(rt, ve.value);
                AbstractValue av = persist_value(rt, pool, v);
                rt.reset(m);
                return {std::move(av), true};
            },
            [&](const Ast::SequenceExpr& seq) -> EvalRes {
                if (seq.items.empty()) {
                    return {AbstractValue::top(), false};
                }
                bool all_pure = true;
                AbstractValue last = AbstractValue::top();
                for (const auto& item : seq.items) {
                    EvalRes r = eval_expr(item.get(), fs, branch_depth);
                    all_pure = all_pure && r.pure;
                    if (fs.current().flow != FlowState::Normal) {
                        return {AbstractValue::bottom(), false};
                    }
                    last = std::move(r.val);
                }
                return {std::move(last), all_pure};
            },
            [&](const Ast::BuiltinExpr& b) -> EvalRes {
                return eval_builtin(expr, b, fs, branch_depth);
            },
        }, expr->node);

        record_expr(expr, res.val, res.pure);
        return res;
    }

    EvalRes eval_builtin(const Ast::Expr* expr, const Ast::BuiltinExpr& b,
                         FrameStack& fs, size_t branch_depth) {
        std::vector<EvalRes> args;
        args.reserve(b.args.size());
        bool args_pure = true;
        for (const auto& arg : b.args) {
            EvalRes r = eval_expr(arg.get(), fs, branch_depth);
            args_pure = args_pure && r.pure;
            if (fs.current().flow != FlowState::Normal) {
                return {AbstractValue::bottom(), false};
            }
            args.push_back(std::move(r));
        }

        const auto ptr_sl = shape_ptr_of(rt.shapes.pointer_shape);
        const auto raw1_sl = shape_ptr_of(rt.shapes.raw1_shape);
        const auto handle_sl = shape_ptr_of(rt.shapes.handle_shape);
        const auto sym_sl = shape_ptr_of(rt.shapes.symbol_shape);

        using K = Ast::BuiltinKind;
        switch (b.kind) {
            case K::This:
                return {AbstractValue::sym_frame(fs.current().frame_id), args_pure};
            case K::Caller:
                return {AbstractValue::shaped(handle_sl), args_pure};
            case K::In:
                return {AbstractValue::shaped(ptr_sl), args_pure};

            case K::Shape: {
                if (args.size() != 1) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#shape arity mismatch", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                const ShapeLayout* sl = args[0].val.shape_layout(rt.shapes);
                if (sl) {
                    return {make_shape_ptr(rt, pool, sl), args_pure};
                }
                return {AbstractValue::shaped(ptr_sl), args_pure};
            }

            case K::Allocate: {
                if (args.size() != 2) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#allocate arity mismatch", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                auto sp = as_const_pointer(args[0].val);
                auto mb = as_const_raw1(args[1].val);
                if (sp && rt.shapes.is_valid_shape_ptr(*sp) && mb) {
                    const ShapeLayout* target_sl = shape_ptr_of(sp->addr);
                    AbstractValue init_val = (target_sl->size == 0)
                                                 ? AbstractValue::constant(Value{sp->addr, nullptr})
                                                 : AbstractValue::shaped(target_sl);
                    uint32_t sid = fs.current().alloc_slot(/*is_live=*/false, *mb != 0, std::move(init_val));
                    return {AbstractValue::sym_slot(SymbolicSlot{
                                fs.current().frame_id, sid, {}, target_sl, static_cast<uint8_t>(*mb != 0 ? 1 : 0)}),
                            false};
                }
                fs.current().mode = FrameEnv::Mode::Dynamic;
                return {AbstractValue::shaped(ptr_sl), false};
            }

            case K::AllocateVal: {
                if (args.size() != 2) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#allocate_val arity mismatch", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                const ShapeLayout* sl = args[0].val.shape_layout(rt.shapes);
                auto mb = as_const_raw1(args[1].val);
                if (sl && mb) {
                    uint32_t sid = fs.current().alloc_slot(/*is_live=*/true, *mb != 0, args[0].val);
                    return {AbstractValue::sym_slot(SymbolicSlot{
                                fs.current().frame_id, sid, {}, sl, static_cast<uint8_t>(*mb != 0 ? 1 : 0)}),
                            false};
                }
                fs.current().mode = FrameEnv::Mode::Dynamic;
                return {AbstractValue::shaped(ptr_sl), false};
            }

            case K::Touch: {
                if (args.size() != 1) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#touch arity mismatch", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    if (ss->frame_id != fs.current().frame_id || !ss->field_path.empty()) {
                        emit_trap(expr, Diagnostic::Kind::DerefUninitOrDropped,
                                  "#touch requires direct slot in current frame", fs, branch_depth);
                        return {AbstractValue::bottom(), false};
                    }
                    auto it = fs.current().slots.find(ss->slot_id);
                    if (it == fs.current().slots.end()) {
                        if (fs.current().mode == FrameEnv::Mode::Static) {
                            emit_trap(expr, Diagnostic::Kind::DerefUninitOrDropped,
                                      "#touch on dropped slot", fs, branch_depth);
                            return {AbstractValue::bottom(), false};
                        }
                    } else if (it->second.is_live) {
                        emit_trap(expr, Diagnostic::Kind::DerefUninitOrDropped,
                                  "#touch on already live slot", fs, branch_depth);
                        return {AbstractValue::bottom(), false};
                    } else {
                        it->second.is_live = true;
                    }
                }
                return {make_unit(rt), false};
            }

            case K::Bind: {
                if (args.size() != 2) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#bind arity mismatch", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                auto sym = as_const_symbol(args[0].val);
                const auto* ss = std::get_if<SymbolicSlot>(&args[1].val.data);
                if (sym && ss && ss->field_path.empty()) {
                    auto& cur = fs.current();
                    auto it = cur.slots.find(ss->slot_id);
                    const bool bad_target = (ss->frame_id != cur.frame_id) ||
                                            (it == cur.slots.end()) ||
                                            (it->second.sym != 0) ||
                                            cur.field_map.contains(*sym);
                    if (bad_target) {
                        if (cur.mode == FrameEnv::Mode::Static) {
                            return {make_raw1(rt, pool, false), false};
                        }
                        return {AbstractValue::shaped(raw1_sl), false};
                    }
                    cur.field_map[*sym] = ss->slot_id;
                    it->second.sym = *sym;
                    return {make_raw1(rt, pool, true), false};
                }
                fs.current().mode = FrameEnv::Mode::Dynamic;
                if (!sym) {
                    fs.current().field_map.clear();
                }
                return {AbstractValue::shaped(raw1_sl), false};
            }

            case K::Drop: {
                if (args.size() != 1) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#drop arity mismatch", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    if (!ss->field_path.empty()) {
                        emit_trap(expr, Diagnostic::Kind::DerefUninitOrDropped,
                                  "#drop on sub-field pointer", fs, branch_depth);
                        return {AbstractValue::bottom(), false};
                    }
                    FrameEnv* target = fs.find(ss->frame_id);
                    if (!target) {
                        emit_trap(expr, Diagnostic::Kind::DerefUninitOrDropped,
                                  "#drop on dead frame slot", fs, branch_depth);
                        return {AbstractValue::bottom(), false};
                    }
                    if (!target->slots.contains(ss->slot_id)) {
                        if (target->mode == FrameEnv::Mode::Static) {
                            emit_trap(expr, Diagnostic::Kind::DerefUninitOrDropped,
                                      "#drop on already dropped slot", fs, branch_depth);
                            return {AbstractValue::bottom(), false};
                        }
                    } else {
                        target->drop_slot(ss->slot_id);
                    }
                } else {
                    for (auto& f : fs.active_frames) {
                        f.clobber_all();
                    }
                }
                return {make_unit(rt), false};
            }

            case K::Field: {
                if (args.size() != 2) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#field arity mismatch", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                const ShapeLayout* p_sl = args[0].val.shape_layout(rt.shapes);
                const ShapeLayout* s_sl = args[1].val.shape_layout(rt.shapes);
                const bool validated = (p_sl == ptr_sl && s_sl == sym_sl);
                if (p_sl && p_sl != ptr_sl) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#field ptr is not Pointer", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                if (s_sl && s_sl != sym_sl) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#field sym is not Symbol", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                auto sym = as_const_symbol(args[1].val);
                if (!sym) {
                    return {AbstractValue::shaped(ptr_sl), args_pure && validated};
                }
                if (auto p = as_const_pointer(args[0].val)) {
                    PointerLayout out = shape_field_of(*p, *sym);
                    return {make_const_scalar<PointerLayout>(pool, rt.shapes.pointer_shape, out),
                            args_pure && validated};
                }
                if (const auto* sf = std::get_if<SymbolicFrame>(&args[0].val.data)) {
                    FrameEnv* frame = fs.find(sf->frame_id);
                    if (!frame) {
                        return {AbstractValue::shaped(ptr_sl), args_pure && validated};
                    }
                    auto fit = frame->field_map.find(*sym);
                    if (fit != frame->field_map.end()) {
                        auto sit = frame->slots.find(fit->second);
                        if (sit != frame->slots.end()) {
                            const ShapeLayout* slot_sl = sit->second.value.shape_layout(rt.shapes);
                            return {AbstractValue::sym_slot(SymbolicSlot{
                                        sf->frame_id, fit->second, {}, slot_sl,
                                        static_cast<uint8_t>(sit->second.is_mut ? 1 : 0)}),
                                    args_pure && validated};
                        }
                    }
                    if (frame->mode == FrameEnv::Mode::Static) {
                        return {make_null_ptr(rt, pool), args_pure && validated};
                    }
                    return {AbstractValue::shaped(ptr_sl), args_pure && validated};
                }
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    if (!ss->target_shape) {
                        return {AbstractValue::shaped(ptr_sl), args_pure && validated};
                    }
                    const FieldEntry* arr = ss->target_shape->fields.entries_begin();
                    for (uint32_t i = 0; i < ss->target_shape->fields.count; ++i) {
                        if (arr[i].sym == *sym) {
                            SymbolicSlot next = *ss;
                            next.field_path.push_back(i);
                            next.target_shape = shape_ptr_of(arr[i].sub_shape_addr());
                            next.mutability = (ss->mutability && arr[i].mutability()) ? 1 : 0;
                            return {AbstractValue::sym_slot(std::move(next)), args_pure && validated};
                        }
                    }
                    return {make_null_ptr(rt, pool), args_pure && validated};
                }
                return {AbstractValue::shaped(ptr_sl), args_pure && validated};
            }

            case K::Deref: {
                if (args.size() != 1) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#deref arity mismatch", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                const ShapeLayout* p_sl = args[0].val.shape_layout(rt.shapes);
                if (p_sl && p_sl != ptr_sl) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#deref arg is not Pointer", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                if (auto p = as_const_pointer(args[0].val)) {
                    if (p->is_null()) {
                        emit_trap(expr, Diagnostic::Kind::DerefNullPtr, "#deref null pointer", fs, branch_depth);
                        return {AbstractValue::bottom(), false};
                    }
                    if (p->shape_ptr != 0 && rt.shapes.owns(p->shape_ptr) && p->addr != 0) {
                        try {
                            uint8_t* m = rt.mark();
                            Value v = rt.deref(*p);
                            AbstractValue av = persist_value(rt, pool, v);
                            rt.reset(m);
                            return {std::move(av), args_pure};
                        } catch (const std::runtime_error&) {
                            return {AbstractValue::shaped(shape_ptr_of(p->shape_ptr)), false};
                        }
                    }
                    return {AbstractValue::top(), false};
                }
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    FrameEnv* frame = fs.find(ss->frame_id);
                    if (!frame) {
                        emit_trap(expr, Diagnostic::Kind::DerefUninitOrDropped,
                                  "#deref on dead frame slot", fs, branch_depth);
                        return {AbstractValue::bottom(), false};
                    }
                    auto it = frame->slots.find(ss->slot_id);
                    if (it == frame->slots.end()) {
                        if (frame->mode == FrameEnv::Mode::Static) {
                            emit_trap(expr, Diagnostic::Kind::DerefUninitOrDropped,
                                      "#deref on dropped slot", fs, branch_depth);
                            return {AbstractValue::bottom(), false};
                        }
                        return {ss->target_shape ? AbstractValue::shaped(ss->target_shape)
                                                 : AbstractValue::top(),
                                false};
                    }
                    if (!it->second.is_live) {
                        emit_trap(expr, Diagnostic::Kind::DerefUninitOrDropped,
                                  "#deref on uninitialized slot", fs, branch_depth);
                        return {AbstractValue::bottom(), false};
                    }
                    AbstractValue out = read_field_at(it->second.value, ss->field_path);
                    return {std::move(out), args_pure};
                }
                return {AbstractValue::top(), false};
            }

            case K::Write: {
                if (args.size() != 2) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#write arity mismatch", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                const ShapeLayout* p_sl = args[0].val.shape_layout(rt.shapes);
                if (p_sl && p_sl != ptr_sl) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#write target is not Pointer", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                const ShapeLayout* val_sl = args[1].val.shape_layout(rt.shapes);
                if (const auto* ss = std::get_if<SymbolicSlot>(&args[0].val.data)) {
                    if (ss->target_shape && val_sl && ss->target_shape != val_sl) {
                        emit_trap(expr, Diagnostic::Kind::WriteShapeMismatch,
                                  "#write value shape mismatch", fs, branch_depth);
                        return {AbstractValue::bottom(), false};
                    }
                    FrameEnv* frame = fs.find(ss->frame_id);
                    if (!frame) {
                        emit_trap(expr, Diagnostic::Kind::DerefUninitOrDropped,
                                  "#write on dead frame slot", fs, branch_depth);
                        return {AbstractValue::bottom(), false};
                    }
                    auto it = frame->slots.find(ss->slot_id);
                    if (it == frame->slots.end()) {
                        if (frame->mode == FrameEnv::Mode::Static) {
                            emit_trap(expr, Diagnostic::Kind::DerefUninitOrDropped,
                                      "#write on dropped slot", fs, branch_depth);
                            return {AbstractValue::bottom(), false};
                        }
                        fs.weaken_all_mut_slots(rt.shapes);
                        return {make_unit(rt), false};
                    }
                    if (ss->field_path.empty()) {
                        if (!it->second.is_live) {
                            it->second.is_live = true;
                            it->second.value = args[1].val.is_top() && ss->target_shape
                                                   ? AbstractValue::shaped(ss->target_shape)
                                                   : args[1].val;
                        } else if (!it->second.is_mut) {
                            emit_trap(expr, Diagnostic::Kind::WriteToImmutable,
                                      "#write to live immutable slot", fs, branch_depth);
                            return {AbstractValue::bottom(), false};
                        } else {
                            it->second.value = args[1].val.is_top() && ss->target_shape
                                                   ? AbstractValue::shaped(ss->target_shape)
                                                   : args[1].val;
                        }
                    } else {
                        if (!it->second.is_live) {
                            emit_trap(expr, Diagnostic::Kind::DerefUninitOrDropped,
                                      "#write sub-field of uninitialized slot", fs, branch_depth);
                            return {AbstractValue::bottom(), false};
                        }
                        if (ss->mutability == 0) {
                            emit_trap(expr, Diagnostic::Kind::WriteToImmutable,
                                      "#write to immutable sub-field", fs, branch_depth);
                            return {AbstractValue::bottom(), false};
                        }
                        it->second.value = write_field_at(
                            rt, pool, opts, it->second.value, ss->field_path, args[1].val);
                    }
                    return {make_unit(rt), false};
                }
                if (auto p = as_const_pointer(args[0].val)) {
                    if (p->is_null()) {
                        emit_trap(expr, Diagnostic::Kind::DerefNullPtr, "#write null pointer", fs, branch_depth);
                        return {AbstractValue::bottom(), false};
                    }
                    if (p->mutability == 0) {
                        emit_trap(expr, Diagnostic::Kind::WriteToImmutable, "#write to immutable pointer", fs, branch_depth);
                        return {AbstractValue::bottom(), false};
                    }
                }
                fs.weaken_all_mut_slots(rt.shapes);
                return {make_unit(rt), false};
            }

            case K::Break: {
                if (args.size() != 1) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#break arity mismatch", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                auto& cur = fs.current();
                cur.break_acc = join_values(rt.shapes, opts, cur.break_acc, args[0].val);
                cur.flow = FlowState::Broke;
                return {AbstractValue::bottom(), false};
            }

            case K::Resume:
                fs.weaken_all_mut_slots(rt.shapes);
                return {make_unit(rt), false};

            case K::New:
                return {AbstractValue::shaped(handle_sl), false};
            case K::Destroy:
                return {AbstractValue::shaped(raw1_sl), false};
            case K::CoroRootFrame:
                return {AbstractValue::shaped(ptr_sl), false};

            case K::Evaluate: {
                if (args.size() != 1) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#evaluate arity mismatch", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                const ShapeLayout* proto_sl = shape_ptr_of(rt.shapes.prototype_shape);
                const ShapeLayout* arg_sl = args[0].val.shape_layout(rt.shapes);
                if (arg_sl && arg_sl != proto_sl) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#evaluate arg is not Prototype", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                EvalRes body_res = eval_proto_value(expr, args[0].val, fs, branch_depth);
                return {std::move(body_res.val), args_pure && body_res.pure};
            }

            case K::Branch: {
                if (args.size() != 3) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#branch arity mismatch", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                const ShapeLayout* proto_sl = shape_ptr_of(rt.shapes.prototype_shape);
                const ShapeLayout* c_sl = args[0].val.shape_layout(rt.shapes);
                const ShapeLayout* t_sl = args[1].val.shape_layout(rt.shapes);
                const ShapeLayout* e_sl = args[2].val.shape_layout(rt.shapes);
                const bool cond_ok = (c_sl == raw1_sl);
                const bool then_ok = (t_sl == proto_sl);
                const bool else_ok = (e_sl == proto_sl);
                if (c_sl && !cond_ok) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#branch cond is not raw1", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                if ((t_sl && !then_ok) || (e_sl && !else_ok)) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#branch arm is not Prototype", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                const bool arms_valid = cond_ok && then_ok && else_ok;

                if (auto cond = as_const_raw1(args[0].val)) {
                    const bool take_then = (*cond != 0);
                    record_branch(expr, take_then ? BranchDecision::FoldToThen : BranchDecision::FoldToElse,
                                  cond_ok, then_ok, else_ok);
                    EvalRes arm_res = eval_proto_value(expr, take_then ? args[1].val : args[2].val, fs, branch_depth);
                    return {std::move(arm_res.val), args_pure && arms_valid && arm_res.pure};
                }

                record_branch(expr, BranchDecision::KeepOriginal, cond_ok, then_ok, else_ok);
                FrameStack then_fs = fs;
                FrameStack else_fs = fs;
                EvalRes then_res = eval_proto_value(expr, args[1].val, then_fs, branch_depth + 1);
                EvalRes else_res = eval_proto_value(expr, args[2].val, else_fs, branch_depth + 1);
                AbstractValue merged = merge_branch_stacks(
                    rt.shapes, opts, fs, then_fs, else_fs, then_res.val, else_res.val);
                bool pure = args_pure && arms_valid && then_res.pure && else_res.pure &&
                            fs.current().flow == FlowState::Normal;
                return {std::move(merged), pure};
            }

            case K::Block: {
                if (args.size() < 2 || ((args.size() - 2) % 3) != 0) {
                    emit_trap(expr, Diagnostic::Kind::InvalidBuiltinArgShape, "#block arity mismatch", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                auto pid = as_const_proto_id(args[0].val);
                auto is_mut = as_const_raw1(args[1].val);
                if (!pid) {
                    fs.current().mode = FrameEnv::Mode::Dynamic;
                    fs.weaken_all_mut_slots(rt.shapes);
                    return {AbstractValue::shaped(ptr_sl), false};
                }
                const PrototypeObject* obj = rt.prototypes.get(*pid);
                const auto* ap = obj ? std::get_if<AstProto>(&obj->payload) : nullptr;
                if (!ap || !ap->ast || count_expr_nodes(ap->ast.get(), opts.max_eval_nodes) > opts.max_eval_nodes) {
                    fs.current().mode = FrameEnv::Mode::Dynamic;
                    fs.weaken_all_mut_slots(rt.shapes);
                    return {AbstractValue::shaped(ptr_sl), false};
                }
                if (std::find(active_protos_.begin(), active_protos_.end(), ap->ast.get()) != active_protos_.end()) {
                    self_recursive_protos_.insert(ap->ast.get());
                    fs.current().flow = FlowState::Diverged;
                    return {AbstractValue::bottom(), false};
                }

                FrameEnv child;
                child.frame_id = fs.next_frame_id++;
                for (size_t i = 2; i < args.size(); i += 3) {
                    auto sym = as_const_symbol(args[i].val);
                    const ShapeLayout* vsl = args[i + 1].val.shape_layout(rt.shapes);
                    auto sm = as_const_raw1(args[i + 2].val);
                    if (sym && vsl && sm && !child.field_map.contains(*sym)) {
                        uint32_t sid = child.alloc_slot(/*is_live=*/true, *sm != 0, args[i + 1].val);
                        child.slots[sid].sym = *sym;
                        child.field_map[*sym] = sid;
                    } else {
                        child.mode = FrameEnv::Mode::Dynamic;
                    }
                }

                fs.active_frames.push_back(std::move(child));
                active_protos_.push_back(ap->ast.get());
                eval_expr(ap->ast.get(), fs, branch_depth);
                active_protos_.pop_back();

                FrameEnv done = std::move(fs.active_frames.back());
                fs.active_frames.pop_back();

                if (done.flow == FlowState::Diverged && done.break_acc.is_bottom()) {
                    fs.current().flow = FlowState::Diverged;
                    return {AbstractValue::bottom(), false};
                }

                AbstractValue block_val = AbstractValue::bottom();
                if (done.flow == FlowState::Normal) {
                    AbstractValue ft = close_static_frame(rt, pool, opts, done);
                    block_val = join_values(rt.shapes, opts, done.break_acc, ft);
                } else {
                    block_val = done.break_acc;
                }

                const ShapeLayout* res_sl = block_val.shape_layout(rt.shapes);
                if (res_sl && is_mut) {
                    uint32_t sid = fs.current().alloc_slot(/*is_live=*/true, *is_mut != 0, std::move(block_val));
                    return {AbstractValue::sym_slot(SymbolicSlot{
                                fs.current().frame_id, sid, {}, res_sl,
                                static_cast<uint8_t>(*is_mut != 0 ? 1 : 0)}),
                            false};
                }
                fs.current().mode = FrameEnv::Mode::Dynamic;
                return {AbstractValue::shaped(ptr_sl), false};
            }
        }
        return {AbstractValue::top(), false};
    }

    EvalRes eval_proto_value(const Ast::Expr* site, const AbstractValue& proto_val,
                             FrameStack& fs, size_t branch_depth) {
        auto pid = as_const_proto_id(proto_val);
        if (!pid) {
            fs.current().clobber_all();
            return {AbstractValue::top(), false};
        }
        const PrototypeObject* obj = rt.prototypes.get(*pid);
        if (!obj) {
            fs.current().clobber_all();
            return {AbstractValue::top(), false};
        }
        return std::visit(Utility::Overloaded{
            [&](const IntrinsicProto& ip) -> EvalRes {
                return eval_intrinsic_abstract(site, ip.spec, fs, branch_depth);
            },
            [&](const AstProto& ap) -> EvalRes {
                if (!ap.ast) {
                    return {AbstractValue::top(), false};
                }
                const Ast::Expr* body = ap.ast.get();
                if (std::find(active_protos_.begin(), active_protos_.end(), body) != active_protos_.end()) {
                    self_recursive_protos_.insert(body);
                    fs.current().flow = FlowState::Diverged;
                    return {AbstractValue::bottom(), false};
                }
                if (count_expr_nodes(body, opts.max_eval_nodes) > opts.max_eval_nodes) {
                    fs.current().clobber_all();
                    return {AbstractValue::top(), false};
                }

                const bool pre_known_rec = self_recursive_protos_.contains(body);
                FrameStack saved_fs;
                if (!pre_known_rec) {
                    saved_fs = fs;
                } else {
                    fs.weaken_all_mut_slots(rt.shapes);
                    if (scan_proto_body(body).has_direct_bind) {
                        fs.current().mode = FrameEnv::Mode::Dynamic;
                    }
                }

                active_protos_.push_back(body);
                EvalRes r = eval_expr(body, fs, branch_depth);
                active_protos_.pop_back();

                if (!pre_known_rec && self_recursive_protos_.contains(body)) {
                    fs = std::move(saved_fs);
                    fs.weaken_all_mut_slots(rt.shapes);
                    if (scan_proto_body(body).has_direct_bind) {
                        fs.current().mode = FrameEnv::Mode::Dynamic;
                    }
                    active_protos_.push_back(body);
                    r = eval_expr(body, fs, branch_depth);
                    active_protos_.pop_back();
                    return {std::move(r.val), false};
                }
                return {std::move(r.val), !pre_known_rec && r.pure && fs.current().flow == FlowState::Normal};
            },
            [&](const FfiProto& fp) -> EvalRes {
                fs.weaken_all_mut_slots(rt.shapes);
                const ShapeLayout* ret_sl = shape_ptr_of(fp.binding.ret_shape_addr);
                return {ret_sl ? AbstractValue::shaped(ret_sl) : AbstractValue::top(), false};
            },
            [&](const FfiBindPtrProto& fp) -> EvalRes {
                fs.weaken_all_mut_slots(rt.shapes);
                const ShapeLayout* ret_sl = shape_ptr_of(fp.spec.ret_shape_addr);
                return {ret_sl ? AbstractValue::shaped(ret_sl) : AbstractValue::top(), false};
            },
            [&](const BoundFfiProto& fp) -> EvalRes {
                fs.weaken_all_mut_slots(rt.shapes);
                const ShapeLayout* ret_sl = shape_ptr_of(fp.spec.ret_shape_addr);
                return {ret_sl ? AbstractValue::shaped(ret_sl) : AbstractValue::top(), false};
            },
            [&](const NativeProto&) -> EvalRes {
                fs.current().clobber_all();
                return {AbstractValue::top(), false};
            },
        }, obj->payload);
    }

    // ========================================================================
    // 2. All 6 Core Intrinsic Classes (100% delegating to Runtime::eval_intrinsic)
    // ========================================================================

    uint64_t raw_shape_for_width(uint8_t width) const noexcept {
        switch (width) {
            case 1: return rt.shapes.raw1_shape;
            case 2: return rt.shapes.raw2_shape;
            case 4: return rt.shapes.raw4_shape;
            case 8: return rt.shapes.raw8_shape;
            default: return 0;
        }
    }

    AbstractValue fallback_intrinsic_result(const IntrinsicSpec& spec) const {
        return std::visit(Utility::Overloaded{
            [&](const IntBinOp& op) {
                uint64_t sa = raw_shape_for_width(op.width);
                return sa ? AbstractValue::shaped(shape_ptr_of(sa)) : AbstractValue::top();
            },
            [&](const IntUnaryOp& op) {
                uint64_t sa = raw_shape_for_width(op.width);
                return sa ? AbstractValue::shaped(shape_ptr_of(sa)) : AbstractValue::top();
            },
            [&](const FloatBinOp& op) {
                uint64_t sa = raw_shape_for_width(op.width);
                return sa ? AbstractValue::shaped(shape_ptr_of(sa)) : AbstractValue::top();
            },
            [&](const CastOp& op) {
                uint64_t sa = raw_shape_for_width(op.to_width);
                return sa ? AbstractValue::shaped(shape_ptr_of(sa)) : AbstractValue::top();
            },
            [&](const CmpOp&) {
                return AbstractValue::shaped(shape_ptr_of(rt.shapes.raw1_shape));
            },
            [&](const RuntimeOp& op) {
                using K = RuntimeIntrinsicKind;
                switch (op.op) {
                    case K::FieldMapEmpty:
                    case K::FieldMapInsert:
                        return AbstractValue::shaped(shape_ptr_of(rt.shapes.field_map_shape));
                    case K::FieldMapIsEmpty:
                    case K::SymbolByteAt:
                    case K::BytesAt:
                        return AbstractValue::shaped(shape_ptr_of(rt.shapes.raw1_shape));
                    case K::FieldMapCount:
                    case K::SymbolByteLen:
                        return AbstractValue::shaped(shape_ptr_of(rt.shapes.raw8_shape));
                    case K::FieldMapGet:
                    case K::FieldMapPtrShape:
                    case K::InternShape:
                        return AbstractValue::shaped(shape_ptr_of(rt.shapes.pointer_shape));
                    case K::FieldMapAt:
                        return AbstractValue::shaped(shape_ptr_of(rt.shapes.field_entry_shape));
                    case K::SymbolInternBytes:
                        return AbstractValue::shaped(shape_ptr_of(rt.shapes.symbol_shape));
                    case K::SymbolToBytes:
                    case K::BytesSlice:
                    case K::BytesConcat:
                        return AbstractValue::top();
                }
                return AbstractValue::top();
            },
        }, spec);
    }

    struct SlotReq {
        SymbolId sym = 0;
        uint64_t expected_shape = 0;
        uint8_t expected_width = 0;
    };

    std::vector<SlotReq> intrinsic_slot_reqs(const IntrinsicSpec& spec) {
        auto sym_of = [&](const char* name) { return rt.symbols.intern(name); };
        return std::visit(Utility::Overloaded{
            [&](const IntBinOp& op) -> std::vector<SlotReq> {
                return {{op.lhs, 0, op.width}, {op.rhs, 0, op.width}};
            },
            [&](const IntUnaryOp& op) -> std::vector<SlotReq> {
                return {{op.src, 0, op.width}};
            },
            [&](const FloatBinOp& op) -> std::vector<SlotReq> {
                return {{op.lhs, 0, op.width}, {op.rhs, 0, op.width}};
            },
            [&](const CastOp& op) -> std::vector<SlotReq> {
                return {{op.src, 0, op.from_width}};
            },
            [&](const CmpOp& op) -> std::vector<SlotReq> {
                return {{op.lhs, 0, op.width}, {op.rhs, 0, op.width}};
            },
            [&](const RuntimeOp& op) -> std::vector<SlotReq> {
                using K = RuntimeIntrinsicKind;
                switch (op.op) {
                    case K::FieldMapEmpty:     return {};
                    case K::FieldMapIsEmpty:   return {{sym_of("map"), rt.shapes.field_map_shape, 0}};
                    case K::FieldMapCount:     return {{sym_of("map"), rt.shapes.field_map_shape, 0}};
                    case K::FieldMapGet:       return {{sym_of("map"), rt.shapes.field_map_shape, 0},
                                                       {sym_of("sym"), rt.shapes.symbol_shape, 0}};
                    case K::FieldMapAt:        return {{sym_of("map"), rt.shapes.field_map_shape, 0},
                                                       {sym_of("index"), rt.shapes.raw8_shape, 0}};
                    case K::FieldMapInsert:    return {{sym_of("map"), rt.shapes.field_map_shape, 0},
                                                       {sym_of("sym"), rt.shapes.symbol_shape, 0},
                                                       {sym_of("ptr"), rt.shapes.pointer_shape, 0}};
                    case K::FieldMapPtrShape:  return {{sym_of("ptr"), rt.shapes.pointer_shape, 0}};
                    case K::InternShape:       return {{sym_of("shape"), rt.shapes.shape_meta, 0}};
                    case K::SymbolByteLen:     return {{sym_of("sym"), rt.shapes.symbol_shape, 0}};
                    case K::SymbolByteAt:      return {{sym_of("sym"), rt.shapes.symbol_shape, 0},
                                                       {sym_of("index"), rt.shapes.raw8_shape, 0}};
                    case K::SymbolToBytes:     return {{sym_of("sym"), rt.shapes.symbol_shape, 0}};
                    case K::SymbolInternBytes: return {{sym_of("bytes"), 0, 0}};
                    case K::BytesAt:           return {{sym_of("bytes"), 0, 0},
                                                       {sym_of("index"), rt.shapes.raw8_shape, 0}};
                    case K::BytesSlice:        return {{sym_of("bytes"), 0, 0},
                                                       {sym_of("start"), rt.shapes.raw8_shape, 0},
                                                       {sym_of("len"), rt.shapes.raw8_shape, 0}};
                    case K::BytesConcat:       return {{sym_of("lhs"), 0, 0},
                                                       {sym_of("rhs"), 0, 0}};
                }
                return {};
            },
        }, spec);
    }

    template <typename U>
    std::optional<Diagnostic::Kind> check_int_bin_ub_typed(IntBinKind op, Value a_val, Value b_val) const noexcept {
        U a = 0, b = 0;
        std::memcpy(&a, a_val.ptr, sizeof(U));
        std::memcpy(&b, b_val.ptr, sizeof(U));
        using K = IntBinKind;
        switch (op) {
            case K::SDiv:
            case K::SRem:
                if (!scalar_div_nonzero(b) || !scalar_sdiv_no_overflow(a, b)) {
                    return Diagnostic::Kind::DivByZero;
                }
                break;
            case K::UDiv:
            case K::URem:
                if (!scalar_div_nonzero(b)) {
                    return Diagnostic::Kind::DivByZero;
                }
                break;
            case K::Shl:
            case K::AShr:
            case K::LShr:
                if (!scalar_shift_ok(b)) {
                    return Diagnostic::Kind::ShiftOutOfRange;
                }
                break;
            default:
                break;
        }
        return std::nullopt;
    }

    std::optional<Diagnostic::Kind> check_int_bin_ub(const IntBinOp& op, Value a, Value b) const noexcept {
        switch (op.width) {
            case 1: return check_int_bin_ub_typed<uint8_t>(op.op, a, b);
            case 2: return check_int_bin_ub_typed<uint16_t>(op.op, a, b);
            case 4: return check_int_bin_ub_typed<uint32_t>(op.op, a, b);
            case 8: return check_int_bin_ub_typed<uint64_t>(op.op, a, b);
            default: return std::nullopt;
        }
    }

    EvalRes eval_intrinsic_abstract(const Ast::Expr* site, const IntrinsicSpec& spec,
                                    FrameStack& fs, size_t branch_depth) {
        const auto& cur = fs.current();
        auto reqs = intrinsic_slot_reqs(spec);

        std::vector<std::pair<SymbolId, Value>> const_seeds;
        const_seeds.reserve(reqs.size());
        bool all_const = true;

        for (const auto& req : reqs) {
            auto fit = cur.field_map.find(req.sym);
            if (fit == cur.field_map.end()) {
                if (cur.mode == FrameEnv::Mode::Static) {
                    emit_trap(site, Diagnostic::Kind::InvalidBuiltinArgShape,
                              "intrinsic: missing required input slot", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                all_const = false;
                continue;
            }
            auto sit = cur.slots.find(fit->second);
            if (sit == cur.slots.end() || !sit->second.is_live) {
                if (cur.mode == FrameEnv::Mode::Static) {
                    emit_trap(site, Diagnostic::Kind::DerefUninitOrDropped,
                              "intrinsic: input slot is not live", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                all_const = false;
                continue;
            }
            const ShapeLayout* sl = sit->second.value.shape_layout(rt.shapes);
            if (sl) {
                if (req.expected_shape != 0 && shape_addr_of(sl) != req.expected_shape) {
                    emit_trap(site, Diagnostic::Kind::InvalidBuiltinArgShape,
                              "intrinsic: input slot shape mismatch", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
                if (req.expected_width != 0 && sl->size != req.expected_width) {
                    emit_trap(site, Diagnostic::Kind::InvalidBuiltinArgShape,
                              "intrinsic: input slot width mismatch", fs, branch_depth);
                    return {AbstractValue::bottom(), false};
                }
            }
            if (const auto* cv = std::get_if<Value>(&sit->second.value.data)) {
                const_seeds.emplace_back(req.sym, *cv);
            } else {
                all_const = false;
            }
        }

        if (!all_const) {
            return {fallback_intrinsic_result(spec), false};
        }

        if (const auto* ib = std::get_if<IntBinOp>(&spec)) {
            if (auto ub = check_int_bin_ub(*ib, const_seeds[0].second, const_seeds[1].second)) {
                emit_trap(site, *ub,
                          *ub == Diagnostic::Kind::DivByZero
                              ? "intrinsic: integer division by zero or signed overflow"
                              : "intrinsic: shift amount out of range",
                          fs, branch_depth);
                return {AbstractValue::bottom(), false};
            }
        }

        try {
            BlockScope scope(rt);
            for (const auto& [sym, val] : const_seeds) {
                scope.bind_seed(sym, val, /*is_mut=*/false);
            }
            Value out = eval_intrinsic(rt, spec);
            ++stats.intrinsic_evals;
            AbstractValue persisted = persist_value(rt, pool, out);
            return {std::move(persisted), true};
        } catch (const std::runtime_error& ex) {
            auto kind = Diagnostic::Kind::InvalidBuiltinArgShape;
            if (const auto* ro = std::get_if<RuntimeOp>(&spec)) {
                using K = RuntimeIntrinsicKind;
                if (ro->op == K::FieldMapAt || ro->op == K::SymbolByteAt ||
                    ro->op == K::BytesAt || ro->op == K::BytesSlice) {
                    kind = Diagnostic::Kind::IndexOutOfBounds;
                }
            }
            emit_trap(site, kind, ex.what(), fs, branch_depth);
            return {AbstractValue::bottom(), false};
        }
    }
};

// ============================================================================
// 3. Phase 2 Single-Pass Immutable CoW Rewriter
// ============================================================================

class Rewriter {
public:
    const RuntimeContext& rt;
    const std::unordered_map<const Ast::Expr*, ExprRecord>& records;
    ConstPropStats& stats;
    bool changed = false;

    std::unordered_map<const Ast::Expr*, Ast::ExprPtr> memo;
    std::unordered_set<const Ast::Expr*> ancestor_protos;

    Rewriter(const RuntimeContext& r,
             const std::unordered_map<const Ast::Expr*, ExprRecord>& recs,
             ConstPropStats& st)
        : rt(r), records(recs), stats(st) {}

    const ExprRecord* find_rec(const Ast::Expr* e) const noexcept {
        auto it = records.find(e);
        return (it != records.end() && it->second.visited) ? &it->second : nullptr;
    }

    bool is_pure(const Ast::Expr* e) const noexcept {
        const auto* r = find_rec(e);
        return r && r->pure;
    }

    std::optional<Ast::AstValue> try_reify(const Value& v) const {
        try {
            return reify_ast_value(rt, v);
        } catch (const std::runtime_error&) {
            return std::nullopt;
        }
    }

    Ast::ExprPtr as_const_ast_proto_body(const Ast::Expr* e) const {
        const auto* r = find_rec(e);
        if (!r || !r->summary.is_const()) return nullptr;
        const auto& cv = std::get<Value>(r->summary.data);
        if (cv.shape_addr != rt.shapes.prototype_shape || !cv.ptr) return nullptr;
        uint64_t pid = 0;
        std::memcpy(&pid, cv.ptr, sizeof(uint64_t));
        const PrototypeObject* obj = rt.prototypes.get(pid);
        if (!obj) return nullptr;
        if (const auto* ap = std::get_if<AstProto>(&obj->payload)) {
            return ap->ast;
        }
        return nullptr;
    }

    Ast::AstValue rewrite_ast_value(const Ast::AstValue& av, bool& val_changed) {
        if (const auto* ap = std::get_if<Ast::AstProtoVal>(&av.data)) {
            if (ap->ast && !ancestor_protos.contains(ap->ast.get())) {
                ancestor_protos.insert(ap->ast.get());
                Ast::ExprPtr nb = rewrite(ap->ast);
                ancestor_protos.erase(ap->ast.get());
                if (nb.get() != ap->ast.get()) {
                    val_changed = true;
                    return Ast::AstValue(Ast::AstProtoVal{std::move(nb)});
                }
            }
            return av;
        }
        if (const auto* sv = std::get_if<Ast::StructVal>(&av.data)) {
            bool any = false;
            Ast::StructVal out = *sv;
            for (auto& f : out.fields) {
                bool fc = false;
                Ast::AstValue nv = rewrite_ast_value(f.value, fc);
                if (fc) {
                    f.value = std::move(nv);
                    any = true;
                }
            }
            if (any) {
                val_changed = true;
                return Ast::AstValue(std::move(out));
            }
        }
        return av;
    }

    Ast::ExprPtr rewrite(const Ast::ExprPtr& expr) {
        if (!expr) return expr;
        if (auto it = memo.find(expr.get()); it != memo.end()) {
            return it->second;
        }

        const ExprRecord* rec = find_rec(expr.get());

        // Rule 2: Pure constant folding (non-ValueExpr with is_const() && is_pure).
        if (rec && !std::holds_alternative<Ast::ValueExpr>(expr->node) &&
            rec->pure && rec->summary.is_const()) {
            if (auto av = try_reify(std::get<Value>(rec->summary.data))) {
                bool vc = false;
                Ast::AstValue final_av = rewrite_ast_value(*av, vc);
                Ast::ExprPtr folded = Ast::make_expr<Ast::ValueExpr>(std::move(final_av));
                changed = true;
                ++stats.folded_constants;
                memo.emplace(expr.get(), folded);
                return folded;
            }
        }

        Ast::ExprPtr result = expr;

        if (const auto* ve = std::get_if<Ast::ValueExpr>(&expr->node)) {
            bool vc = false;
            Ast::AstValue nv = rewrite_ast_value(ve->value, vc);
            if (vc) {
                changed = true;
                result = Ast::make_expr<Ast::ValueExpr>(std::move(nv));
            }
        } else if (const auto* seq = std::get_if<Ast::SequenceExpr>(&expr->node)) {
            bool any = false;
            std::vector<Ast::ExprPtr> items;
            items.reserve(seq->items.size());
            for (const auto& item : seq->items) {
                Ast::ExprPtr ni = rewrite(item);
                if (ni.get() != item.get()) any = true;
                items.push_back(std::move(ni));
            }
            if (any) {
                changed = true;
                result = Ast::make_expr<Ast::SequenceExpr>(std::move(items));
            }
        } else if (const auto* b = std::get_if<Ast::BuiltinExpr>(&expr->node)) {
            result = rewrite_builtin(expr, *b, rec);
        }

        memo.emplace(expr.get(), result);
        return result;
    }

    Ast::ExprPtr rewrite_builtin(const Ast::ExprPtr& orig, const Ast::BuiltinExpr& b,
                                 const ExprRecord* rec) {
        // Rule 1: Constant #branch dead-branch pruning (separation of evaluation & validation).
        if (b.kind == Ast::BuiltinKind::Branch && b.args.size() == 3 && rec &&
            (rec->branch_dec == BranchDecision::FoldToThen ||
             rec->branch_dec == BranchDecision::FoldToElse) &&
            rec->branch_cond_is_raw1) {
            const bool take_then = (rec->branch_dec == BranchDecision::FoldToThen);
            const bool dead_arm_validated = take_then ? rec->branch_else_is_proto
                                                      : rec->branch_then_is_proto;
            if (dead_arm_validated) {
                const Ast::ExprPtr& cond_e = b.args[0];
                const Ast::ExprPtr& live_e = take_then ? b.args[1] : b.args[2];
                const Ast::ExprPtr& dead_e = take_then ? b.args[2] : b.args[1];
                const bool cond_pure = is_pure(cond_e.get());
                const bool live_pure = is_pure(live_e.get());
                const bool dead_pure = is_pure(dead_e.get());

                if (live_pure || dead_pure) {
                    Ast::ExprPtr rw_live = rewrite_proto_target(live_e);
                    Ast::ExprPtr eval_node = Ast::make_expr<Ast::BuiltinExpr>(
                        Ast::BuiltinKind::Evaluate, std::vector<Ast::ExprPtr>{std::move(rw_live)});
                    changed = true;
                    ++stats.folded_branches;
                    if (cond_pure && dead_pure) {
                        return eval_node;
                    }
                    std::vector<Ast::ExprPtr> seq_items;
                    if (!cond_pure) seq_items.push_back(rewrite(cond_e));
                    if (!dead_pure) seq_items.push_back(rewrite(dead_e));
                    seq_items.push_back(std::move(eval_node));
                    return Ast::make_expr<Ast::SequenceExpr>(std::move(seq_items));
                }
            }
        }

        bool any = false;
        std::vector<Ast::ExprPtr> new_args;
        new_args.reserve(b.args.size());
        for (size_t i = 0; i < b.args.size(); ++i) {
            Ast::ExprPtr na = (i == 0 && (b.kind == Ast::BuiltinKind::Evaluate ||
                                          b.kind == Ast::BuiltinKind::Block))
                                  ? rewrite_proto_target(b.args[i])
                                  : rewrite(b.args[i]);
            if (na.get() != b.args[i].get()) any = true;
            new_args.push_back(std::move(na));
        }
        if (any) {
            changed = true;
            return Ast::make_expr<Ast::BuiltinExpr>(b.kind, std::move(new_args));
        }
        return orig;
    }

    // Rule 3: Constantize pure #evaluate / #block target to ValueExpr(AstProtoVal{body}) with cycle guard.
    Ast::ExprPtr rewrite_proto_target(const Ast::ExprPtr& target) {
        if (!target) return target;
        if (!std::holds_alternative<Ast::ValueExpr>(target->node) && is_pure(target.get())) {
            if (auto body = as_const_ast_proto_body(target.get())) {
                if (body && !ancestor_protos.contains(body.get())) {
                    ancestor_protos.insert(body.get());
                    Ast::ExprPtr rw_body = rewrite(body);
                    ancestor_protos.erase(body.get());
                    changed = true;
                    ++stats.folded_proto_targets;
                    return Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{std::move(rw_body)}));
                }
            }
        }
        return rewrite(target);
    }
};

} // namespace

// ============================================================================
// Public Entry Point
// ============================================================================

ConstPropResult const_propagation(const Ast::ExprPtr& root, const ConstPropOptions& opts) {
    ConstPropResult result;
    result.root = root;
    if (!opts.enabled || !root) {
        return result;
    }

    constexpr size_t kMiniStackBytes = 1024ULL * 1024ULL;
    result.rt = std::make_shared<RuntimeContext>(kMiniStackBytes, kMiniStackBytes);
    result.const_pool = std::make_shared<Utility::VirtualStack>(opts.const_pool_reserve_bytes);

    Analyzer analyzer(*result.rt, *result.const_pool, opts, result.stats, result.diagnostics);
    analyzer.run(root);

    if (opts.analyze_only) {
        result.expr_summaries.reserve(analyzer.records.size());
        for (auto& [expr_ptr, rec] : analyzer.records) {
            if (rec.visited) {
                result.expr_summaries.emplace(expr_ptr, std::move(rec.summary));
            }
        }
        return result;
    }

    Rewriter rewriter(*result.rt, analyzer.records, result.stats);
    result.root = rewriter.rewrite(root);
    result.changed = rewriter.changed;

    result.expr_summaries.reserve(rewriter.memo.size());
    for (const auto& [old_ptr, new_expr] : rewriter.memo) {
        auto it = analyzer.records.find(old_ptr);
        if (it != analyzer.records.end() && it->second.visited && new_expr) {
            auto sit = result.expr_summaries.find(new_expr.get());
            if (sit == result.expr_summaries.end()) {
                result.expr_summaries.emplace(new_expr.get(), it->second.summary);
            } else {
                sit->second = join_values(result.rt->shapes, opts, sit->second, it->second.summary);
            }
        }
    }

    return result;
}

} // namespace reverSilly::Lang::Opt
