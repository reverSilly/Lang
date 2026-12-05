#pragma once

#include "../ast/Ast.h"
#include "../runtime/Runtime.h"

#include <coroutine>
#include <cstdint>
#include <exception>
#include <utility>

namespace reverSilly::Lang::Eval {

// Standalone AstValue <-> Runtime::Value stage boundary conversion.
// reify_ast_value rejects stack/frame Pointers (allowing immutable ShapeArena Pointer(Shape)), Handle, NativeProto, and BoundFfiProto.
Ast::AstValue reify_ast_value(const Runtime::RuntimeContext& rt, const Runtime::Value& val);
Runtime::Value intern_ast_value(Runtime::RuntimeContext& rt, const Ast::AstValue& av);

struct EvalOutcome {
    Runtime::Value value{};
    bool is_break = false;
};

struct EvalTask {
    struct promise_type {
        std::coroutine_handle<> continuation = std::noop_coroutine();
        EvalOutcome result{};
        std::exception_ptr exception = nullptr;

        EvalTask get_return_object() noexcept {
            return EvalTask{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }

        struct FinalAwaiter {
            bool await_ready() noexcept { return false; }
            std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> h) noexcept {
                return h.promise().continuation;
            }
            void await_resume() noexcept {}
        };

        FinalAwaiter final_suspend() noexcept { return {}; }
        void return_value(EvalOutcome v) noexcept { result = std::move(v); }
        void unhandled_exception() noexcept { exception = std::current_exception(); }
    };

    using Handle = std::coroutine_handle<promise_type>;
    Handle handle{};

    explicit EvalTask(Handle h) noexcept : handle(h) {}
    EvalTask(EvalTask&& o) noexcept : handle(std::exchange(o.handle, {})) {}
    EvalTask(const EvalTask&) = delete;
    EvalTask& operator=(const EvalTask&) = delete;

    ~EvalTask() {
        if (handle) handle.destroy();
    }

    struct Awaiter {
        Handle child;
        bool await_ready() noexcept { return false; }
        std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
            child.promise().continuation = caller;
            return child;
        }
        EvalOutcome await_resume() {
            if (child.promise().exception) {
                std::rethrow_exception(child.promise().exception);
            }
            return std::move(child.promise().result);
        }
    };

    Awaiter operator co_await() && noexcept { return Awaiter{handle}; }
};

struct CoroEntry {
    struct promise_type {
        std::coroutine_handle<> next_on_finish = std::noop_coroutine();
        Runtime::Value result{};
        std::exception_ptr exception = nullptr;

        CoroEntry get_return_object() noexcept {
            return CoroEntry{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }

        struct FinalAwaiter {
            bool await_ready() noexcept { return false; }
            std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> h) noexcept {
                return h.promise().next_on_finish;
            }
            void await_resume() noexcept {}
        };

        FinalAwaiter final_suspend() noexcept { return {}; }
        void return_value(Runtime::Value v) noexcept { result = std::move(v); }
        void unhandled_exception() noexcept { exception = std::current_exception(); }
    };

    using Handle = std::coroutine_handle<promise_type>;
    Handle handle{};

    explicit CoroEntry(Handle h) noexcept : handle(h) {}
    CoroEntry(CoroEntry&& o) noexcept : handle(std::exchange(o.handle, {})) {}
    CoroEntry(const CoroEntry&) = delete;
    CoroEntry& operator=(const CoroEntry&) = delete;

    Handle release() noexcept { return std::exchange(handle, {}); }

    ~CoroEntry() {
        if (handle) handle.destroy();
    }
};

// Core Evaluator: 4 Standalone AST Nodes + 20 Symmetric Core Builtins + C++20 Symmetric Coroutines
class Evaluator {
public:
    Runtime::RuntimeContext& rt;

    explicit Evaluator(Runtime::RuntimeContext& runtime) : rt(runtime) {}

    Runtime::Value run(const Ast::ExprPtr& expr);
    Runtime::Value eval_proto_sync(uint64_t proto_addr, bool* out_is_break = nullptr);
    struct BlockSeed {
        Runtime::SymbolId sym;
        Runtime::Value val;
        bool is_mut;
    };
    Runtime::Value eval_block_sync(
        uint64_t proto_addr, std::span<const BlockSeed> seeds, uint8_t* dst_ptr);
    void mark_native_break() noexcept { pending_break_ = true; }

private:
    std::exception_ptr child_exception_ = nullptr;
    bool pending_break_ = false;

    struct ResumeAwaiter {
        Evaluator& ev;
        Runtime::Coroutine* target;
        const Runtime::Value* payload;

        bool await_ready() noexcept { return false; }
        std::coroutine_handle<> await_suspend(std::coroutine_handle<> current_h);
        Runtime::Value await_resume();
    };

    Runtime::Value run_entry_sync(CoroEntry&& entry);
    CoroEntry run_main_entry(Ast::ExprPtr expr);
    CoroEntry run_proto_entry(uint64_t proto_addr, bool* out_is_break);
    CoroEntry run_block_entry(uint64_t proto_addr, std::span<const BlockSeed> seeds, uint8_t* dst_ptr);
    CoroEntry run_child_coro(Runtime::Coroutine* self, uint64_t proto_addr);
    EvalTask eval_block_into(uint64_t proto_addr, std::span<const BlockSeed> seeds, uint8_t* dst_ptr);
    EvalTask eval_proto(uint64_t proto_addr);
    Runtime::Value eval_intrinsic(const Runtime::IntrinsicSpec& spec);
    EvalTask eval_expr(const Ast::ExprPtr& expr);
    EvalTask eval_builtin(const Ast::BuiltinExpr& b);
};

} // namespace reverSilly::Lang::Eval
