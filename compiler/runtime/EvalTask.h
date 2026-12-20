#pragma once

#include "Shape.h"

#include <coroutine>
#include <exception>
#include <utility>
#include <variant>

namespace reverSilly::Lang::Runtime {

struct EvalOutcome {
    Value value{};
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

struct EvalStep {
    std::variant<EvalOutcome, EvalTask> body;

    static EvalStep sync(EvalOutcome out) noexcept {
        return EvalStep{std::move(out)};
    }
    static EvalStep async(EvalTask task) noexcept {
        return EvalStep{std::move(task)};
    }
};

} // namespace reverSilly::Lang::Runtime
