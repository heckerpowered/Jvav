#pragma once

#include <boost/json.hpp>
#include <messages.h>
#include <chrono>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace jvav {
    namespace fs = std::filesystem;
    namespace json = boost::json;
    namespace msg = mamba::msg;
    using strings = std::vector<std::string>;
    using error = std::runtime_error;

    struct usage_error : error {
        using error::error;
    };

    struct arguments {
        std::string command;
        std::map<std::string, std::string, std::less<>> options;
        strings positional;
        strings forwarded;

        bool has(std::string_view key) const { return options.contains(key); }
        std::string get(std::string_view key) const;
        void require_options(std::initializer_list<std::string_view> allowed, std::size_t max_args = 0) const;
        fs::path root() const;
    };

    enum class invocation { subcommand, script };
    arguments parse_arguments(int argc, char** argv, std::initializer_list<std::string_view> values,
                              invocation mode = invocation::subcommand);

    // Each CLI selects its language while parsing, before resolving any projects.
    const mamba::language_pack& command_language();
    strings compiler_command(std::initializer_list<std::string> arguments);

    template<std::size_t Arity, typename... Args>
    decltype(auto) message(mamba::message_id<Arity> id, const Args&... args) {
        return command_language()(id, args...);
    }

    std::string utf8(const fs::path& path);
    fs::path path_from(std::string_view value);
    std::string text(const json::value& value);
    std::string read_file(const fs::path& file);
    void create_file(const fs::path& file, std::string_view data);
    void replace_file(const fs::path& file, std::string_view data);
    fs::path state_directory(const fs::path& root);
    void ensure_directory(const fs::path& directory);

    // Executable caches belong to the user, outside the project and Git checkouts.
    // An empty path disables caching when there is no suitable user directory.
    fs::path script_cache_directory(const fs::path& workspace, bool create);
    fs::path script_cache_entry(const fs::path& cache, const fs::path& package, std::string_view profile);
    std::string script_digest(std::string_view source);
    std::string file_digest(const fs::path& file);
    // Editor snapshots may read the last definitions, never execute a script.
    json::object cached_script_defines(const fs::path& workspace, const fs::path& package, std::string_view profile);
    void clean_script_cache(const fs::path& workspace);

    class temporary_directory {
    public:
        explicit temporary_directory(const fs::path& parent = fs::temp_directory_path());
        ~temporary_directory();
        temporary_directory(const temporary_directory&) = delete;
        temporary_directory& operator=(const temporary_directory&) = delete;
        const fs::path& path() const { return directory; }
    private:
        fs::path directory;
    };

    class workspace_lock {
    public:
        explicit workspace_lock(const fs::path& path);
        ~workspace_lock();
        workspace_lock(const workspace_lock&) = delete;
        workspace_lock& operator=(const workspace_lock&) = delete;
    private:
#ifdef _WIN32
        void* handle;
#else
        int descriptor;
#endif
    };

    struct process_result {
        int code;
        int signal;
        bool timed_out = false;
    };

    fs::path tool_directory();
    fs::path compiler();
    json::object build_executable(const fs::path& root, const fs::path& output, strings command, bool debug, bool editor, std::string_view subsystem = {});
    std::string environment(const char* name);
    // A zero timeout waits indefinitely. On timeout the child has been terminated and reaped.
    process_result launch(const fs::path& executable, const strings& args, const fs::path& cwd, std::chrono::milliseconds timeout = {});
    void invoke(const fs::path& executable, const strings& args, const fs::path& cwd);
    // Capture stdout without invoking a shell. Replace inherited variables with
    // the given prefix in the child only.
    std::string command_output(const fs::path& executable, const strings& args, const fs::path& cwd, std::string_view prefix, const strings& variables);
    json::object compiler_report(const strings& args, const fs::path& cwd, bool report_optimizations = false, bool external_link = false);
    std::string output_flag(std::string_view format);
    constexpr bool managed_output(std::string_view format) {
        return format == "jvm" || format == "msil" || format == "wasm";
    }
}
