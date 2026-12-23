#include "projects.h"

#include <csignal>
#include <cstdint>
#include <boost/nowide/iostream.hpp>

namespace jvav::lakers {
    void report(const fs::path& file, const std::string& status, json::object details) {
        if (file.empty()) return;
        details["version"] = 1;
        details["status"] = status;
        create_file(file, json::serialize(details) + "\n");
    }

    namespace {
        volatile std::sig_atomic_t interrupted = 0;

#ifndef _WIN32
        std::string signal_name(int number) {
            switch (number) {
                case SIGSEGV: return "SIGSEGV";
                case SIGBUS: return "SIGBUS";
                case SIGILL: return "SIGILL";
                case SIGABRT: return "SIGABRT";
                case SIGFPE: return "SIGFPE";
                case SIGTRAP: return "SIGTRAP";
                case SIGKILL: return "SIGKILL";
                case SIGTERM: return "SIGTERM";
                case SIGHUP: return "SIGHUP";
                case SIGPIPE: return "SIGPIPE";
                case SIGQUIT: return "SIGQUIT";
                case SIGUSR1: return "SIGUSR1";
                case SIGUSR2: return "SIGUSR2";
                case SIGALRM: return "SIGALRM";
                default: return std::to_string(number);
            }
        }
#endif
    }

    process_exit classify_exit(process_result result) {
#ifdef _WIN32
        switch (static_cast<std::uint32_t>(result.code)) {
            case 0xC000013A: return {exit_kind::interrupted, {}};
            case 0xC0000005: return {exit_kind::crashed, "0xC0000005"};
            case 0xC000001D: return {exit_kind::crashed, "0xC000001D"};
            case 0xC0000094: return {exit_kind::crashed, "0xC0000094"};
            case 0xC00000FD: return {exit_kind::crashed, "0xC00000FD"};
        }
#else
        switch (result.signal) {
            case 0: break;
            case SIGINT: return {exit_kind::interrupted, {}};
            case SIGSEGV: case SIGBUS: case SIGILL: case SIGABRT: case SIGFPE: case SIGTRAP:
                return {exit_kind::crashed, signal_name(result.signal)};
            default: return {exit_kind::terminated, signal_name(result.signal)};
        }
#endif
        return {exit_kind::exited, {}};
    }

    int run(const fs::path& program, const fs::path& root, const strings& args, const fs::path& report_path) {
        const auto name = utf8(program.filename());
        boost::nowide::cerr << message(msg::lakers_launch, name) << '\n';
        // The terminal delivers Ctrl+C to both processes. Keep Lakers alive to
        // write the report while the child handles the signal normally.
        auto previous = std::signal(SIGINT, [](int) { interrupted = 1; });
        process_result result;
        try {
            result = launch(program, args, root);
        } catch (...) {
            std::signal(SIGINT, previous);
            report(report_path, "launch_failed");
            throw;
        }
        std::signal(SIGINT, previous);
        auto [kind, reason] = classify_exit(result);
#ifdef _WIN32
        const auto code = static_cast<std::uint32_t>(result.code);
        const auto field = "exception";
#else
        const auto code = result.code;
        const auto field = "signal";
#endif
        if (interrupted || kind == exit_kind::interrupted) {
            report(report_path, "interrupted");
            boost::nowide::cerr << message(msg::lakers_interrupted) << '\n';
            return 130;
        }
        if (kind == exit_kind::exited) {
            report(report_path, "exited", {{"exitCode", code}});
            boost::nowide::cerr << message(msg::lakers_exited, name, std::to_string(code)) << '\n';
        } else {
            const bool crashed = kind == exit_kind::crashed;
            report(report_path, crashed ? "crashed" : "terminated", {{field, reason}});
            if (reason == "SIGSEGV") reason = message(msg::lakers_segv);
            boost::nowide::cerr << message(crashed ? msg::lakers_crashed : msg::lakers_terminated, name, reason) << '\n';
        }
        return result.code;
    }
}
