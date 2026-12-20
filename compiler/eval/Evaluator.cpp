#include "Evaluator.h"
#include "../utility/Overloaded.h"
#include "../runtime/AstValueBridge.h"
#include "../runtime/Profiler.h"
#include "../runtime/PureOps.h"

#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace reverSilly::Lang::Eval {

Runtime::Value Evaluator::run_entry_sync(CoroEntry&& entry) {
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

Runtime::Value Evaluator::run(const Ast::ExprPtr& expr) {
    return run_entry_sync(run_main_entry(expr));
}

Runtime::Value Evaluator::eval_proto_sync(uint64_t proto_addr, bool* out_is_break) {
    if (out_is_break) *out_is_break = false;
    return run_entry_sync(run_proto_entry(proto_addr, out_is_break));
}

Runtime::Value Evaluator::eval_block_sync(
    uint64_t proto_addr, std::span<const BlockSeed> seeds, uint8_t* dst_ptr) {
    return run_entry_sync(run_block_entry(proto_addr, seeds, dst_ptr));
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

EvalTask Evaluator::eval_block_into(
    uint64_t proto_addr, std::span<const BlockSeed> seeds, uint8_t* dst_ptr, uint8_t* scratch_mark) {
    Runtime::BlockScope scope(rt);
    for (const auto& seed : seeds) {
        scope.bind_seed(seed.sym, seed.val, seed.is_mut);
    }
    if (scratch_mark) {
        rt.reset(scratch_mark);
    }
    EvalOutcome out = co_await eval_proto(proto_addr);
    co_return EvalOutcome{scope.finish(out.is_break, out.value, dst_ptr), false};
}

CoroEntry Evaluator::run_block_entry(
    uint64_t proto_addr, std::span<const BlockSeed> seeds, uint8_t* dst_ptr) {
    EvalOutcome out = co_await eval_block_into(proto_addr, seeds, dst_ptr);
    co_return out.value;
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
        rt.pending_coro_exception = uncaught;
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
    if (ev.rt.pending_coro_exception) {
        std::exception_ptr ex = std::exchange(ev.rt.pending_coro_exception, nullptr);
        std::rethrow_exception(ex);
    }
    return ev.rt.make_unit();
}

EvalTask Evaluator::eval_proto(uint64_t proto_addr) {
    Runtime::Profiler::record_eval_proto();
    const Runtime::PrototypeObject* obj = rt.prototypes.get(proto_addr);
    if (const auto* ast_p = std::get_if<Runtime::AstProto>(&obj->payload)) {
        uint8_t* const m = rt.mark();
        EvalOutcome out = co_await eval_expr(ast_p->ast);
        out.value = rt.commit(m, out.value);
        co_return out;
    }
    co_return Runtime::eval_sync_proto(rt, proto_addr);
}

EvalTask Evaluator::eval_expr(const Ast::ExprPtr& expr) {
    if (!expr) {
        throw std::runtime_error("Evaluator::eval_expr: null AST expression");
    }
    if (const auto* v = std::get_if<Ast::ValueExpr>(&expr->node)) {
        co_return EvalOutcome{Runtime::intern_ast_value(rt, v->value), false};
    }
    if (const auto* s = std::get_if<Ast::SequenceExpr>(&expr->node)) {
        if (s->items.empty()) {
            throw std::runtime_error("Evaluator::eval_expr: empty SequenceExpr is forbidden");
        }
        EvalOutcome last{rt.make_unit(), false};
        for (size_t i = 0; i < s->items.size(); ++i) {
            uint8_t* const m_stmt = rt.mark();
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

    uint8_t* const m = rt.mark();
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

    Runtime::FrameDesc* frame = rt.current_frame();

    switch (b.kind) {
        case K::This:
            co_return EvalOutcome{rt.make_pointer(frame ? frame->frame_pointer(rt.shapes) : Runtime::PointerLayout{}), false};
        case K::Caller:
            co_return EvalOutcome{rt.make_handle(rt.active_coro->caller_handle), false};
        case K::In:
            co_return EvalOutcome{rt.make_pointer(rt.active_coro->in_pointer()), false};

        case K::Evaluate: {
            expect_shape(args[0], rt.shapes.prototype_shape, "#evaluate: argument must be a Prototype");
            const uint64_t proto_addr = rt.as<uint64_t>(args[0]);
            rt.reset(m);
            EvalOutcome out = co_await eval_proto(proto_addr);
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
            uint8_t* dst_ptr = rt.active_coro->frame_stack.mark();
            EvalOutcome block_out = co_await eval_block_into(proto_addr, seeds, dst_ptr, m);
            rt.reset(m);
            Runtime::PointerLayout slot_ptr = rt.current_frame()->register_live_slot(
                block_out.value.ptr, block_out.value.shape_addr, is_mut);
            co_return EvalOutcome{rt.make_pointer(slot_ptr), false};
        }
        case K::New: {
            expect_shape(args[0], rt.shapes.prototype_shape, "#new: arg 0 must be a Prototype");
            expect_shape(args[1], rt.shapes.raw8_shape, "#new: arg 1 (frame_bytes) must be raw8");
            expect_shape(args[2], rt.shapes.raw8_shape, "#new: arg 2 (scratch_bytes) must be raw8");
            uint64_t proto_addr = rt.as<uint64_t>(args[0]);
            uint64_t frame_bytes = rt.as<uint64_t>(args[1]);
            uint64_t scratch_bytes = rt.as<uint64_t>(args[2]);
            if (frame_bytes == 0 || scratch_bytes == 0) {
                throw std::runtime_error("#new: frame_bytes and scratch_bytes must be > 0");
            }
            Runtime::Coroutine* child = rt.coroutines.create(
                static_cast<size_t>(frame_bytes), static_cast<size_t>(scratch_bytes));
            child->state = Runtime::CoroutineState::Suspended;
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
            if (!target) {
                co_return EvalOutcome{rt.make_pointer(Runtime::PointerLayout{}), false};
            }
            co_return EvalOutcome{rt.make_pointer(target->root_frame_pointer(rt.shapes)), false};
        }

        case K::Allocate: {
            expect_shape(args[0], rt.shapes.pointer_shape, "#allocate: arg 0 must be Pointer(Shape)");
            expect_shape(args[1], rt.shapes.raw1_shape, "#allocate: arg 1 must be bytes(1, 1)");
            auto sp = rt.as<Runtime::PointerLayout>(args[0]);
            if (!rt.shapes.is_valid_shape_ptr(sp)) {
                throw std::runtime_error("#allocate: arg 0 must be a valid Pointer(Shape) in ShapeArena");
            }
            bool is_mut = rt.as<uint8_t>(args[1]) != 0;
            Runtime::PointerLayout slot_ptr = frame->allocate(sp.addr, is_mut);
            co_return EvalOutcome{rt.make_pointer(slot_ptr), false};
        }
        case K::AllocateVal: {
            expect_shape(args[1], rt.shapes.raw1_shape, "#allocate_val: arg 1 must be bytes(1, 1)");
            bool is_mut = rt.as<uint8_t>(args[1]) != 0;
            Runtime::PointerLayout slot_ptr = rt.allocate_val(args[0], is_mut);
            rt.reset(m);
            co_return EvalOutcome{rt.make_pointer(slot_ptr), false};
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
            rt.active_coro->drop_in_chain(rt.as<Runtime::PointerLayout>(args[0]));
            rt.reset(m);
            co_return EvalOutcome{rt.make_unit(), false};
        }
        case K::Move: {
            expect_shape(args[0], rt.shapes.pointer_shape, "#move: argument must be a Pointer");
            const auto ptr = rt.as<Runtime::PointerLayout>(args[0]);
            Runtime::Value val = rt.deref(ptr);
            rt.active_coro->drop_in_chain(ptr);
            co_return EvalOutcome{rt.commit(m, val), false};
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
                    std::string f_desc = rt.describe_shape(frame->open_shape());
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
            Runtime::PointerLayout out{};
            lang_bc_make_shape_ptr(args[0].shape_addr, rt.shapes.shape_meta, &out);
            rt.reset(m);
            co_return EvalOutcome{rt.make_pointer(out), false};
        }
        case K::Proto: {
            expect_shape(args[0], rt.shapes.proto_desc_shape, "#proto: argument must be a ProtoDesc");
            const uint64_t desc_addr = rt.as<uint64_t>(args[0]);
            rt.reset(m);
            if (auto cached = rt.proto_descs.cached_proto(desc_addr)) {
                co_return EvalOutcome{rt.make_proto(*cached), false};
            }
            const Runtime::ProtoDescObject* desc = rt.proto_descs.get(desc_addr);
            if (!desc) {
                throw std::runtime_error("#proto: invalid ProtoDesc handle");
            }
            const uint64_t proto_addr = std::visit(Utility::Overloaded{
                [&](const Runtime::AstProtoDesc& ap) -> uint64_t {
                    return rt.prototypes.create_ast(ap.ast);
                },
                [&](const Runtime::IntrinsicDesc& id) -> uint64_t {
                    return rt.prototypes.create_intrinsic(id.spec);
                },
                [&](const Runtime::FfiExternDesc& fe) -> uint64_t {
                    return rt.prototypes.create_native(fe.binding.symbol_name, rt.ffi_cache.materialize_extern(rt, fe.binding));
                },
                [&](const Runtime::FfiBindPtrDesc& fb) -> uint64_t {
                    return rt.prototypes.create_ffi_bind_ptr(fb.spec);
                },
                [&](const Runtime::AotFnDesc&) -> uint64_t {
                    throw std::runtime_error("#proto: AotFnDesc cannot be instantiated in interpreter");
                },
            }, desc->payload);
            rt.proto_descs.cache_proto(desc_addr, proto_addr);
            co_return EvalOutcome{rt.make_proto(proto_addr), false};
        }

        case K::Branch: {
            expect_shape(args[0], rt.shapes.raw1_shape, "#branch: arg 0 must be bytes(1, 1)");
            expect_shape(args[1], rt.shapes.prototype_shape, "#branch: arg 1 must be a Prototype");
            expect_shape(args[2], rt.shapes.prototype_shape, "#branch: arg 2 must be a Prototype");
            bool cond = rt.as<uint8_t>(args[0]) != 0;
            uint64_t chosen = rt.as<uint64_t>(cond ? args[1] : args[2]);
            rt.reset(m);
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
