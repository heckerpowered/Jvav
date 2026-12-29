#include "progress.h"
#include <build_display.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <boost/nowide/iostream.hpp>
#include <cstdlib>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <conio.h>
#include <windows.h>
#else
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace {
    using namespace std::chrono;
    using stage = mamba::pipeline_stage;
    using timer = steady_clock;

    // Leave one line and one column free so redraws never rely on auto-wrap.
    constexpr int panel_lines = 13;
    bool can_redraw() {
        const auto* term = std::getenv("TERM");
        if (term && std::string_view(term) == "dumb") return false;
#ifdef _WIN32
        const auto handle = GetStdHandle(STD_ERROR_HANDLE);
        DWORD mode{};
        CONSOLE_SCREEN_BUFFER_INFO info{};
        return GetConsoleMode(handle, &mode) && (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) &&
               GetConsoleScreenBufferInfo(handle, &info) && info.srWindow.Right - info.srWindow.Left >= 78 &&
               info.srWindow.Bottom - info.srWindow.Top >= panel_lines;
#else
        winsize size{};
        return isatty(STDERR_FILENO) && ioctl(STDERR_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col >= 79 && size.ws_row > panel_lines;
#endif
    }

    struct activity {
        std::size_t workers = 0, peak = 0, completed = 0;
        nanoseconds busy{};
    };

    struct timeline {
        std::array<activity, 3> stages{};
        std::size_t deferred = 0;
        nanoseconds elapsed{}, overlap{}, triple{}, checks{};
        bool checking = false;
        // One bit per active stage. Grow the time scale instead of storing
        // an unbounded list of intervals for large compilations.
        std::array<unsigned, 256> slots{};
        nanoseconds resolution{1};

        void advance(nanoseconds now) {
            // Keep the three lanes at full width during later semantic
            // checks, which can take longer than the pipeline itself.
            if (checking) {
                checks = now - elapsed;
                return;
            }
            if (now <= elapsed) return;
            const auto interval = now - elapsed;
            unsigned active = 0;
            for (unsigned i = 0; i < stages.size(); ++i) {
                if (!stages[i].workers) continue;
                stages[i].busy += interval;
                active |= 1u << i;
            }
            // Compute overlap before rounding to display columns. Two
            // sequential calls may easily fall within a single column.
            if (active & (active - 1)) overlap += interval;
            if (active == 0b111) {
                triple += interval;
                active |= 0b1000;
            }
            while ((now - 1ns) / resolution >= static_cast<long long>(slots.size())) {
                for (std::size_t i = 0; i < slots.size() / 2; ++i) slots[i] = slots[2 * i] | slots[2 * i + 1];
                std::fill(slots.begin() + slots.size() / 2, slots.end(), 0);
                resolution *= 2;
            }
            if (active) {
                for (auto i = elapsed / resolution; i <= (now - 1ns) / resolution; ++i) slots[i] |= active;
            }
            elapsed = now;
        }

        std::string trace(unsigned index, bool color, nanoseconds position) const {
            constexpr int width = 48;
            std::string row;
            const auto count = std::max<std::int64_t>(1, (elapsed + resolution - 1ns) / resolution);
            for (int column = 0; column < width; ++column) {
                if (elapsed * (column + 1) > position * width) {
                    row += ' ';
                    continue;
                }
                const auto first = column * count / width;
                const auto last = std::max(first + 1, (column + 1) * count / width);
                unsigned mask = 0;
                for (auto i = first; i < last; ++i) mask |= slots[i];
                const bool busy = mask & (1u << index);
                row += color ? (busy ? "█" : "░") : (busy ? "#" : ".");
            }
            return row;
        }
    };

    constexpr auto playback_duration = 3s;

    // Sample the state just before each transition, including time already
    // spent in active stages. Halving the sample rate preserves the exact
    // times of retained frames and bounds storage independently of input size.
    struct recording {
        static constexpr int capacity = 256;
        std::vector<timeline> frames;
        nanoseconds step = 100ns;

        recording() { frames.reserve(capacity); }

        void capture(const timeline& current, nanoseconds now) {
            if (current.checking) return;
            while (step * capacity < now) {
                const auto retained = (frames.size() + 1) / 2;
                for (std::size_t i = 1; i < retained; ++i) frames[i] = frames[2 * i];
                frames.resize(retained);
                step *= 2;
            }
            while (step * static_cast<int>(frames.size()) < now) {
                const auto at = step * static_cast<int>(frames.size());
                frames.emplace_back(current).advance(at);
            }
        }
    };

    // Read a single key without requiring Enter. Never read a redirected
    // input stream or change the terminal while running in the background.
    class skip_key {
#ifndef _WIN32
        termios original{};
#endif
    public:
        bool enabled = false;

        skip_key() {
#ifdef _WIN32
            DWORD mode{};
            enabled = GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode);
#else
            if (tcgetpgrp(STDIN_FILENO) != getpgrp() || tcgetattr(STDIN_FILENO, &original) != 0) return;
            auto keys = original;
            keys.c_lflag &= ~(ICANON | ECHO | ISIG);
            keys.c_cc[VMIN] = 0;
            keys.c_cc[VTIME] = 0;
            enabled = tcsetattr(STDIN_FILENO, TCSANOW, &keys) == 0;
#endif
        }

        skip_key(const skip_key&) = delete;
        skip_key& operator=(const skip_key&) = delete;
        ~skip_key() {
#ifndef _WIN32
            if (!enabled) return;
            tcsetattr(STDIN_FILENO, TCSANOW, &original);
#ifdef __APPLE__
            // Restoring canonical mode sets PENDIN on Darwin. Let the tty
            // process pending input without reading or discarding it.
            int available = 0;
            ioctl(STDIN_FILENO, FIONREAD, &available);
#endif
#endif
        }

        bool pressed() const {
            if (!enabled) return false;
#ifdef _WIN32
            if (!_kbhit()) return false;
            const auto key = _getch();
            if (key == 0 || key == 0xe0) _getch();
            return true;
#else
            char key;
            return read(STDIN_FILENO, &key, 1) == 1;
#endif
        }
    };

    std::string time_label(nanoseconds t) {
        if (t == 0ns) return "0 ms";
        if (t < 1us) return std::format("{} ns", t.count());
        if (t < 1ms) return std::format("{:.1f} us", duration<double, std::micro>(t).count());
        if (t < 1s) return std::format("{:.2f} ms", duration<double, std::milli>(t).count());
        return std::format("{:.2f} s", duration<double>(t).count());
    }

    constexpr std::array names{ "Lexing", "Parsing", "Binding" };
    constexpr std::array units{ "byte", "token", "member" };

    std::string count_label(std::size_t count, std::string_view unit) {
        return std::format("{} {}{}", count, unit, count == 1 ? "" : "s");
    }

    std::string rate(const activity& a, unsigned index) {
        if (a.busy == 0ns || !a.completed) return "-";
        const double speed = a.completed / duration<double>(a.busy).count();
        if (!index) return std::format("{:.2f} MiB/s", speed / (1024 * 1024));
        if (speed >= 1e6) return std::format("{:.2f}M {}s/s", speed / 1e6, units[index]);
        if (speed >= 1e3) return std::format("{:.2f}k {}s/s", speed / 1e3, units[index]);
        return std::format("{:.1f} {}s/s", speed, units[index]);
    }

    struct playback_view {
        const timeline& total;
        bool skippable;
    };

    std::string render(const timeline& data, std::size_t files, std::size_t bytes, bool final, bool color, const playback_view* replay) {
        const auto* reset = color ? "\033[0m" : "";
        auto paint = [&](unsigned i) { return color ? std::array{ "\033[36m", "\033[35m", "\033[32m", "\033[33m" }[i] : ""; };
        std::string out;
        if (replay) {
            const double scale = duration<double>(playback_duration) / replay->total.elapsed;
            const auto speed = scale >= 1 ? std::format("{:.1f}x slower", scale) : std::format("{:.1f}x faster", 1 / scale);
            out = std::format("Replay | {} | {} / {}{}\n", speed, time_label(data.elapsed), time_label(replay->total.elapsed), replay->skippable ? " | Any key skips" : "");
        } else {
            const auto status = final ? "Front end" : data.checking ? "Checking" : "Pipeline";
            out = std::format("Mamba | {} | {} | {} / {} bytes | {}\n", status, count_label(files, "file"), data.stages[0].completed, bytes, time_label(data.elapsed + data.checks));
        }
        auto row = [&](auto label, bool arrows = false) {
            for (unsigned i = 0; i < names.size(); ++i) {
                if (i) out += arrows ? " -> " : "    ";
                out += std::format("{}| {:^19} |{}", paint(i), label(i), reset);
            }
            out += '\n';
        };
        constexpr auto border = "+---------------------+    +---------------------+    +---------------------+\n";
        out += border;
        row([](unsigned i) { return names[i]; }, true);
        row([&](unsigned i) { return count_label(data.stages[i].completed, units[i]); });
        row([&](unsigned i) { return rate(data.stages[i], i); });
        row([&](unsigned i) {
            const auto& a = data.stages[i];
            return final || data.checking ? count_label(a.peak, "peak worker") : count_label(a.workers, "active worker");
        });
        row([&](unsigned i) {
            const auto& a = data.stages[i];
            if (replay && !replay->total.stages[i].completed) return std::string("no work");
            const double ratio = replay ? double(a.completed) / replay->total.stages[i].completed : double(a.busy.count()) / std::max(data.elapsed, 1ns).count();
            const auto filled = static_cast<unsigned>(ratio * 9 + 0.5);
            const auto percent = replay ? std::floor(100 * ratio) : std::round(100 * ratio);
            return std::format("{}{} {:3.0f}% {}", std::string(filled, '='), std::string(9 - filled, '.'), percent, replay ? "done" : "busy");
        });
        out += border;
        for (unsigned i = 0; i < 4; ++i) {
            const auto label = i == 3 ? "All 3" : names[i];
            const auto busy = i == 3 ? data.triple : data.stages[i].busy;
            const auto& axis = replay ? replay->total : data;
            out += std::format("{:<8} {}{}{}  {:>10}\n", label, paint(i), axis.trace(i, color, data.elapsed), reset, time_label(busy));
        }
        if (replay) {
            out += std::format("Mamba | {} | Front end {} | Checks {}\n", count_label(files, "file"), time_label(replay->total.elapsed + replay->total.checks), time_label(replay->total.checks));
        } else {
            out += std::format("2+ stages {} | Pipeline {} | Checks {} | {} deferred\n", time_label(data.overlap), time_label(data.elapsed), time_label(data.checks), data.deferred);
        }
        return out;
    }

    class display final : public mamba::pipeline_observer {
        std::size_t files;
        std::size_t bytes = 0;
        std::mutex mutex;
        timeline history;
        std::optional<recording> replay;
        timer::time_point start;
        bool displayed = false;
        bool color = false;
        std::condition_variable_any wake;
        std::jthread printer;

        void draw(const timeline& data, bool final, const playback_view* view = nullptr) {
            auto frame = render(data, files, bytes, final, color, view);
            if (displayed) frame.insert(0, std::format("\033[{}F", std::ranges::count(frame, '\n')));
            if (displayed || !final) {
                for (auto pos = frame.find('\n'); pos != std::string::npos; pos = frame.find('\n', pos + 4))
                    frame.insert(pos, "\033[K");
            }
            boost::nowide::cerr << frame << std::flush;
            displayed = true;
        }

        void play() {
            if (replay->frames.empty() || history.elapsed <= 0ns || !can_redraw()) return;
            const skip_key key;
            const playback_view view{ history, key.enabled };
            const auto begin = timer::now();
            constexpr int ticks = 90;
            for (int i = 0; i < ticks; ++i) {
                if (key.pressed() || !can_redraw()) break;
                const auto position = history.elapsed * i / ticks;
                draw(replay->frames[position / replay->step], false, &view);
                const auto deadline = begin + duration_cast<timer::duration>(playback_duration) * (i + 1) / ticks;
                std::this_thread::sleep_until(deadline);
            }
        }

        void refresh(std::stop_token stop) {
            std::unique_lock lock(mutex);
            while (!stop.stop_requested()) {
                wake.wait_for(lock, stop, 80ms, [] { return false; });
                if (stop.stop_requested()) break;
                auto snapshot = history;
                snapshot.advance(duration_cast<nanoseconds>(timer::now() - start));
                lock.unlock();
                if (!can_redraw()) {
                    displayed = false;
                    return;
                }
                draw(snapshot, false);
                lock.lock();
            }
        }

    public:
        display(std::span<const std::string_view> sources, progress_mode mode) : files(sources.size()) {
            for (const auto source : sources) bytes += source.size();
            start = timer::now();
            if (can_redraw()) {
                const auto* plain = std::getenv("NO_COLOR");
                color = !plain || !*plain;
                if (mode == progress_mode::replay) replay.emplace();
                else printer = std::jthread([this](std::stop_token stop) { refresh(stop); });
            }
        }

        void transition(stage from, stage to, std::size_t completed) override {
            std::lock_guard lock(mutex);
            const auto now = duration_cast<nanoseconds>(timer::now() - start);
            if (replay) replay->capture(history, now);
            history.advance(now);
            if (from != stage::idle) {
                auto& a = history.stages[static_cast<unsigned>(from)];
                --a.workers;
                a.completed += completed;
                if (from == stage::binding && to == stage::idle) history.checking = true;
                if (from == stage::binding && to == stage::binding) history.deferred += completed;
            }
            if (to != stage::idle) {
                auto& a = history.stages[static_cast<unsigned>(to)];
                ++a.workers;
                a.peak = std::max(a.peak, a.workers);
            }
        }

        void finish() {
            const auto end = timer::now();
            if (printer.joinable()) {
                printer.request_stop();
                printer.join();
            }
            history.advance(duration_cast<nanoseconds>(end - start));
            if (replay) play();
            if (displayed && !can_redraw()) displayed = false;
            draw(history, true);
        }
    };
}

mamba::compilation_context analyze_with_progress(std::span<const std::string_view> sources, const mamba::language_pack& language,
                                                 progress_mode mode, build_progress& build, const mamba::c_header_calls& c_calls, std::span<const std::string> modules, bool propagate_allocation_failure) {
    if (mode != progress_mode::live && mode != progress_mode::replay)
        return mamba::analyze_sources(sources, { .progress = build.frontend() }, language, c_calls, modules, propagate_allocation_failure);
    display progress(sources, mode);
    auto result = mamba::analyze_sources(sources, { .progress = &progress }, language, c_calls, modules, propagate_allocation_failure);
    progress.finish();
    return result;
}

namespace {
    // Keep the tail of long paths. Count non-ASCII bytes conservatively and
    // never let a file name introduce terminal commands or a second line.
    std::string task_label(std::string_view label, std::size_t limit) {
        std::string result;
        if (label.size() > limit) {
            result = "...";
            label.remove_prefix(label.size() - limit + 3);
            while (!label.empty() && (label.front() & 0xc0) == 0x80) label.remove_prefix(1);
        }
        for (unsigned char c : label) result += c < 32 || c == 127 ? '?' : static_cast<char>(c);
        return result;
    }
}

struct build_progress::state final : mamba::pipeline_observer, mamba::llvm_observer {
    struct job {
        std::size_t file;
        stage current;
        std::string function;
    };
    struct partition_job {
        std::string action, function;
    };
    jvav::build_display terminal;
    bool check_only;
    bool external_link;
    int lines = 0;
    int percent = 0;
    std::string status, task, stage_path, current_function;
    timer::time_point stage_start{};
    bool generating_ir = false;
    std::vector<std::string> paths;
    bool pipeline = false;
    std::size_t bytes = 0, scanned = 0, parsed = 0, bound = 0, generated = 0;
    std::vector<bool> deferred;
    std::map<unsigned, partition_job> partition_tasks;
    unsigned partition_count = 0, partitions_done = 0;
    std::map<std::thread::id, job> jobs;
    std::mutex mutex;
    std::condition_variable_any wake;
    std::jthread printer;

    explicit state(bool check) : check_only(check) {
        const auto* link = std::getenv("MAMBA_EXTERNAL_LINK");
        external_link = link && std::string_view(link) == "1";
    }

    void clear(bool size_known = false) {
        if (!lines) return;
        const auto width = terminal.columns;
        if (!size_known && (!terminal.resize() || terminal.columns != width || lines >= terminal.rows)) {
            lines = 0;
            return;
        }
        std::string erase;
        for (int i = 0; i < lines; ++i) erase += "\033[1F\033[2K";
        boost::nowide::cerr << erase << std::flush;
        lines = 0;
    }

    static int completion(std::size_t done, std::size_t total) {
        return total ? static_cast<int>(100.0 * std::min(done, total) / total) : 100;
    }

    // Use the same task paths for a stage and its children throughout a redraw.
    std::string stage_row(std::string_view path, std::optional<int> value, std::string_view detail = {}) const {
        const int width = terminal.columns >= 64 ? 20 : 10;
        const int indent = terminal.columns >= 48 ? 22 : 19;
        std::string row = std::format("> {:<{}} ", path, indent);
        const auto remaining = terminal.columns - indent - 3 - width - 2;
        if (value) {
            row += terminal.bar(*value, width);
            row += std::format(" {:3}%", *value);
        } else {
            row += terminal.activity(width);
        }
        if (!detail.empty() && static_cast<int>(detail.size()) + (value ? 7 : 2) < remaining)
            row += std::format("  {}", detail);
        return row + '\n';
    }

    // A worker can move between parsing and binding. Group its current file
    // below just one stage and share limited rows across the active stages.
    void draw_pipeline(std::string& frame, int rows) const {
        constexpr std::array paths_by_stage{":frontend:lexing", ":frontend:parsing", ":frontend:binding"};
        const std::array values{completion(scanned, bytes), completion(parsed, bytes), completion(bound, paths.size())};
        if (rows < 3) {
            for (unsigned i = 0; i < names.size(); ++i)
                frame += std::format("{}{}{:3}% ", names[i][0], terminal.bar(values[i], 4), values[i]);
            frame += '\n';
            if (rows > 1) frame += "    > " + task_label(task, terminal.columns - 8) + '\n';
            return;
        }

        std::array<std::vector<std::size_t>, 3> files;
        for (const auto& [id, work] : jobs) {
            if (work.current != stage::idle) files[static_cast<unsigned>(work.current)].push_back(work.file);
        }
        const auto capacity = static_cast<std::size_t>(std::min(6, rows - 3));
        const auto visible = jobs.size() > capacity && capacity > 1 ? capacity - 1 : capacity;
        std::array<std::size_t, 3> show{};
        for (std::size_t depth = 0, n = 0; depth < visible && n < visible; ++depth) {
            for (unsigned i = 0; i < files.size() && n < visible; ++i) {
                if (depth >= files[i].size()) continue;
                ++show[i];
                ++n;
            }
        }
        for (unsigned i = 0; i < files.size(); ++i) {
            std::string detail;
            if (!files[i].empty()) detail = std::format("{} active", files[i].size());
            if (i == static_cast<unsigned>(stage::binding) && (detail.empty() || terminal.columns >= 84)) {
                if (!detail.empty()) detail += "  ";
                detail += std::format("{}/{} files", bound, paths.size());
            }
            frame += stage_row(paths_by_stage[i], values[i], detail);
            for (std::size_t j = 0; j < show[i]; ++j)
                frame += "    > " + task_label(paths[files[i][j]], terminal.columns - 8) + '\n';
        }
        if (jobs.size() > visible && capacity > 1) frame += std::format("  ({} more active tasks)\n", jobs.size() - visible);
        if (jobs.empty() && capacity) {
            if (capacity > 1) frame += stage_row(stage_path, std::nullopt);
            frame += "    > " + task_label(task, terminal.columns - 8) + '\n';
        }
    }

    // Keep the pass name visible even with long instantiated function names.
    static std::string operation(std::string_view action, std::string_view function, std::size_t available) {
        auto label = task_label(action, available);
        if (!function.empty() && action.size() + 5 <= available)
            label += "  " + task_label(function, available - action.size() - 2);
        return label;
    }

    void draw_stage(std::string& frame, int rows) const {
        if (partition_count && partitions_done < partition_count) {
            frame += stage_row(stage_path, completion(partitions_done, partition_count), std::format("{}/{} partitions", partitions_done, partition_count));
        } else if (generating_ir) {
            frame += stage_row(stage_path, completion(generated, paths.size()), std::format("{}/{} files", generated, paths.size()));
        } else {
            const auto elapsed = duration_cast<milliseconds>(timer::now() - stage_start).count();
            frame += stage_row(stage_path, std::nullopt, std::format("[{}.{}s]", elapsed / 1000, elapsed / 100 % 10));
        }
        if (rows <= 1) return;
        const auto limit = static_cast<std::size_t>(terminal.columns - 8);
        const auto capacity = static_cast<std::size_t>(std::min(6, rows - 1));
        const auto total = jobs.size() + partition_tasks.size();
        const auto visible = total > capacity && capacity > 1 ? capacity - 1 : capacity;
        std::size_t shown = 0;
        for (const auto& [number, work] : partition_tasks) {
            if (shown == visible) break;
            const auto label = std::format(":part{}  ", number);
            const auto width = terminal.columns >= 64 ? 10 : 6;
            const auto available = limit - label.size() - width - 4;
            frame += "    > " + label + terminal.activity(width) + "  " + operation(work.action, work.function, available) + '\n';
            ++shown;
        }
        for (const auto& [id, work] : jobs) {
            if (shown == visible) break;
            auto name = work.file < paths.size() ? paths[work.file] : "<generated>";
            if (!work.function.empty()) name += ":" + work.function;
            frame += "    > " + task_label(name, limit) + '\n';
            ++shown;
        }
        if (shown < total && capacity > 1) frame += std::format("    ({} more active tasks)\n", total - shown);
        if (!total) frame += "    > " + operation(task, current_function, limit) + '\n';
    }

    void draw() {
        if (status.empty() || !terminal.ready()) return;
        const auto old_width = terminal.columns;
        if (!terminal.resize() || old_width != terminal.columns || lines >= terminal.rows) {
            // A resize can reflow previously drawn lines. Never move into scrollback.
            lines = 0;
            return;
        }
        auto frame = terminal.header(percent, status) + '\n';
        const int rows = terminal.rows - 2;
        if (pipeline) draw_pipeline(frame, rows);
        else draw_stage(frame, rows);
        clear(true);
        lines = static_cast<int>(std::ranges::count(frame, '\n'));
        boost::nowide::cerr << frame << std::flush;
    }

    void refresh(std::stop_token stop) {
        std::unique_lock lock(mutex);
        while (!stop.stop_requested()) {
            wake.wait_for(lock, stop, 80ms, [] { return false; });
            if (!stop.stop_requested()) draw();
        }
    }

    // Milestones estimate the remaining stages. Rebinding or retrying a
    // lowering must not send the bar backwards. Only finish can publish 100%.
    void phase(int point, std::string_view label, std::string_view detail, std::string_view path = {}, unsigned partitions = 0) {
        std::lock_guard lock(mutex);
        // A rejected lowering may restart serially after some workers finished.
        partition_tasks.clear();
        partition_count = partitions;
        partitions_done = 0;
        percent = std::max(percent, check_only && point <= 50 ? point * 95 / 50 : point);
        status = label;
        task = detail;
        current_function.clear();
        stage_start = timer::now();
        stage_path = path;
        if (stage_path.empty()) {
            stage_path = ":build:";
            for (unsigned char ch : label) stage_path += static_cast<char>(std::tolower(ch));
        }
        generating_ir = path == ":llvm:ir";
        if (generating_ir) generated = 0;
        if (terminal.plain) boost::nowide::cerr << terminal.header(percent, status) << " " << task_label(task, 160) << '\n';
    }

    void external(int point, std::string_view label, std::string_view detail) {
        phase(point, label, detail);
        std::lock_guard lock(mutex);
        clear();
        status.clear();
    }

    void begin_file(stage next, std::size_t file) override {
        if (terminal.plain) return;
        std::lock_guard lock(mutex);
        jobs[std::this_thread::get_id()] = {file, next, {}};
    }

    void advance_pipeline() {
        // The lexer and parser work on overlapping chunks. Neither alone
        // should exhaust the entire interval before declaration indexing.
        const int fraction = (completion(scanned, bytes) + completion(parsed, bytes)) / 2;
        percent = std::max(percent, (check_only ? 19 : 10) + (check_only ? 28 : 15) * fraction / 100);
    }

    void parsed_chunk(std::size_t file, std::size_t, std::size_t size, bool last) override {
        if (terminal.plain) return;
        std::lock_guard lock(mutex);
        parsed += size;
        if (last && !deferred[file]) ++bound;
        jobs.erase(std::this_thread::get_id());
        advance_pipeline();
    }

    void transition(stage from, stage to, std::size_t completed) override {
        if (terminal.plain) return;
        std::lock_guard lock(mutex);
        const auto id = std::this_thread::get_id();
        if (from == stage::lexing) {
            scanned += completed;
            advance_pipeline();
        }
        if (from == stage::binding && to == stage::idle) pipeline = false;
        if (from == stage::binding && to == stage::binding) {
            // bind_sources reports one batch of deferred members per file.
            ++bound;
            return;
        }
        if (to == stage::idle) jobs.erase(id);
        else if (auto it = jobs.find(id); it != jobs.end()) {
            if (from == stage::binding && to == stage::parsing && !completed) deferred[it->second.file] = true;
            it->second.current = to;
        }
    }

    void analyzing(mamba::analysis_step step) override {
        using enum mamba::analysis_step;
        switch (step) {
            case declarations: return phase(26, "BINDING", "Indexing declarations", ":analysis:declarations");
            case types: return phase(28, "BINDING", "Resolving types and concepts", ":analysis:types");
            case symbols: return phase(30, "BINDING", "Publishing symbols", ":analysis:symbols");
            case templates: return phase(33, "BINDING", "Resolving calls and template instances", ":analysis:templates");
            case closures: return phase(36, "ANALYZING", "Checking imports, closures and construction", ":analysis:closures");
            case lifetimes: return phase(38, "ANALYZING", "Binding lifetimes", ":analysis:lifetimes");
            case inlining: return phase(40, "ANALYZING", "Planning inlining and analyzing captures", ":analysis:inlining");
            case exceptions: return phase(42, "ANALYZING", "Inferring exceptions and checking lifetime paths", ":analysis:exceptions");
            case allocations: return phase(44, "ANALYZING", "Analyzing allocations", ":analysis:allocations");
            case loops: return phase(45, "ANALYZING", "Specializing loops", ":analysis:loops");
            case purity: return phase(46, "ANALYZING", "Checking purity and constant-time contracts", ":analysis:purity");
            case constants: return phase(48, "ANALYZING", "Evaluating constants", ":analysis:constants");
            case diagnostics: return phase(49, "CHECKING", "Finalizing declarations and diagnostics", ":analysis:diagnostics");
        }
    }

    void generating(mamba::llvm_stage step) override {
        using enum mamba::llvm_stage;
        switch (step) {
            case lowering: return phase(51, "LOWERING", "Lowering closures and preparing target", ":llvm:lowering");
            case emitting: return phase(54, "CODEGEN", "Generating and merging LLVM IR", ":llvm:ir");
            case runtime: return phase(68, "CODEGEN", "Integrating native runtime and lowering ABI", ":llvm:runtime");
            case optimizing: return phase(71, "OPTIMIZING", "Preparing LLVM module", ":llvm:prepare");
            case module_passes: return phase(74, "OPTIMIZING", "LLVM module optimization passes", ":llvm:optimize");
            case executable_passes: return phase(81, "OPTIMIZING", "Optimizing executable entry and reachable code", ":llvm:wholeProgram");
            case object: return phase(86, "ASSEMBLING", "Emitting native object code", ":llvm:emit");
            case foreign: return external(93, "COMPILING", "Compiling foreign sources");
            case foreign_link: return external(96, "LINKING", "Linking mixed executable");
            case linking: return phase(96, "LINKING", "Linking native executable", ":llvm:linking");
            case streaming: return external(98, "WRITING", "Writing to standard output");
            case writing: return phase(external_link ? 93 : 98, "WRITING", "Writing compiler output", ":llvm:writing");
        }
    }

    void optimizing_partitions(unsigned count) override {
        phase(74, "OPTIMIZING", std::format("Optimizing LLVM IR in {} parallel partitions", count), ":llvm:optimize", count);
    }

    void partitions(unsigned count) override {
        phase(86, "ASSEMBLING", std::format("Optimizing and emitting native code in {} parallel partitions", count), ":llvm:emit", count);
    }

    void native_partitions(unsigned count) override {
        phase(74, "OPTIMIZING", std::format("Optimizing {} persistent parallel partitions", count), ":llvm:prelink", count);
    }

    void thin_partitions(unsigned count) override {
        phase(86, "ASSEMBLING", std::format("Building the ThinLTO index for {} parallel partitions", count), ":llvm:thinLTO", count);
    }

    void partition_work(unsigned number, std::string_view action, std::string_view function) override {
        if (terminal.plain) return;
        std::lock_guard lock(mutex);
        auto& work = partition_tasks[number];
        work.action = action;
        work.function = function;
    }

    void finish_partition(unsigned number, int start, int span, std::string_view action) {
        std::lock_guard lock(mutex);
        partition_tasks.erase(number);
        ++partitions_done;
        percent = std::max(percent, start + static_cast<int>(span * partitions_done / partition_count));
        task = std::format("{} {}/{} LLVM partitions", action, partitions_done, partition_count);
        if (terminal.plain) boost::nowide::cerr << terminal.header(percent, status) << " " << task << '\n';
        if (partitions_done == partition_count) {
            stage_start = timer::now();
            if (stage_path == ":llvm:prelink") {
                stage_path = ":llvm:index";
                task = "Collecting module summaries";
            } else if (stage_path == ":llvm:optimize") {
                stage_path = ":llvm:merge";
                task = "Merging optimized IR";
            } else {
                stage_path = ":llvm:collect";
                task = "Collecting native objects";
            }
        }
    }

    void partition_optimized(unsigned number) override { finish_partition(number, 74, 6, "Optimized"); }
    void partition_emitted(unsigned number) override { finish_partition(number, 86, 9, "Emitted"); }

    bool track_passes() const override { return !terminal.plain; }

    void optimization_pass(std::string_view pass, std::string_view function) override {
        std::lock_guard lock(mutex);
        task = pass;
        current_function = function;
    }

    void emitting(std::size_t file, std::string_view function) override {
        if (terminal.plain) return;
        std::lock_guard lock(mutex);
        auto& work = jobs[std::this_thread::get_id()];
        work.file = file;
        work.current = stage::idle;
        work.function = function;
    }

    void emitted(std::size_t) override {
        if (terminal.plain) return;
        std::lock_guard lock(mutex);
        jobs.erase(std::this_thread::get_id());
        ++generated;
        if (!paths.empty()) percent = std::max(percent, 54 + static_cast<int>(13 * std::min(generated, paths.size()) / paths.size()));
    }
};

build_progress::build_progress(progress_mode mode, bool check_only) {
    if (mode != progress_mode::compact && mode != progress_mode::plain) return;
    auto data = std::make_unique<state>(check_only);
    data->terminal.plain = mode == progress_mode::plain;
    if (!data->terminal.plain) {
        if (!data->terminal.resize()) return;
        try {
            data->printer = std::jthread([ptr = data.get()](std::stop_token stop) { ptr->refresh(stop); });
        } catch (const std::system_error&) {
            // A display worker is optional even when thread resources are exhausted.
            return;
        }
    }
    active = std::move(data);
}

build_progress::~build_progress() {
    if (active) finish(false);
}

void build_progress::phase(int percent, std::string_view status, std::string_view task) {
    if (active) active->phase(percent, status, task);
}

void build_progress::external(int percent, std::string_view status, std::string_view task) {
    if (active) active->external(percent, status, task);
}

void build_progress::pause() {
    if (!active) return;
    std::lock_guard lock(active->mutex);
    active->status.clear();
    active->clear();
}

void build_progress::sources(std::span<const std::string_view> sources, std::vector<std::string> paths) {
    if (!active) return;
    {
        std::lock_guard lock(active->mutex);
        active->paths = std::move(paths);
        active->pipeline = true;
        active->deferred.assign(sources.size(), false);
        active->bytes = active->scanned = active->parsed = active->bound = active->generated = 0;
        for (auto source : sources) active->bytes += source.size();
    }
    phase(10, "COMPILING", "Lexing, parsing and binding sources");
}

mamba::pipeline_observer* build_progress::frontend() { return active.get(); }
mamba::llvm_observer* build_progress::backend() { return active.get(); }

void build_progress::finish(bool success) {
    auto data = std::move(active);
    if (!data) return;
    if (data->printer.joinable()) {
        data->printer.request_stop();
        data->printer.join();
    }
    data->clear();
    if (success && data->external_link) return;
    const auto label = !success ? "FAILED" : data->check_only ? "CHECKED" : "BUILT";
    data->terminal.report(success ? 100 : data->percent, label);
}
