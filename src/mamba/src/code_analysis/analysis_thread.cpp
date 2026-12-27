#include <code_analysis/analysis_thread.h>

#include <algorithm>
#include <atomic>
#include <exception>
#include <memory>
#include <system_error>
#include <vector>

namespace mamba {
    namespace {
        // One team for successive compiler phases. A nested job or another
        // compilation can make progress on its caller without waiting for us.
        class file_workers {
            struct worker {
                enum class phase { idle, offered, running, stopping };
                std::atomic<phase> state{phase::idle};
                const std::function<void()>* batch = nullptr;
                analysis_thread thread{[this](std::stop_token) {
                    for (;;) {
                        state.wait(phase::idle, std::memory_order_relaxed);
                        auto expected = phase::offered;
                        if (!state.compare_exchange_strong(expected, phase::running, std::memory_order_acquire)) {
                            if (expected == phase::stopping) return;
                            continue;
                        }
                        (*batch)();
                        state.store(phase::idle, std::memory_order_release);
                        state.notify_one();
                    }
                }};

                void offer(const std::function<void()>& work) {
                    batch = &work;
                    state.store(phase::offered, std::memory_order_release);
                    state.notify_one();
                }

                void finish() {
                    // The caller drained the shared queue. Withdraw an unclaimed
                    // offer without waiting for a descheduled worker. A worker
                    // that claimed the callback must release it before we return.
                    auto expected = phase::offered;
                    if (!state.compare_exchange_strong(expected, phase::idle, std::memory_order_acquire) && expected == phase::running)
                        state.wait(phase::running, std::memory_order_acquire);
                    batch = nullptr;
                }

                ~worker() {
                    state.store(phase::stopping, std::memory_order_release);
                    state.notify_one();
                }
            };
            std::vector<std::unique_ptr<worker>> team;
            std::atomic_flag busy{};

        public:
            void run(std::size_t count, const std::function<void()>& work) {
                if (busy.test_and_set(std::memory_order_acquire)) return work();
                struct release {
                    std::atomic_flag& flag;
                    ~release() { flag.clear(std::memory_order_release); }
                } lock{busy};
                while (team.size() < count) {
                    try {
                        team.push_back(std::make_unique<worker>());
                    } catch (const std::system_error& error) {
                        if (error.code() != std::errc::resource_unavailable_try_again) throw;
                        break;
                    }
                }
                count = std::min(count, team.size());
                for (std::size_t i = 0; i < count; ++i) team[i]->offer(work);
                work();
                for (std::size_t i = 0; i < count; ++i) team[i]->finish();
            }
        };
    } // namespace

    void parallel_for_files(std::size_t count, std::size_t workers, const std::function<void(std::size_t)>& visit) {
        const auto limit = std::min(workers, count);
        if (limit < 2) {
            for (std::size_t i = 0; i < count; ++i) visit(i);
            return;
        }
        static file_workers pool;
        std::atomic_size_t next{0};
        std::vector<std::exception_ptr> failures(count);
        auto work = [&]() noexcept {
            for (;;) {
                const auto slot = next.fetch_add(1, std::memory_order_relaxed);
                if (slot >= count) return;
                try {
                    visit(slot);
                } catch (...) {
                    failures[slot] = std::current_exception();
                }
            }
        };
        pool.run(limit - 1, work);
        for (const auto& failure : failures)
            if (failure) std::rethrow_exception(failure);
    }
} // namespace mamba
