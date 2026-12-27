#include "progress.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <boost/nowide/iostream.hpp>
#include <cstdlib>
#include <format>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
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
                                                 progress_mode mode, const mamba::c_header_calls& c_calls, std::span<const std::string> modules, bool propagate_allocation_failure) {
    if (mode == progress_mode::off) return mamba::analyze_sources(sources, {}, language, c_calls, modules, propagate_allocation_failure);
    display progress(sources, mode);
    auto result = mamba::analyze_sources(sources, { .progress = &progress }, language, c_calls, modules, propagate_allocation_failure);
    progress.finish();
    return result;
}
