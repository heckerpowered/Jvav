#pragma once

#include <code_analysis/analysis_thread.h>
#include <code_analysis/compilation.h>

#include <algorithm>
#include <atomic>
#include <exception>
#include <functional>
#include <memory>
#include <numeric>
#include <semaphore>
#include <system_error>
#include <thread>

namespace mamba::detail {
    // One team for successive compiler phases. A nested job or another
    // compilation can make progress on its caller without waiting for us.
    class file_workers {
        struct worker {
            std::binary_semaphore start{0}, done{0};
            const std::function<void()>* batch = nullptr;
            analysis_thread thread{[this](std::stop_token) {
                for (;;) {
                    start.acquire();
                    if (!batch) return;
                    (*batch)();
                    batch = nullptr;
                    done.release();
                }
            }};

            ~worker() { start.release(); }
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
            for (std::size_t i = 0; i < count; ++i) {
                team[i]->batch = &work;
                team[i]->start.release();
            }
            work();
            for (std::size_t i = 0; i < count; ++i) team[i]->done.acquire();
        }
    };

    inline file_workers& compiler_workers() {
        static file_workers workers;
        return workers;
    }

    // Larger files start first. Each job writes only its own file and all
    // workers join before the caller can publish cross-file results.
    inline void run_file_jobs(std::vector<std::size_t>& jobs, std::size_t workers, const auto& weight, const auto& run) {
        std::ranges::sort(jobs, std::greater{}, weight);
        std::atomic_size_t next{0};
        std::vector<std::exception_ptr> failures(jobs.size());
        auto work = [&]() noexcept {
            for (;;) {
                const auto slot = next.fetch_add(1, std::memory_order_relaxed);
                if (slot >= jobs.size()) return;
                const auto i = jobs[slot];
                try {
                    run(i);
                } catch (...) {
                    failures[slot] = std::current_exception();
                }
            }
        };
        compiler_workers().run(workers - 1, work);
        for (const auto& failure : failures)
            if (failure) std::rethrow_exception(failure);
    }

    inline void for_each_file_group(std::size_t count, std::size_t worker_count, std::size_t work_limit, const auto& weight, const auto& run) {
        const auto limit = worker_count ? worker_count : std::max(1u, std::thread::hardware_concurrency());
        const auto workers = std::min({ limit, count, work_limit });
        if (workers < 2) {
            for (std::size_t i = 0; i < count; ++i) run(i);
            return;
        }
        std::vector<std::size_t> jobs(count);
        std::iota(jobs.begin(), jobs.end(), std::size_t{});
        run_file_jobs(jobs, workers, weight, run);
    }

    inline void for_each_file(const compilation_context& context, std::size_t worker_count, const auto& run) {
        const auto weight = [&](std::size_t i) { return context.files[i].syntax.tree.nodes.size(); };
        std::size_t nodes = 0;
        for (const auto& file : context.files) nodes += file.syntax.tree.nodes.size();
        for_each_file_group(context.files.size(), worker_count, nodes / 2048, weight, run);
    }
}
