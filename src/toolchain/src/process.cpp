#include "toolchain.h"

#include <algorithm>
#include <thread>
#include <boost/asio/io_context.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/readable_pipe.hpp>
#include <boost/nowide/cstdlib.hpp>
#include <boost/process/v2/environment.hpp>
#include <boost/process/v2/ext/exe.hpp>
#include <boost/process/v2/process.hpp>
#include <boost/process/v2/start_dir.hpp>
#include <boost/process/v2/stdio.hpp>
#ifndef _WIN32
#include <sys/wait.h>
#endif

namespace jvav {
    namespace bp = boost::process::v2;
    namespace {
        fs::path executable_path(const fs::path& name) {
            if (name.has_parent_path()) return fs::absolute(name);
            auto result = bp::environment::find_executable(name);
            if (result.empty()) throw error(message(msg::kdj_executable, utf8(name)));
            return fs::absolute(result);
        }

        // These drivers launch tools sequentially. Restore the parent environment
        // before starting the linker or the user's program.
        class report_flag {
            const char* name;
            std::optional<std::string> previous;
        public:
            report_flag(const char* name, bool enable) : name(enable ? name : nullptr) {
                if (!enable) return;
                if (const char* value = boost::nowide::getenv(name)) previous = value;
                if (boost::nowide::setenv(name, "1", 1)) throw error(message(msg::kdj_request_report));
            }
            ~report_flag() {
                if (!name) return;
                if (previous) boost::nowide::setenv(name, previous->c_str(), 1);
                else boost::nowide::unsetenv(name);
            }
        };
    }

    std::string environment(const char* name) {
        const auto value = boost::nowide::getenv(name);
        return value ? value : "";
    }

    fs::path tool_directory() {
        return bp::ext::exe(bp::current_pid()).parent_path();
    }

    fs::path compiler() {
        auto custom = environment("JVAV_COMPILER");
        if (!custom.empty()) return executable_path(path_from(custom));
        const auto bin = tool_directory();
#ifdef _WIN32
        constexpr const char* names[] = { "mamba.exe", "project.exe" };
#else
        constexpr const char* names[] = { "mamba", "project" };
#endif
        for (const auto name : names)
            if (fs::is_regular_file(bin / name)) return bin / name;
        return executable_path("mamba");
    }

    std::string output_flag(std::string_view format) {
        if (format == "driver") return "--driver";
        if (format == "object") return "-c";
        if (format == "llvm") return "--emit-llvm";
        if (format == "jvm") return "--emit-jvm";
        if (format == "msil") return "--emit-msil";
        if (format == "wasm") return "--emit-wasm";
        throw usage_error(message(msg::kdj_emit));
    }

    process_result launch(const fs::path& executable, const strings& args, const fs::path& cwd, std::chrono::milliseconds timeout) {
        using namespace std::chrono;
        boost::asio::io_context context;
        const auto deadline = steady_clock::now() + timeout;
        bp::process child(context, executable_path(executable), args, bp::process_start_dir(cwd));
        if (timeout > milliseconds::zero()) {
            while (child.running()) {
                const auto now = steady_clock::now();
                if (now >= deadline) {
                    child.terminate();
                    return {1, 0, true};
                }
                std::this_thread::sleep_until(std::min(deadline, now + milliseconds(1)));
            }
        }
        const auto code = child.wait();
#ifndef _WIN32
        const auto status = child.native_exit_code();
        if (WIFSIGNALED(status)) return {128 + WTERMSIG(status), WTERMSIG(status)};
#endif
        return {code, 0};
    }

    void invoke(const fs::path& executable, const strings& args, const fs::path& cwd) {
        const auto result = launch(executable, args, cwd);
        if (result.code) throw error(message(msg::kdj_failed, utf8(executable), std::to_string(result.code)));
    }

    static std::pair<int, std::string> capture(const fs::path& binary, const strings& args, const fs::path& cwd, auto&&... settings) {
        boost::asio::io_context context;
        boost::asio::readable_pipe output(context);
        bp::process child(context, binary, args, bp::process_start_dir(cwd), bp::process_stdio{{}, output, {}}, settings...);
        std::string bytes;
        boost::system::error_code ec;
        // A child notification can interrupt a blocking pipe read on Unix.
        // Continue filling the same report without relaunching the compiler.
        do {
            boost::asio::read(output, boost::asio::dynamic_buffer(bytes), ec);
        } while (ec == boost::asio::error::interrupted);
#ifdef _WIN32
        // ReadFile reports a closed child stdout pipe as ERROR_BROKEN_PIPE.
        if (ec == boost::asio::error::broken_pipe) ec.clear();
#endif
        if (ec && ec != boost::asio::error::eof) throw error(message(msg::kdj_read_report, ec.message()));
        return {child.wait(), std::move(bytes)};
    }

    std::string command_output(const fs::path& executable, const strings& args, const fs::path& cwd, std::string_view prefix, const strings& variables) {
        std::vector<bp::environment::key_value_pair> env;
        for (const auto& entry : bp::environment::current()) {
            auto key = entry.key().string();
#ifdef _WIN32
            for (auto& c : key) if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
#endif
            if (!key.starts_with(prefix)) env.emplace_back(entry);
        }
        for (const auto& variable : variables) env.emplace_back(variable);
        auto [status, bytes] = capture(executable_path(executable), args, cwd, bp::process_environment(env));
        if (status) throw error(message(msg::kdj_failed, utf8(executable), std::to_string(status)));
        return bytes;
    }

    json::object compiler_report(const strings& args, const fs::path& cwd, bool report_optimizations, bool external_link) {
        report_flag optimizations("MAMBA_DEBUG_OPTIMIZATIONS", report_optimizations);
        report_flag link_mode("MAMBA_EXTERNAL_LINK", external_link);
#ifdef __APPLE__
        report_flag frameworks("MAMBA_MACHO_FRAMEWORKS", external_link);
#elif defined(__linux__)
        report_flag libraries("MAMBA_ELF_LIBRARIES", external_link);
#endif
        auto [status, bytes] = capture(compiler(), args, cwd);
        if (status) throw error(message(msg::kdj_report_failed));
        if (bytes.empty()) return {};
        return json::parse(bytes).as_object();
    }
}
