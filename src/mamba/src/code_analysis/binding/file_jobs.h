#pragma once

#include <code_analysis/analysis_thread.h>
#include <code_analysis/compilation.h>

#include <algorithm>
#include <functional>
#include <numeric>
#include <thread>
#include <vector>

namespace mamba::detail {
    // Larger files start first. Publish cross-file results only after
    // all visits finish.
    inline void run_file_jobs(std::vector<std::size_t>& jobs, std::size_t workers, const auto& weight, const auto& run) {
        std::ranges::sort(jobs, std::greater{}, weight);
        parallel_for_files(jobs.size(), workers, [&](std::size_t slot) { run(jobs[slot]); });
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
