#include "Evaluator.h"
#include "../runtime/PureOps.h"
#include "../runtime/Profiler.h"

#include <cstring>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <variant>
#include <vector>

namespace reverSilly::Lang::Eval {

namespace {

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

uint64_t raw_shape_for_width(const Runtime::ShapeArena& shapes, uint8_t width) {
    switch (width) {
        case 1: return shapes.raw1_shape;
        case 2: return shapes.raw2_shape;
        case 4: return shapes.raw4_shape;
        case 8: return shapes.raw8_shape;
        default:
            throw std::runtime_error("intrinsic: unsupported byte width " + std::to_string(width));
    }
}

Runtime::Value read_slot_bytes(Runtime::RuntimeContext& rt, Runtime::SymbolId sym, uint8_t expected_width) {
    Runtime::ConstructingFrame* f = rt.current_frame();
    if (!f) throw std::runtime_error("intrinsic: no active frame");
    Runtime::PointerLayout p = f->field(sym);
    if (p.is_null()) {
        throw std::runtime_error("intrinsic: missing slot '" + std::string(rt.symbols.name(sym)) + "' in #this");
    }
    Runtime::Value v = rt.deref(p);
    const auto sz = rt.bytes(v).size();
    if (sz != expected_width) {
        throw std::runtime_error(
            "intrinsic: slot '" + std::string(rt.symbols.name(sym)) + "' byte width mismatch (got " +
            std::to_string(sz) + ", expected " + std::to_string(expected_width) + ")");
    }
    return v;
}

Runtime::Value read_named_slot(Runtime::RuntimeContext& rt, std::string_view name) {
    Runtime::ConstructingFrame* f = rt.current_frame();
    if (!f) throw std::runtime_error("intrinsic: no active frame");
    Runtime::SymbolId sym = rt.symbols.intern(name);
    Runtime::PointerLayout p = f->field(sym);
    if (p.is_null()) {
        throw std::runtime_error("intrinsic: missing required field '" + std::string(name) + "' in #this");
    }
    return rt.deref(p);
}

Runtime::Value read_typed_slot(
    Runtime::RuntimeContext& rt, std::string_view name, uint64_t expected_shape, const char* type_label) {
    Runtime::Value v = read_named_slot(rt, name);
    if (v.shape_addr != expected_shape) {
        throw std::runtime_error(
            "intrinsic: field '" + std::string(name) + "' must be " + std::string(type_label) +
            " (got " + rt.describe_shape(v.shape_addr) + ")");
    }
    return v;
}

template <typename Fn>
decltype(auto) dispatch_sint(uint8_t width, Fn&& fn) {
    switch (width) {
        case 1: return fn.template operator()<int8_t>();
        case 2: return fn.template operator()<int16_t>();
        case 4: return fn.template operator()<int32_t>();
        case 8: return fn.template operator()<int64_t>();
    }
    throw std::runtime_error("intrinsic: unsupported signed integer width " + std::to_string(width));
}

template <typename Fn>
decltype(auto) dispatch_uint(uint8_t width, Fn&& fn) {
    switch (width) {
        case 1: return fn.template operator()<uint8_t>();
        case 2: return fn.template operator()<uint16_t>();
        case 4: return fn.template operator()<uint32_t>();
        case 8: return fn.template operator()<uint64_t>();
    }
    throw std::runtime_error("intrinsic: unsupported unsigned integer width " + std::to_string(width));
}

template <typename Fn>
decltype(auto) dispatch_float(uint8_t width, Fn&& fn) {
    switch (width) {
        case 4: return fn.template operator()<float>();
        case 8: return fn.template operator()<double>();
    }
    throw std::runtime_error("intrinsic: unsupported float width " + std::to_string(width));
}


Ast::AstShape reify_shape(const Runtime::RuntimeContext& rt, const Runtime::ShapeLayout* sl) {
    if (!sl) {
        throw std::runtime_error("reify_shape: null ShapeLayout");
    }
    Ast::AstShape out;
    out.size = sl->size;
    out.align = sl->align;
    if (!sl->is_leaf()) {
        const Runtime::FieldEntry* arr = sl->fields.entries_begin();
        out.fields.reserve(sl->fields.count);
        for (uint32_t i = 0; i < sl->fields.count; ++i) {
            const auto* sub = reinterpret_cast<const Runtime::ShapeLayout*>(arr[i].sub_shape_addr());
            out.fields.push_back(Ast::AstField{
                std::string(rt.symbols.name(arr[i].sym)),
                arr[i].offset(),
                reify_shape(rt, sub),
                arr[i].mutability(),
            });
        }
    }
    return out;
}

uint64_t intern_ast_shape(Runtime::RuntimeContext& rt, const Ast::AstShape& s) {
    if (s.fields.empty()) {
        return rt.shapes.intern_leaf(s.size, s.align);
    }
    std::vector<Runtime::FieldEntry> entries;
    entries.reserve(s.fields.size());
    for (const auto& f : s.fields) {
        Runtime::FieldEntry fe{};
        fe.sym = rt.symbols.intern(f.name);
        fe.state = static_cast<uint8_t>(Runtime::SlotState::Live);
        fe.rel_ptr = Runtime::PointerLayout{f.offset, intern_ast_shape(rt, f.shape), f.mutability};
        entries.push_back(fe);
    }
    return rt.shapes.intern_struct(entries, s.size, s.align);
}

Ast::AstIntrinsicSpec reify_intrinsic(
    const Runtime::RuntimeContext& rt, const Runtime::IntrinsicSpec& spec) {
    return std::visit(Overloaded{
        [&](const Runtime::IntBinOp& op) -> Ast::AstIntrinsicSpec {
            return Ast::AstIntBinOp{
                op.op, op.width, std::string(rt.symbols.name(op.lhs)), std::string(rt.symbols.name(op.rhs))};
        },
        [&](const Runtime::IntUnaryOp& op) -> Ast::AstIntrinsicSpec {
            return Ast::AstIntUnaryOp{op.op, op.width, std::string(rt.symbols.name(op.src))};
        },
        [&](const Runtime::FloatBinOp& op) -> Ast::AstIntrinsicSpec {
            return Ast::AstFloatBinOp{
                op.op, op.width, std::string(rt.symbols.name(op.lhs)), std::string(rt.symbols.name(op.rhs))};
        },
        [&](const Runtime::CastOp& op) -> Ast::AstIntrinsicSpec {
            return Ast::AstCastOp{op.op, op.from_width, op.to_width, std::string(rt.symbols.name(op.src))};
        },
        [&](const Runtime::CmpOp& op) -> Ast::AstIntrinsicSpec {
            return Ast::AstCmpOp{
                op.op, op.width, std::string(rt.symbols.name(op.lhs)), std::string(rt.symbols.name(op.rhs))};
        },
        [&](const Runtime::RuntimeOp& op) -> Ast::AstIntrinsicSpec {
            return Ast::AstRuntimeOp{op.op};
        },
    }, spec);
}

Runtime::IntrinsicSpec intern_intrinsic(
    Runtime::RuntimeContext& rt, const Ast::AstIntrinsicSpec& spec) {
    return std::visit(Overloaded{
        [&](const Ast::AstIntBinOp& op) -> Runtime::IntrinsicSpec {
            return Runtime::IntBinOp{op.op, op.width, rt.symbols.intern(op.lhs), rt.symbols.intern(op.rhs)};
        },
        [&](const Ast::AstIntUnaryOp& op) -> Runtime::IntrinsicSpec {
            return Runtime::IntUnaryOp{op.op, op.width, rt.symbols.intern(op.src)};
        },
        [&](const Ast::AstFloatBinOp& op) -> Runtime::IntrinsicSpec {
            return Runtime::FloatBinOp{op.op, op.width, rt.symbols.intern(op.lhs), rt.symbols.intern(op.rhs)};
        },
        [&](const Ast::AstCastOp& op) -> Runtime::IntrinsicSpec {
            return Runtime::CastOp{op.op, op.from_width, op.to_width, rt.symbols.intern(op.src)};
        },
        [&](const Ast::AstCmpOp& op) -> Runtime::IntrinsicSpec {
            return Runtime::CmpOp{op.op, op.width, rt.symbols.intern(op.lhs), rt.symbols.intern(op.rhs)};
        },
        [&](const Ast::AstRuntimeOp& op) -> Runtime::IntrinsicSpec {
            return Runtime::RuntimeOp{op.op};
        },
    }, spec);
}

} // namespace

Ast::AstValue reify_ast_value(const Runtime::RuntimeContext& rt, const Runtime::Value& val) {
    if (val.shape_addr == rt.shapes.symbol_shape) {
        auto id = rt.as<Runtime::SymbolId>(val);
        return Ast::AstValue{Ast::SymbolVal{std::string(rt.symbols.name(id))}};
    }
    if (val.shape_addr == rt.shapes.shape_meta) {
        throw std::runtime_error(
            "ast.value: dereferenced ShapeLayout cannot be embedded; pass Pointer(Shape) instead");
    }
    if (val.shape_addr == rt.shapes.pointer_shape) {
        auto p = rt.as<Runtime::PointerLayout>(val);
        if (p.shape_ptr == rt.shapes.shape_meta && p.mutability == 0 && p.addr != 0 && rt.shapes.owns(p.addr)) {
            const auto* sl = reinterpret_cast<const Runtime::ShapeLayout*>(p.addr);
            return Ast::AstValue{Ast::ShapeVal{reify_shape(rt, sl)}};
        }
        throw std::runtime_error(
            "ast.value: Pointer is runtime-bound and cannot be embedded in standalone Ast");
    }
    if (val.shape_addr == rt.shapes.handle_shape) {
        throw std::runtime_error(
            "ast.value: Handle is runtime-bound and cannot be embedded in standalone Ast");
    }
    if (val.shape_addr == rt.shapes.prototype_shape) {
        const Runtime::PrototypeObject* obj = rt.prototypes.get(rt.as<uint64_t>(val));
        return std::visit(Overloaded{
            [&](const Runtime::AstProto& p) -> Ast::AstValue {
                return Ast::AstValue{Ast::AstProtoVal{p.ast}};
            },
            [&](const Runtime::IntrinsicProto& p) -> Ast::AstValue {
                return Ast::AstValue{Ast::IntrinsicVal{reify_intrinsic(rt, p.spec)}};
            },
            [&](const Runtime::FfiProto& p) -> Ast::AstValue {
                const auto* args_s = reinterpret_cast<const Runtime::ShapeLayout*>(p.binding.args_shape_addr);
                const auto* ret_s = reinterpret_cast<const Runtime::ShapeLayout*>(p.binding.ret_shape_addr);
                return Ast::AstValue{Ast::FfiExternVal{
                    p.binding.lib_name,
                    p.binding.symbol_name,
                    reify_shape(rt, args_s),
                    reify_shape(rt, ret_s),
                    std::string(rt.symbols.name(p.binding.cc)),
                }};
            },
            [&](const Runtime::FfiBindPtrProto& p) -> Ast::AstValue {
                const auto* args_s = reinterpret_cast<const Runtime::ShapeLayout*>(p.spec.args_shape_addr);
                const auto* ret_s = reinterpret_cast<const Runtime::ShapeLayout*>(p.spec.ret_shape_addr);
                return Ast::AstValue{Ast::FfiBindPtrVal{
                    std::string(rt.symbols.name(p.spec.fn_slot)),
                    reify_shape(rt, args_s),
                    reify_shape(rt, ret_s),
                    std::string(rt.symbols.name(p.spec.cc)),
                }};
            },
            [&](const Runtime::NativeProto& p) -> Ast::AstValue {
                throw std::runtime_error(
                    "ast.value: NativeProto '" + p.extern_name +
                    "' is host-only and cannot be embedded in standalone Ast");
            },
            [&](const Runtime::BoundFfiProto&) -> Ast::AstValue {
                throw std::runtime_error(
                    "ast.value: BoundFfiProto holds a runtime function pointer and cannot be embedded in standalone Ast");
            },
        }, obj->payload);
    }

    const Runtime::ShapeLayout* sl = val.shape();
    if (!sl) {
        throw std::runtime_error("ast.value: value has null Shape");
    }
    if (sl->is_leaf()) {
        auto raw = rt.bytes(val);
        return Ast::AstValue{Ast::RawBytes{sl->align, std::vector<uint8_t>(raw.begin(), raw.end())}};
    }

    Ast::StructVal st;
    st.size = sl->size;
    st.align = sl->align;
    const Runtime::FieldEntry* arr = sl->fields.entries_begin();
    st.fields.reserve(sl->fields.count);
    for (uint32_t i = 0; i < sl->fields.count; ++i) {
        const auto* sub = reinterpret_cast<const Runtime::ShapeLayout*>(arr[i].sub_shape_addr());
        Runtime::Value fv{arr[i].sub_shape_addr(), (sub && sub->size > 0) ? (val.offset + arr[i].offset()) : 0};
        st.fields.push_back(Ast::AstStructField{
            std::string(rt.symbols.name(arr[i].sym)),
            arr[i].offset(),
            reify_ast_value(rt, fv),
            arr[i].mutability(),
        });
    }
    return Ast::AstValue{std::move(st)};
}

Runtime::Value intern_ast_value(Runtime::RuntimeContext& rt, const Ast::AstValue& av) {
    return std::visit(Overloaded{
        [&](const Ast::RawBytes& rb) -> Runtime::Value {
            uint64_t sh = rt.shapes.intern_leaf(rb.bytes.size(), rb.align);
            return rt.push(sh, rb.bytes);
        },
        [&](const Ast::SymbolVal& sv) -> Runtime::Value {
            return rt.make_symbol(rt.symbols.intern(sv.name));
        },
        [&](const Ast::ShapeVal& sv) -> Runtime::Value {
            uint64_t addr = intern_ast_shape(rt, sv.shape);
            return rt.make_pointer(Runtime::PointerLayout{addr, rt.shapes.shape_meta, 0});
        },
        [&](const Ast::AstProtoVal& pv) -> Runtime::Value {
            return rt.make_proto(rt.prototypes.create_ast(pv.ast));
        },
        [&](const Ast::IntrinsicVal& iv) -> Runtime::Value {
            return rt.make_proto(rt.prototypes.create_intrinsic(intern_intrinsic(rt, iv.spec)));
        },
        [&](const Ast::FfiExternVal& fv) -> Runtime::Value {
            Runtime::FfiBinding b{
                fv.lib_name,
                fv.symbol_name,
                intern_ast_shape(rt, fv.args),
                intern_ast_shape(rt, fv.ret),
                rt.symbols.intern(fv.cc),
            };
            return rt.make_proto(rt.prototypes.create_ffi_extern(std::move(b)));
        },
        [&](const Ast::FfiBindPtrVal& bv) -> Runtime::Value {
            Runtime::FfiBindPtrSpec spec{
                rt.symbols.intern(bv.fn_slot),
                intern_ast_shape(rt, bv.args),
                intern_ast_shape(rt, bv.ret),
                rt.symbols.intern(bv.cc),
            };
            return rt.make_proto(rt.prototypes.create_ffi_bind_ptr(spec));
        },
        [&](const Ast::StructVal& st) -> Runtime::Value {
            const uint64_t m = rt.mark();
            std::vector<uint8_t> buf(st.size, 0);
            std::vector<Runtime::FieldEntry> entries;
            entries.reserve(st.fields.size());
            for (const auto& f : st.fields) {
                Runtime::Value fv = intern_ast_value(rt, f.value);
                auto fb = rt.bytes(fv);
                if (!fb.empty()) {
                    std::memcpy(buf.data() + f.offset, fb.data(), fb.size());
                }
                Runtime::FieldEntry fe{};
                fe.sym = rt.symbols.intern(f.name);
                fe.state = static_cast<uint8_t>(Runtime::SlotState::Live);
                fe.rel_ptr = Runtime::PointerLayout{f.offset, fv.shape_addr, f.mutability};
                entries.push_back(fe);
                rt.reset(m);
            }
            uint64_t sh = rt.shapes.intern_struct(entries, st.size, st.align);
            return rt.push(sh, buf);
        },
    }, av.data);
}

Runtime::Value Evaluator::run(const Ast::ExprPtr& expr) {
    auto entry = run_main_entry(expr);
    rt.active_coro->resume_handle = entry.handle;
    entry.handle.resume();
    rt.flush_pending_reclaim();
    if (entry.handle.promise().exception) {
        std::rethrow_exception(entry.handle.promise().exception);
    }
    return std::move(entry.handle.promise().result);
}

Runtime::Value Evaluator::eval_proto_sync(uint64_t proto_addr, bool* out_is_break) {
    if (out_is_break) *out_is_break = false;
    auto entry = run_proto_entry(proto_addr, out_is_break);
    std::coroutine_handle<> prev_handle = rt.active_coro->resume_handle;
    rt.active_coro->resume_handle = entry.handle;
    entry.handle.resume();
    rt.active_coro->resume_handle = prev_handle;
    rt.flush_pending_reclaim();
    if (entry.handle.promise().exception) {
        std::rethrow_exception(entry.handle.promise().exception);
    }
    return std::move(entry.handle.promise().result);
}

Runtime::Value Evaluator::eval_block_sync(
    uint64_t proto_addr, bool is_mut, std::span<const BlockSeed> seeds) {
    auto entry = run_block_entry(proto_addr, is_mut, seeds);
    std::coroutine_handle<> prev_handle = rt.active_coro->resume_handle;
    rt.active_coro->resume_handle = entry.handle;
    entry.handle.resume();
    rt.active_coro->resume_handle = prev_handle;
    rt.flush_pending_reclaim();
    if (entry.handle.promise().exception) {
        std::rethrow_exception(entry.handle.promise().exception);
    }
    return std::move(entry.handle.promise().result);
}

CoroEntry Evaluator::run_main_entry(Ast::ExprPtr expr) {
    EvalOutcome out = co_await eval_expr(expr);
    co_return std::move(out.value);
}

CoroEntry Evaluator::run_proto_entry(uint64_t proto_addr, bool* out_is_break) {
    EvalOutcome out = co_await eval_proto(proto_addr);
    if (out_is_break) *out_is_break = out.is_break;
    co_return std::move(out.value);
}

CoroEntry Evaluator::run_block_entry(
    uint64_t proto_addr, bool is_mut, std::span<const BlockSeed> seeds) {
    const uint64_t m = rt.mark();
    Runtime::ConstructingFrame* parent_frame = rt.current_frame();
    Runtime::ConstructingFrame* child_frame = rt.active_coro->push_frame();
    Runtime::FrameSlot* slot = nullptr;
    try {
        for (const auto& seed : seeds) {
            Runtime::FrameSlot* s = child_frame->allocate_val(seed.val.shape_addr, rt.bytes(seed.val), seed.is_mut);
            if (!child_frame->bind(seed.sym, s->pointer())) {
                throw std::runtime_error("#block: duplicate seed symbol");
            }
        }
        EvalOutcome out = co_await eval_proto(proto_addr);
        if (out.is_break) {
            rt.active_coro->pop_frame();
            slot = rt.allocate_val(out.value, is_mut);
        } else {
            slot = child_frame->close_into(*parent_frame, rt.shapes, is_mut);
            rt.active_coro->pop_frame();
        }
    } catch (...) {
        rt.active_coro->pop_frame();
        rt.reset(m);
        throw;
    }
    rt.reset(m);
    co_return rt.make_pointer(slot->pointer());
}

CoroEntry Evaluator::run_child_coro(Runtime::Coroutine* self, uint64_t proto_addr) {
    struct SetNextAwaiter {
        std::coroutine_handle<> target;
        bool await_ready() noexcept { return false; }
        bool await_suspend(std::coroutine_handle<CoroEntry::promise_type> h) noexcept {
            h.promise().next_on_finish = target;
            return false;
        }
        void await_resume() noexcept {}
    };

    Runtime::Value final_val = rt.make_unit();
    std::exception_ptr uncaught = nullptr;
    try {
        EvalOutcome out = co_await eval_proto(proto_addr);
        final_val = std::move(out.value);
    } catch (...) {
        uncaught = std::current_exception();
    }

    self->pop_frame();
    self->state = Runtime::CoroutineState::Dead;

    Runtime::Coroutine* caller = rt.coroutines.resolve(self->caller_handle);
    rt.pending_reclaim_coro = self->self_handle;
    if (!caller) {
        if (uncaught) std::rethrow_exception(uncaught);
        co_return std::move(final_val);
    }
    if (uncaught) {
        child_exception_ = uncaught;
    } else {
        caller->set_in_value(final_val.shape_addr, rt.bytes(final_val));
    }
    caller->state = Runtime::CoroutineState::Running;
    rt.active_coro = caller;

    co_await SetNextAwaiter{caller->resume_handle};
    co_return std::move(final_val);
}

std::coroutine_handle<> Evaluator::ResumeAwaiter::await_suspend(std::coroutine_handle<> current_h) {
    if (!target) {
        throw std::runtime_error("#resume: invalid or dead coroutine handle");
    }
    if (target->state != Runtime::CoroutineState::Suspended) {
        throw std::runtime_error("#resume: target coroutine is not Suspended");
    }
    Runtime::Coroutine* current = ev.rt.active_coro;
    current->resume_handle = current_h;
    current->state = Runtime::CoroutineState::Suspended;

    target->set_in_value(payload->shape_addr, ev.rt.bytes(*payload));
    target->caller_handle = current->self_handle;
    target->state = Runtime::CoroutineState::Running;
    ev.rt.active_coro = target;
    return target->resume_handle;
}

Runtime::Value Evaluator::ResumeAwaiter::await_resume() {
    ev.rt.flush_pending_reclaim();
    if (ev.child_exception_) {
        std::exception_ptr ex = std::exchange(ev.child_exception_, nullptr);
        std::rethrow_exception(ex);
    }
    return ev.rt.make_unit();
}

Runtime::Value Evaluator::eval_intrinsic(const Runtime::IntrinsicSpec& spec) {
    auto raw_out = [&](uint8_t w, const auto& val) {
        return rt.push(raw_shape_for_width(rt.shapes, w), val);
    };
    auto flag_out = [&](bool b) {
        return rt.push<uint8_t>(rt.shapes.raw1_shape, b ? 1 : 0);
    };

    return std::visit(Overloaded{
        [&](const Runtime::IntBinOp& op) -> Runtime::Value {
            using K = Runtime::IntBinKind;
            auto a_val = read_slot_bytes(rt, op.lhs, op.width);
            auto b_val = read_slot_bytes(rt, op.rhs, op.width);
            switch (op.op) {
                case K::Add:
                    return dispatch_uint(op.width, [&]<typename U>() {
                        return raw_out(op.width, static_cast<U>(rt.as<U>(a_val) + rt.as<U>(b_val)));
                    });
                case K::Sub:
                    return dispatch_uint(op.width, [&]<typename U>() {
                        return raw_out(op.width, static_cast<U>(rt.as<U>(a_val) - rt.as<U>(b_val)));
                    });
                case K::Mul:
                    return dispatch_uint(op.width, [&]<typename U>() {
                        return raw_out(op.width, static_cast<U>(rt.as<U>(a_val) * rt.as<U>(b_val)));
                    });
                case K::SDiv:
                    return dispatch_sint(op.width, [&]<typename S>() {
                        S a = rt.as<S>(a_val), b = rt.as<S>(b_val);
                        if (b == 0) throw std::runtime_error("intrinsic sdiv: division by zero");
                        if (a == std::numeric_limits<S>::min() && b == static_cast<S>(-1)) {
                            throw std::runtime_error("intrinsic sdiv: signed overflow");
                        }
                        return raw_out(op.width, static_cast<S>(a / b));
                    });
                case K::UDiv:
                    return dispatch_uint(op.width, [&]<typename U>() {
                        U a = rt.as<U>(a_val), b = rt.as<U>(b_val);
                        if (b == 0) throw std::runtime_error("intrinsic udiv: division by zero");
                        return raw_out(op.width, static_cast<U>(a / b));
                    });
                case K::SRem:
                    return dispatch_sint(op.width, [&]<typename S>() {
                        S a = rt.as<S>(a_val), b = rt.as<S>(b_val);
                        if (b == 0) throw std::runtime_error("intrinsic srem: division by zero");
                        if (a == std::numeric_limits<S>::min() && b == static_cast<S>(-1)) {
                            return raw_out(op.width, static_cast<S>(0));
                        }
                        return raw_out(op.width, static_cast<S>(a % b));
                    });
                case K::URem:
                    return dispatch_uint(op.width, [&]<typename U>() {
                        U a = rt.as<U>(a_val), b = rt.as<U>(b_val);
                        if (b == 0) throw std::runtime_error("intrinsic urem: division by zero");
                        return raw_out(op.width, static_cast<U>(a % b));
                    });
                case K::BitAnd:
                    return dispatch_uint(op.width, [&]<typename U>() {
                        return raw_out(op.width, static_cast<U>(rt.as<U>(a_val) & rt.as<U>(b_val)));
                    });
                case K::BitOr:
                    return dispatch_uint(op.width, [&]<typename U>() {
                        return raw_out(op.width, static_cast<U>(rt.as<U>(a_val) | rt.as<U>(b_val)));
                    });
                case K::BitXor:
                    return dispatch_uint(op.width, [&]<typename U>() {
                        return raw_out(op.width, static_cast<U>(rt.as<U>(a_val) ^ rt.as<U>(b_val)));
                    });
                case K::Shl:
                    return dispatch_uint(op.width, [&]<typename U>() {
                        U a = rt.as<U>(a_val), b = rt.as<U>(b_val);
                        if (b >= sizeof(U) * 8) throw std::runtime_error("intrinsic shl: shift amount out of range");
                        return raw_out(op.width, static_cast<U>(a << b));
                    });
                case K::AShr:
                    return dispatch_sint(op.width, [&]<typename S>() {
                        using U = std::make_unsigned_t<S>;
                        S a = rt.as<S>(a_val);
                        U b = rt.as<U>(b_val);
                        if (b >= sizeof(S) * 8) throw std::runtime_error("intrinsic ashr: shift amount out of range");
                        return raw_out(op.width, static_cast<S>(a >> b));
                    });
                case K::LShr:
                    return dispatch_uint(op.width, [&]<typename U>() {
                        U a = rt.as<U>(a_val), b = rt.as<U>(b_val);
                        if (b >= sizeof(U) * 8) throw std::runtime_error("intrinsic lshr: shift amount out of range");
                        return raw_out(op.width, static_cast<U>(a >> b));
                    });
            }
            throw std::runtime_error("Evaluator::eval_intrinsic: unknown IntBinKind");
        },

        [&](const Runtime::IntUnaryOp& op) -> Runtime::Value {
            auto src_val = read_slot_bytes(rt, op.src, op.width);
            switch (op.op) {
                case Runtime::IntUnaryKind::BitNot:
                    return dispatch_uint(op.width, [&]<typename U>() {
                        return raw_out(op.width, static_cast<U>(~rt.as<U>(src_val)));
                    });
            }
            throw std::runtime_error("Evaluator::eval_intrinsic: unknown IntUnaryKind");
        },

        [&](const Runtime::FloatBinOp& op) -> Runtime::Value {
            using K = Runtime::FloatBinKind;
            auto a_val = read_slot_bytes(rt, op.lhs, op.width);
            auto b_val = read_slot_bytes(rt, op.rhs, op.width);
            return dispatch_float(op.width, [&]<typename F>() {
                F a = rt.as<F>(a_val), b = rt.as<F>(b_val);
                switch (op.op) {
                    case K::Add: return raw_out(op.width, a + b);
                    case K::Sub: return raw_out(op.width, a - b);
                    case K::Mul: return raw_out(op.width, a * b);
                    case K::Div: return raw_out(op.width, a / b);
                }
                throw std::runtime_error("Evaluator::eval_intrinsic: unknown FloatBinKind");
            });
        },

        [&](const Runtime::CastOp& op) -> Runtime::Value {
            using K = Runtime::CastKind;
            auto src_val = read_slot_bytes(rt, op.src, op.from_width);
            switch (op.op) {
                case K::SExt:
                    return dispatch_sint(op.from_width, [&]<typename Src>() {
                        Src v = rt.as<Src>(src_val);
                        return dispatch_sint(op.to_width, [&]<typename Dst>() {
                            return raw_out(op.to_width, static_cast<Dst>(v));
                        });
                    });
                case K::ZExt:
                    return dispatch_uint(op.from_width, [&]<typename Src>() {
                        Src v = rt.as<Src>(src_val);
                        return dispatch_uint(op.to_width, [&]<typename Dst>() {
                            return raw_out(op.to_width, static_cast<Dst>(v));
                        });
                    });
                case K::Trunc:
                    return dispatch_uint(op.from_width, [&]<typename Src>() {
                        Src v = rt.as<Src>(src_val);
                        return dispatch_uint(op.to_width, [&]<typename Dst>() {
                            return raw_out(op.to_width, static_cast<Dst>(v));
                        });
                    });
                case K::FPExt:
                    return raw_out(8, static_cast<double>(rt.as<float>(src_val)));
                case K::FPTrunc:
                    return raw_out(4, static_cast<float>(rt.as<double>(src_val)));
                case K::SIToFP:
                    return dispatch_sint(op.from_width, [&]<typename I>() {
                        I v = rt.as<I>(src_val);
                        return dispatch_float(op.to_width, [&]<typename F>() {
                            return raw_out(op.to_width, static_cast<F>(v));
                        });
                    });
                case K::UIToFP:
                    return dispatch_uint(op.from_width, [&]<typename I>() {
                        I v = rt.as<I>(src_val);
                        return dispatch_float(op.to_width, [&]<typename F>() {
                            return raw_out(op.to_width, static_cast<F>(v));
                        });
                    });
                case K::FPToSI:
                    return dispatch_float(op.from_width, [&]<typename F>() {
                        F v = rt.as<F>(src_val);
                        return dispatch_sint(op.to_width, [&]<typename I>() {
                            return raw_out(op.to_width, static_cast<I>(v));
                        });
                    });
                case K::FPToUI:
                    return dispatch_float(op.from_width, [&]<typename F>() {
                        F v = rt.as<F>(src_val);
                        return dispatch_uint(op.to_width, [&]<typename I>() {
                            return raw_out(op.to_width, static_cast<I>(v));
                        });
                    });
            }
            throw std::runtime_error("Evaluator::eval_intrinsic: unknown CastKind");
        },

        [&](const Runtime::CmpOp& op) -> Runtime::Value {
            using K = Runtime::CmpKind;
            auto a_val = read_slot_bytes(rt, op.lhs, op.width);
            auto b_val = read_slot_bytes(rt, op.rhs, op.width);
            switch (op.op) {
                case K::EqBytes:
                    return flag_out(lang_bc_eq_bytes(rt.bytes(a_val).data(), rt.bytes(b_val).data(), op.width) != 0);
                case K::SLt:
                    return dispatch_sint(op.width, [&]<typename S>() {
                        return flag_out(rt.as<S>(a_val) < rt.as<S>(b_val));
                    });
                case K::ULt:
                    return dispatch_uint(op.width, [&]<typename U>() {
                        return flag_out(rt.as<U>(a_val) < rt.as<U>(b_val));
                    });
                case K::SLe:
                    return dispatch_sint(op.width, [&]<typename S>() {
                        return flag_out(rt.as<S>(a_val) <= rt.as<S>(b_val));
                    });
                case K::ULe:
                    return dispatch_uint(op.width, [&]<typename U>() {
                        return flag_out(rt.as<U>(a_val) <= rt.as<U>(b_val));
                    });
                case K::FEq:
                    return dispatch_float(op.width, [&]<typename F>() {
                        return flag_out(rt.as<F>(a_val) == rt.as<F>(b_val));
                    });
                case K::FLt:
                    return dispatch_float(op.width, [&]<typename F>() {
                        return flag_out(rt.as<F>(a_val) < rt.as<F>(b_val));
                    });
                case K::FLe:
                    return dispatch_float(op.width, [&]<typename F>() {
                        return flag_out(rt.as<F>(a_val) <= rt.as<F>(b_val));
                    });
            }
            throw std::runtime_error("Evaluator::eval_intrinsic: unknown CmpKind");
        },

        [&](const Runtime::RuntimeOp& op) -> Runtime::Value {
            Runtime::Profiler::record_intrinsic(op.op);
            using K = Runtime::RuntimeIntrinsicKind;
            switch (op.op) {
                case K::FieldMapEmpty: {
                    Runtime::FieldMapInline fm{};
                    lang_bc_field_map_empty(&fm);
                    return rt.push(rt.shapes.field_map_shape, fm);
                }
                case K::FieldMapIsEmpty: {
                    auto fm = rt.as<Runtime::FieldMapInline>(read_typed_slot(rt, "map", rt.shapes.field_map_shape, "FieldMap"));
                    return flag_out(lang_bc_field_map_is_empty(&fm) != 0);
                }
                case K::FieldMapCount: {
                    auto fm = rt.as<Runtime::FieldMapInline>(read_typed_slot(rt, "map", rt.shapes.field_map_shape, "FieldMap"));
                    return rt.push<uint64_t>(rt.shapes.raw8_shape, lang_bc_field_map_count(&fm));
                }
                case K::FieldMapGet: {
                    auto fm = rt.as<Runtime::FieldMapInline>(read_typed_slot(rt, "map", rt.shapes.field_map_shape, "FieldMap"));
                    auto sym = rt.as<Runtime::SymbolId>(read_typed_slot(rt, "sym", rt.shapes.symbol_shape, "Symbol"));
                    Runtime::PointerLayout out{};
                    lang_bc_field_map_get(&fm, sym, &out);
                    return rt.make_pointer(out);
                }
                case K::FieldMapAt: {
                    auto fm = rt.as<Runtime::FieldMapInline>(read_typed_slot(rt, "map", rt.shapes.field_map_shape, "FieldMap"));
                    auto idx = rt.as<uint64_t>(read_typed_slot(rt, "index", rt.shapes.raw8_shape, "raw8"));
                    Runtime::FieldEntry out{};
                    lang_bc_field_map_at(&fm, idx, &out);
                    return rt.push(rt.shapes.field_entry_shape, out);
                }
                case K::FieldMapInsert: {
                    auto fm = rt.as<Runtime::FieldMapInline>(read_typed_slot(rt, "map", rt.shapes.field_map_shape, "FieldMap"));
                    auto sym = rt.as<Runtime::SymbolId>(read_typed_slot(rt, "sym", rt.shapes.symbol_shape, "Symbol"));
                    auto ptr = rt.as<Runtime::PointerLayout>(read_typed_slot(rt, "ptr", rt.shapes.pointer_shape, "Pointer"));
                    auto next = rt.shapes.field_maps.insert(fm, sym, ptr);
                    return rt.push(rt.shapes.field_map_shape, next);
                }
                case K::FieldMapPtrShape: {
                    auto p = rt.as<Runtime::PointerLayout>(read_typed_slot(rt, "ptr", rt.shapes.pointer_shape, "Pointer"));
                    Runtime::PointerLayout out{};
                    lang_bc_field_map_ptr_shape(&p, rt.shapes.shape_meta, &out);
                    return rt.make_pointer(out);
                }
                case K::InternShape: {
                    auto sl = rt.as<Runtime::ShapeLayout>(read_typed_slot(rt, "shape", rt.shapes.shape_meta, "Shape"));
                    if (sl.align == 0 || (sl.align & (sl.align - 1)) != 0) {
                        throw std::runtime_error(
                            "shapes.intern_shape: align must be a positive power of two");
                    }
                    if (sl.fields.count == 0) {
                        uint64_t addr = rt.shapes.intern_leaf(sl.size, sl.align);
                        return rt.make_pointer(Runtime::PointerLayout{addr, rt.shapes.shape_meta, 0});
                    }
                    if (sl.fields.entries_ptr == 0) {
                        throw std::runtime_error("shapes.intern_shape: null entries_ptr for non-empty FieldMap");
                    }
                    const Runtime::FieldEntry* arr = sl.fields.entries_begin();
                    std::vector<Runtime::FieldEntry> entries;
                    entries.reserve(sl.fields.count);
                    for (uint32_t i = 0; i < sl.fields.count; ++i) {
                        const Runtime::FieldEntry& fe = arr[i];
                        if (fe.sym == 0) {
                            throw std::runtime_error("shapes.intern_shape: field entry must have non-null symbol");
                        }
                        if (fe.slot_state() != Runtime::SlotState::Live) {
                            throw std::runtime_error("shapes.intern_shape: field entry must be Live");
                        }
                        uint64_t sub_addr = fe.sub_shape_addr();
                        if (sub_addr == 0 || !rt.shapes.owns(sub_addr)) {
                            throw std::runtime_error("shapes.intern_shape: sub-shape must be owned by ShapeArena");
                        }
                        const auto* sub = reinterpret_cast<const Runtime::ShapeLayout*>(sub_addr);
                        if (fe.offset() > sl.size || sub->size > sl.size - fe.offset()) {
                            throw std::runtime_error("shapes.intern_shape: field exceeds shape size");
                        }
                        entries.push_back(fe);
                    }
                    uint64_t addr = rt.shapes.intern_struct(entries, sl.size, sl.align);
                    return rt.make_pointer(Runtime::PointerLayout{addr, rt.shapes.shape_meta, 0});
                }
                case K::SymbolByteLen: {
                    auto sym = rt.as<Runtime::SymbolId>(read_typed_slot(rt, "sym", rt.shapes.symbol_shape, "Symbol"));
                    return rt.push<uint64_t>(rt.shapes.raw8_shape, rt.symbols.name(sym).size());
                }
                case K::SymbolByteAt: {
                    auto sym = rt.as<Runtime::SymbolId>(read_typed_slot(rt, "sym", rt.shapes.symbol_shape, "Symbol"));
                    auto idx = rt.as<uint64_t>(read_typed_slot(rt, "index", rt.shapes.raw8_shape, "raw8"));
                    std::string_view sv = rt.symbols.name(sym);
                    if (idx >= sv.size()) throw std::out_of_range("symbols.byte_at: out of range");
                    return rt.push<uint8_t>(rt.shapes.raw1_shape, static_cast<uint8_t>(sv[idx]));
                }
                case K::SymbolToBytes: {
                    auto sym = rt.as<Runtime::SymbolId>(read_typed_slot(rt, "sym", rt.shapes.symbol_shape, "Symbol"));
                    return rt.make_raw_bytes(rt.symbols.name(sym));
                }
                case K::SymbolInternBytes: {
                    Runtime::Value v = read_named_slot(rt, "bytes");
                    const auto* sl = v.shape();
                    if (!sl || !sl->is_leaf() || sl->align != 1) {
                        throw std::runtime_error(
                            "symbols.intern_bytes: field 'bytes' must be a RawBytes leaf value (align = 1, got " +
                            rt.describe_shape(v.shape_addr) + ")");
                    }
                    auto raw = rt.bytes(v);
                    return rt.make_symbol(rt.symbols.intern(
                        std::string_view(reinterpret_cast<const char*>(raw.data()), raw.size())));
                }
                case K::BytesAt: {
                    Runtime::Value v = read_named_slot(rt, "bytes");
                    const auto* sl = v.shape();
                    if (!sl || !sl->is_leaf() || sl->align != 1) {
                        throw std::runtime_error(
                            "intrinsics.bytes_at: field 'bytes' must be a RawBytes leaf value (align = 1, got " +
                            rt.describe_shape(v.shape_addr) + ")");
                    }
                    auto idx = rt.as<uint64_t>(read_typed_slot(rt, "index", rt.shapes.raw8_shape, "raw8"));
                    auto raw = rt.bytes(v);
                    uint8_t ch = lang_bc_bytes_at(raw.data(), raw.size(), idx);
                    return rt.push<uint8_t>(rt.shapes.raw1_shape, ch);
                }
                case K::BytesSlice: {
                    Runtime::Value v = read_named_slot(rt, "bytes");
                    const auto* sl = v.shape();
                    if (!sl || !sl->is_leaf() || sl->align != 1) {
                        throw std::runtime_error(
                            "intrinsics.bytes_slice: field 'bytes' must be a RawBytes leaf value (align = 1, got " +
                            rt.describe_shape(v.shape_addr) + ")");
                    }
                    auto start = rt.as<uint64_t>(read_typed_slot(rt, "start", rt.shapes.raw8_shape, "raw8"));
                    auto len = rt.as<uint64_t>(read_typed_slot(rt, "len", rt.shapes.raw8_shape, "raw8"));
                    const uint64_t total_sz = sl->size;
                    if (start > total_sz || len > total_sz - start) {
                        throw std::out_of_range("intrinsics.bytes_slice: out of range");
                    }
                    uint64_t leaf = rt.shapes.intern_leaf(len, 1);
                    if (len == 0) return Runtime::Value{leaf, 0};
                    uint64_t dst_off = rt.scratch().alloc(len, 1);
                    std::memcpy(rt.scratch().base + dst_off, rt.scratch().base + v.offset + start, len);
                    return Runtime::Value{leaf, dst_off};
                }
                case K::BytesConcat: {
                    Runtime::Value lhs = read_named_slot(rt, "lhs");
                    Runtime::Value rhs = read_named_slot(rt, "rhs");
                    const auto* sl_l = lhs.shape();
                    const auto* sl_r = rhs.shape();
                    if (!sl_l || !sl_l->is_leaf() || sl_l->align != 1 ||
                        !sl_r || !sl_r->is_leaf() || sl_r->align != 1) {
                        throw std::runtime_error(
                            "intrinsics.bytes_concat: fields 'lhs' and 'rhs' must be RawBytes leaf values (align = 1, got lhs=" +
                            rt.describe_shape(lhs.shape_addr) + ", rhs=" + rt.describe_shape(rhs.shape_addr) + ")");
                    }
                    const uint64_t lsz = sl_l->size;
                    const uint64_t rsz = sl_r->size;
                    const uint64_t total = lsz + rsz;
                    uint64_t leaf = rt.shapes.intern_leaf(total, 1);
                    if (total == 0) return Runtime::Value{leaf, 0};
                    uint64_t dst_off = rt.scratch().alloc(total, 1);
                    uint8_t* base = rt.scratch().base;
                    if (lsz > 0) std::memcpy(base + dst_off, base + lhs.offset, lsz);
                    if (rsz > 0) std::memcpy(base + dst_off + lsz, base + rhs.offset, rsz);
                    return Runtime::Value{leaf, dst_off};
                }
            }
            throw std::runtime_error("Evaluator::eval_intrinsic: unknown RuntimeIntrinsicKind");
        },
    }, spec);
}

EvalTask Evaluator::eval_proto(uint64_t proto_addr) {
    Runtime::Profiler::record_eval_proto();
    const uint64_t m = rt.mark();
    const Runtime::PrototypeObject* obj = rt.prototypes.get(proto_addr);
    if (const auto* ast_p = std::get_if<Runtime::AstProto>(&obj->payload)) {
        EvalOutcome out = co_await eval_expr(ast_p->ast);
        out.value = rt.commit(m, out.value);
        co_return out;
    }
    if (const auto* np = std::get_if<Runtime::NativeProto>(&obj->payload)) {
        if (!np->fn) {
            throw std::runtime_error("#evaluate: unbound native prototype '" + np->extern_name + "'");
        }
        Runtime::Value out = np->fn(*this);
        bool brk = std::exchange(pending_break_, false);
        co_return EvalOutcome{rt.commit(m, out), brk};
    }
    Runtime::Value val = std::visit(Overloaded{
        [](const Runtime::AstProto&) -> Runtime::Value {
            throw std::logic_error("Evaluator::eval_proto: AstProto handled above");
        },
        [](const Runtime::NativeProto&) -> Runtime::Value {
            throw std::logic_error("Evaluator::eval_proto: NativeProto handled above");
        },
        [&](const Runtime::FfiProto& p) -> Runtime::Value {
            return rt.ffi_cache.call_extern(rt, p.binding);
        },
        [&](const Runtime::FfiBindPtrProto& p) -> Runtime::Value {
            Runtime::Value fn_val = read_slot_bytes(rt, p.spec.fn_slot, 8);
            void* fn_ptr = reinterpret_cast<void*>(rt.as<uint64_t>(fn_val));
            if (!fn_ptr) {
                throw std::runtime_error("#evaluate: ffi.bind_ptr received null function pointer");
            }
            return rt.make_proto(rt.prototypes.create_bound_ffi(Runtime::BoundFfiSpec{
                fn_ptr, p.spec.args_shape_addr, p.spec.ret_shape_addr, p.spec.cc}));
        },
        [&](const Runtime::BoundFfiProto& p) -> Runtime::Value {
            return rt.ffi_cache.call_bound(rt, p.spec);
        },
        [&](const Runtime::IntrinsicProto& p) -> Runtime::Value {
            return eval_intrinsic(p.spec);
        },
    }, obj->payload);
    co_return EvalOutcome{rt.commit(m, val), false};
}

EvalTask Evaluator::eval_expr(const Ast::ExprPtr& expr) {
    if (!expr) {
        throw std::runtime_error("Evaluator::eval_expr: null AST expression");
    }
    if (const auto* v = std::get_if<Ast::ValueExpr>(&expr->node)) {
        co_return EvalOutcome{intern_ast_value(rt, v->value), false};
    }
    if (const auto* s = std::get_if<Ast::SequenceExpr>(&expr->node)) {
        if (s->items.empty()) {
            throw std::runtime_error("Evaluator::eval_expr: empty SequenceExpr is forbidden");
        }
        EvalOutcome last{rt.make_unit(), false};
        for (size_t i = 0; i < s->items.size(); ++i) {
            const uint64_t m_stmt = rt.mark();
            last = co_await eval_expr(s->items[i]);
            if (last.is_break) {
                co_return last;
            }
            if (i + 1 < s->items.size()) {
                rt.reset(m_stmt);
            }
        }
        co_return last;
    }
    if (const auto* b = std::get_if<Ast::BuiltinExpr>(&expr->node)) {
        co_return co_await eval_builtin(*b);
    }
    throw std::runtime_error("Evaluator::eval_expr: unknown AST node");
}

EvalTask Evaluator::eval_builtin(const Ast::BuiltinExpr& b) {
    using K = Ast::BuiltinKind;
    auto expect_shape = [&](const Runtime::Value& v, uint64_t expected, const char* msg) {
        if (v.shape_addr != expected) {
            throw std::runtime_error(std::string(msg) + " (got " + rt.describe_shape(v.shape_addr) + ")");
        }
    };

    const uint64_t m = rt.mark();
    std::vector<Runtime::Value> args;
    args.reserve(b.args.size());
    for (const auto& arg_expr : b.args) {
        EvalOutcome arg_out = co_await eval_expr(arg_expr);
        if (arg_out.is_break) {
            arg_out.value = rt.commit(m, arg_out.value);
            co_return arg_out;
        }
        args.push_back(arg_out.value);
    }

    Runtime::ConstructingFrame* frame = rt.current_frame();

    switch (b.kind) {
        case K::This:
            co_return EvalOutcome{rt.make_pointer(frame ? frame->frame_pointer() : Runtime::PointerLayout{}), false};
        case K::Caller:
            co_return EvalOutcome{rt.make_handle(rt.active_coro->caller_handle), false};
        case K::In:
            co_return EvalOutcome{rt.make_pointer(rt.active_coro->in_pointer()), false};

        case K::Evaluate: {
            expect_shape(args[0], rt.shapes.prototype_shape, "#evaluate: argument must be a Prototype");
            EvalOutcome out = co_await eval_proto(rt.as<uint64_t>(args[0]));
            out.value = rt.commit(m, out.value);
            co_return out;
        }
        case K::Block: {
            if (args.size() < 2 || ((args.size() - 2) % 3) != 0) {
                throw std::runtime_error("#block: expects 2 + 3*N arguments (proto, is_mut, [sym, val, mut]...)");
            }
            expect_shape(args[0], rt.shapes.prototype_shape, "#block: first argument must be a Prototype");
            expect_shape(args[1], rt.shapes.raw1_shape, "#block: second argument (is_mut) must be raw1 (bytes(1, 1))");
            uint64_t proto_addr = rt.as<uint64_t>(args[0]);
            bool is_mut = rt.as<uint8_t>(args[1]) != 0;
            const size_t seed_count = (args.size() - 2) / 3;
            std::vector<BlockSeed> seeds;
            seeds.reserve(seed_count);
            for (size_t i = 0; i < seed_count; ++i) {
                const size_t base = 2 + i * 3;
                expect_shape(args[base], rt.shapes.symbol_shape, "#block: seed symbol must be a Symbol");
                expect_shape(args[base + 2], rt.shapes.raw1_shape, "#block: seed is_mut must be raw1 (bytes(1, 1))");
                seeds.push_back(BlockSeed{
                    rt.as<Runtime::SymbolId>(args[base]),
                    args[base + 1],
                    rt.as<uint8_t>(args[base + 2]) != 0,
                });
            }
            Runtime::ConstructingFrame* parent_frame = rt.current_frame();
            Runtime::ConstructingFrame* child_frame = rt.active_coro->push_frame();
            Runtime::FrameSlot* slot = nullptr;
            try {
                for (const auto& seed : seeds) {
                    Runtime::FrameSlot* s = child_frame->allocate_val(
                        seed.val.shape_addr, rt.bytes(seed.val), seed.is_mut);
                    if (!child_frame->bind(seed.sym, s->pointer())) {
                        throw std::runtime_error("#block: duplicate seed symbol");
                    }
                }
                EvalOutcome out = co_await eval_proto(proto_addr);
                if (out.is_break) {
                    rt.active_coro->pop_frame();
                    slot = rt.allocate_val(out.value, is_mut);
                } else {
                    slot = child_frame->close_into(*parent_frame, rt.shapes, is_mut);
                    rt.active_coro->pop_frame();
                }
            } catch (...) {
                rt.active_coro->pop_frame();
                rt.reset(m);
                throw;
            }
            rt.reset(m);
            co_return EvalOutcome{rt.make_pointer(slot->pointer()), false};
        }
        case K::New: {
            expect_shape(args[0], rt.shapes.prototype_shape, "#new: argument must be a Prototype");
            uint64_t proto_addr = rt.as<uint64_t>(args[0]);
            Runtime::Coroutine* child = rt.coroutines.create();
            child->state = Runtime::CoroutineState::Suspended;
            child->proto_addr = proto_addr;
            child->push_frame();

            CoroEntry entry = run_child_coro(child, proto_addr);
            auto h = entry.release();
            child->root_handle = h;
            child->resume_handle = h;
            co_return EvalOutcome{rt.make_handle(child->self_handle), false};
        }
        case K::Destroy: {
            expect_shape(args[0], rt.shapes.handle_shape, "#destroy: argument must be a Handle");
            co_return EvalOutcome{
                rt.push<uint8_t>(
                    rt.shapes.raw1_shape, rt.coroutines.destroy(rt.as<uint64_t>(args[0])) ? 1 : 0),
                false};
        }
        case K::CoroRootFrame: {
            expect_shape(args[0], rt.shapes.handle_shape, "#coro_root_frame: argument must be a Handle");
            Runtime::Coroutine* target = rt.coroutines.resolve(rt.as<uint64_t>(args[0]));
            if (!target || !target->root_frame()) {
                co_return EvalOutcome{rt.make_pointer(Runtime::PointerLayout{}), false};
            }
            co_return EvalOutcome{rt.make_pointer(target->root_frame()->frame_pointer()), false};
        }

        case K::Allocate: {
            expect_shape(args[0], rt.shapes.pointer_shape, "#allocate: arg 0 must be Pointer(Shape)");
            expect_shape(args[1], rt.shapes.raw1_shape, "#allocate: arg 1 must be bytes(1, 1)");
            auto sp = rt.as<Runtime::PointerLayout>(args[0]);
            if (sp.shape_ptr != rt.shapes.shape_meta || sp.addr == 0 || !rt.shapes.owns(sp.addr)) {
                throw std::runtime_error("#allocate: arg 0 must be a valid Pointer(Shape) in ShapeArena");
            }
            bool is_mut = rt.as<uint8_t>(args[1]) != 0;
            Runtime::FrameSlot* slot = frame->allocate(sp.addr, is_mut);
            co_return EvalOutcome{rt.make_pointer(slot->pointer()), false};
        }
        case K::AllocateVal: {
            expect_shape(args[1], rt.shapes.raw1_shape, "#allocate_val: arg 1 must be bytes(1, 1)");
            bool is_mut = rt.as<uint8_t>(args[1]) != 0;
            Runtime::FrameSlot* slot = rt.allocate_val(args[0], is_mut);
            rt.reset(m);
            co_return EvalOutcome{rt.make_pointer(slot->pointer()), false};
        }
        case K::Touch: {
            expect_shape(args[0], rt.shapes.pointer_shape, "#touch: argument must be a Pointer");
            frame->touch(rt.as<Runtime::PointerLayout>(args[0]));
            rt.reset(m);
            co_return EvalOutcome{rt.make_unit(), false};
        }
        case K::Bind: {
            expect_shape(args[0], rt.shapes.symbol_shape, "#bind: arg 0 must be a Symbol");
            expect_shape(args[1], rt.shapes.pointer_shape, "#bind: arg 1 must be a Pointer");
            bool ok = frame->bind(
                rt.as<Runtime::SymbolId>(args[0]), rt.as<Runtime::PointerLayout>(args[1]));
            rt.reset(m);
            co_return EvalOutcome{rt.push<uint8_t>(rt.shapes.raw1_shape, ok ? 1 : 0), false};
        }
        case K::Drop: {
            expect_shape(args[0], rt.shapes.pointer_shape, "#drop: argument must be a Pointer");
            frame->drop_in_chain(rt.as<Runtime::PointerLayout>(args[0]));
            rt.reset(m);
            co_return EvalOutcome{rt.make_unit(), false};
        }

        case K::Deref: {
            expect_shape(args[0], rt.shapes.pointer_shape, "#deref: argument must be a Pointer");
            const auto ptr = rt.as<Runtime::PointerLayout>(args[0]);
            if (ptr.is_null() || ptr.shape_ptr == 0) {
                std::string extra;
                if (const auto* fb = std::get_if<Ast::BuiltinExpr>(&b.args[0]->node);
                    fb && fb->kind == K::Field && fb->args.size() == 2) {
                    if (const auto* ve = std::get_if<Ast::ValueExpr>(&fb->args[1]->node)) {
                        if (const auto* sv = std::get_if<Ast::SymbolVal>(&ve->value.data)) {
                            extra = "field '" + sv->name + "' not found";
                        }
                    }
                }
                if (frame) {
                    std::string f_desc = rt.describe_shape(reinterpret_cast<uint64_t>(&frame->live_shape));
                    if (!extra.empty()) extra += "; ";
                    extra += "#this has " + f_desc;
                }
                if (!extra.empty()) {
                    throw std::runtime_error("#deref: null or untyped pointer (" + extra + ")");
                }
            }
            co_return EvalOutcome{rt.commit(m, rt.deref(ptr)), false};
        }
        case K::Write: {
            expect_shape(args[0], rt.shapes.pointer_shape, "#write: arg 0 must be a Pointer");
            const auto dst = rt.as<Runtime::PointerLayout>(args[0]);
            if (!dst.is_null() && dst.shape_ptr != 0 && dst.shape_ptr != args[1].shape_addr) {
                throw std::runtime_error(
                    "#write: shape mismatch (destination expects " + rt.describe_shape(dst.shape_ptr)
                    + ", got " + rt.describe_shape(args[1].shape_addr) + ")");
            }
            rt.write(dst, args[1]);
            rt.reset(m);
            co_return EvalOutcome{rt.make_unit(), false};
        }

        case K::Field: {
            expect_shape(args[0], rt.shapes.pointer_shape, "#field: arg 0 must be a Pointer");
            expect_shape(args[1], rt.shapes.symbol_shape, "#field: arg 1 must be a Symbol");
            auto fptr = rt.field(rt.as<Runtime::PointerLayout>(args[0]), rt.as<Runtime::SymbolId>(args[1]));
            rt.reset(m);
            co_return EvalOutcome{rt.make_pointer(fptr), false};
        }
        case K::Shape: {
            const Runtime::ShapeLayout* s = args[0].shape();
            if (!s) throw std::runtime_error("#shape: value has null shape");
            uint64_t sh_a = args[0].shape_addr;
            rt.reset(m);
            co_return EvalOutcome{rt.make_pointer(Runtime::PointerLayout{sh_a, rt.shapes.shape_meta, 0}), false};
        }

        case K::Branch: {
            expect_shape(args[0], rt.shapes.raw1_shape, "#branch: arg 0 must be bytes(1, 1)");
            expect_shape(args[1], rt.shapes.prototype_shape, "#branch: arg 1 must be a Prototype");
            expect_shape(args[2], rt.shapes.prototype_shape, "#branch: arg 2 must be a Prototype");
            bool cond = rt.as<uint8_t>(args[0]) != 0;
            uint64_t chosen = rt.as<uint64_t>(cond ? args[1] : args[2]);
            EvalOutcome out = co_await eval_proto(chosen);
            out.value = rt.commit(m, out.value);
            co_return out;
        }
        case K::Break: {
            co_return EvalOutcome{rt.commit(m, args[0]), true};
        }
        case K::Resume: {
            expect_shape(args[0], rt.shapes.handle_shape, "#resume: arg 0 must be a Handle");
            Runtime::Coroutine* target = rt.coroutines.resolve(rt.as<uint64_t>(args[0]));
            Runtime::Value r = co_await ResumeAwaiter{*this, target, &args[1]};
            co_return EvalOutcome{rt.commit(m, r), false};
        }
    }
    throw std::runtime_error("Evaluator::eval_builtin: unknown BuiltinKind");
}

} // namespace reverSilly::Lang::Eval
