#pragma once

#include <code_analysis/compilation.h>

#include <algorithm>
#include <atomic>
#include <exception>
#include <numeric>
#include <system_error>
#include <thread>

namespace mamba::detail {
    // Larger files start first. Each job writes only its own file and all
    // workers join before the caller can publish cross-file results.
    inline void run_file_jobs(std::vector<std::size_t>& jobs, std::size_t workers, const auto& weight, const auto& run) {
        std::ranges::sort(jobs, std::greater{}, weight);
        std::atomic_size_t next{0};
        std::vector<std::exception_ptr> failures(jobs.size());
        auto work = [&] {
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
        {
            std::vector<std::jthread> threads;
            threads.reserve(workers - 1);
            for (std::size_t i = 1; i < workers; ++i) {
                try {
                    threads.emplace_back(work);
                } catch (const std::system_error& error) {
                    if (error.code() != std::errc::resource_unavailable_try_again) throw;
                    break; // The caller and any existing workers can finish the batch.
                }
            }
            work();
        }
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
