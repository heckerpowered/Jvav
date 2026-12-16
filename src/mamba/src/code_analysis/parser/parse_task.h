#pragma once

#include <mamba/code_analysis/parser/syntax_tree.h>

#include <coroutine>
#include <exception>

namespace mamba::detail {
    // One suspended grammar rule. The caller owns the frame until it has read
    // the node ID. Completing a child transfers control back to its parent.
    class parse_task {
    public:
        struct promise_type;
        using handle = std::coroutine_handle<promise_type>;

        struct promise_type {
            node_id result{};
            std::exception_ptr failure;
            std::coroutine_handle<> parent = std::noop_coroutine();

            parse_task get_return_object() noexcept {
                return parse_task(handle::from_promise(*this));
            }

            std::suspend_always initial_suspend() const noexcept { return {}; }
            void return_value(node_id node) noexcept { result = node; }
            void unhandled_exception() noexcept { failure = std::current_exception(); }

            struct resume_parent {
                bool await_ready() const noexcept { return false; }
                std::coroutine_handle<> await_suspend(handle child) const noexcept { return child.promise().parent; }
                void await_resume() const noexcept {}
            };

            resume_parent final_suspend() const noexcept { return {}; }
        };

        explicit parse_task(handle frame) noexcept : frame(frame) {}
        parse_task(const parse_task&) = delete;
        parse_task& operator=(const parse_task&) = delete;

        ~parse_task() { frame.destroy(); }

        // The root is resumed by the file's token consumer. Nested rules are
        // resumed by co_await, without retaining a worker or its call stack.
        [[nodiscard]] handle initial_handle() const noexcept { return frame; }
        [[nodiscard]] bool done() const noexcept { return frame.done(); }

        [[nodiscard]] node_id result() const {
            if (frame.promise().failure) {
                std::rethrow_exception(frame.promise().failure);
            }
            return frame.promise().result;
        }

        bool await_ready() const noexcept { return false; }

        handle await_suspend(std::coroutine_handle<> parent) const noexcept {
            frame.promise().parent = parent;
            return frame;
        }

        node_id await_resume() const { return result(); }

    private:
        handle frame;
    };
} // namespace mamba::detail
