#pragma once

#include <boost/nowide/iostream.hpp>
#include <chrono>
#include <cstdlib>
#include <string>
#include <string_view>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace jvav {
    // The compiler and the host linker share a terminal, but run in separate processes.
    struct build_display {
        using clock = std::chrono::steady_clock;
        static constexpr auto delay = std::chrono::milliseconds(200);
        clock::time_point start = clock::now();
        bool plain = false;
        int columns = 0;
        int rows = 0;

        bool resize() {
            const auto* term = std::getenv("TERM");
            if (term && std::string_view(term) == "dumb") return false;
#ifdef _WIN32
            const auto handle = GetStdHandle(STD_ERROR_HANDLE);
            DWORD mode{};
            CONSOLE_SCREEN_BUFFER_INFO info{};
            if (!GetConsoleMode(handle, &mode) || !(mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) ||
                !GetConsoleScreenBufferInfo(handle, &info)) return false;
            columns = info.srWindow.Right - info.srWindow.Left + 1;
            rows = info.srWindow.Bottom - info.srWindow.Top + 1;
#else
            winsize size{};
            if (!isatty(STDERR_FILENO) || ioctl(STDERR_FILENO, TIOCGWINSZ, &size) != 0) return false;
            columns = size.ws_col;
            rows = size.ws_row;
#endif
            return columns >= 40 && rows >= 3;
        }

        bool ready() const {
            return plain || clock::now() - start >= delay;
        }

        // Subprocesses inherit stderr. Leave a complete line before handing
        // them the terminal so diagnostics can never be erased by a redraw.
        void report(int percent, std::string_view status) {
            if (ready() && (plain || resize())) boost::nowide::cerr << header(percent, status) << '\n';
        }

        std::string bar(int percent, int width) const {
            return meter(width, 0, percent * width / 100);
        }

        // A moving segment signals activity without claiming a completion
        // percentage for operations with no known work count.
        std::string activity(int width) const {
            const auto ticks = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - start).count() / 100;
            const int length = width / 4;
            const int positions = width - length + 1;
            return meter(width, static_cast<int>(ticks % positions), length);
        }

        std::string meter(int width, int first, int length) const {
            const auto* no_color = std::getenv("NO_COLOR");
            const bool color = !plain && (!no_color || !*no_color);
            std::string text = "|";
            if (color) text += "\033[32m";
            for (int i = 0; i < width; ++i)
                text += first <= i && i < first + length ? (color ? "█" : "#") : (color ? "·" : ".");
            if (color) text += "\033[0m";
            return text + "|";
        }

        std::string header(int percent, std::string_view status) const {
            const auto ticks = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - start).count() / 100;
            return bar(percent, columns >= 56 ? 20 : 10) + " " + std::to_string(percent) + "% " + std::string(status) + " [" +
                std::to_string(ticks / 10) + "." + std::to_string(ticks % 10) + "s]";
        }
    };
}
