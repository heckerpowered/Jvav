#include "clang_tools.h"
#include <messages.h>

#include <boost/asio/io_context.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/readable_pipe.hpp>
#include <boost/process/v2/environment.hpp>
#include <boost/process/v2/process.hpp>
#include <boost/process/v2/stdio.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <filesystem>
#include <sstream>
#include <stdexcept>

namespace mamba {
    namespace fs = std::filesystem;
    namespace bp = boost::process::v2;

    std::string clang_driver(const language_pack& language, bool cpp) {
        const char* executable = std::getenv(cpp ? "MAMBA_CLANGXX" : "MAMBA_CLANG");
        if (!executable || !*executable) {
#ifdef __APPLE__
            // Apple Clang discovers the selected SDK through the developer tools.
            executable = cpp ? "/usr/bin/clang++" : "/usr/bin/clang";
#else
            executable = cpp ? "clang++" : "clang";
#endif
        }
        fs::path path(executable);
        if (!path.has_parent_path()) path = bp::environment::find_executable(path);
        if (!fs::is_regular_file(path)) throw std::runtime_error(language(cpp ? msg::cpp_driver : msg::c_header_driver));
        return fs::absolute(path).string();
    }

    // Never let Clang inherit the LSP transport. Supplying the include directives
    // on stdin also keeps include lookup independent of a temporary directory.
    static std::string invoke_clang(std::vector<std::string> command, clang_query query, const std::string& header, const language_pack& language, std::string_view input, std::string* messages, const std::function<void(std::string_view)>& consume) {
        const bool paths = query == clang_query::include_paths;
        const bool cpp = std::ranges::find(command, "c++") != command.end();
        const auto failure = language(cpp ? msg::cpp_header_error : msg::c_header_failed, header);
        if (paths) command.insert(command.end(), {"-E", "-v"});
        else if (query == clang_query::declarations) command.insert(command.end(), {"-fsyntax-only", "-Xclang", "-ast-dump=json"});
        else if (query == clang_query::macros || query == clang_query::macro_locations)
            command.insert(command.end(), {"-E", query == clang_query::macro_locations ? "-dD" : "-dM"});
        else if (query == clang_query::dependencies) command.insert(command.end(), {"-MM", "-MT", "imports"});
        else if (query == clang_query::host_ir) command.insert(command.end(), {"-S", "-emit-llvm", "-o", "-"});
        else if (query == clang_query::cpp_index)
            command.insert(command.end(), {"-fsyntax-only", "-H", "-fshow-skipped-includes", "-Xclang", "-ast-list"});
        else if (query == clang_query::cpp_expressions)
            command.insert(command.end(), {"-fsyntax-only", "-ferror-limit=0", "-Xclang", "-ast-dump=json",
                                           "-Xclang", "-ast-dump-filter=jvav_cpp_expression_"});
        command.push_back("-");
        boost::asio::io_context context;
        boost::asio::readable_pipe output(context);
        const auto binary = command.front();
        command.erase(command.begin());
        // The verbose search list goes to stderr, whereas the AST and macros go to stdout.
        std::unique_ptr<std::FILE, decltype(&std::fclose)> source(nullptr, &std::fclose);
        if (!input.empty()) {
            source.reset(std::tmpfile());
            if (!source || std::fwrite(input.data(), 1, input.size(), source.get()) != input.size() ||
                std::fseek(source.get(), 0, SEEK_SET) != 0) throw std::runtime_error(failure);
        }
        boost::asio::readable_pipe errors(context);
        using input_binding = decltype(bp::process_stdio::in);
        auto in = source ? input_binding(source.get()) : input_binding(nullptr);
        bp::process child(context, binary, command, paths ? bp::process_stdio{nullptr, nullptr, output}
            : messages ? bp::process_stdio{std::move(in), output, errors} : bp::process_stdio{std::move(in), output, {}});
        std::string bytes;
        boost::system::error_code error;
        if (consume) {
            std::array<char, 64 * 1024> chunk;
            do {
                const auto length = output.read_some(boost::asio::buffer(chunk), error);
                if (length) consume({chunk.data(), length});
            } while (!error || error == boost::asio::error::interrupted);
        } else if (cpp) {
            // An overly broad AST filter can match most of a standard library.
            // Do not block the editor, or wait for a child stuck on a full pipe.
            constexpr std::size_t limit = 48u * 1024 * 1024;
            bool complete = false, diagnostics_complete = !messages;
            if (messages) {
                messages->clear();
                boost::asio::async_read(errors, boost::asio::dynamic_buffer(*messages, limit),
                    [&](boost::system::error_code, std::size_t) { diagnostics_complete = true; });
            }
            boost::asio::async_read(output, boost::asio::dynamic_buffer(bytes, limit),
                [&](boost::system::error_code status, std::size_t) {
                    error = status;
                    complete = true;
                });
            context.run_for(std::chrono::seconds(30));
            const bool full = bytes.size() == limit || (messages && messages->size() == limit);
            if (!complete || !diagnostics_complete || full) {
                const auto code = full ? std::errc::file_too_large : std::errc::timed_out;
                boost::system::error_code ignored;
                output.close(ignored);
                if (messages) errors.close(ignored);
                child.terminate(ignored);
                context.run();
                throw std::system_error(std::make_error_code(code), failure);
            }
        } else {
            do {
                boost::asio::read(output, boost::asio::dynamic_buffer(bytes), error);
            } while (error == boost::asio::error::interrupted);
        }
#ifdef _WIN32
        if (error == boost::asio::error::broken_pipe) error.clear();
#endif
        if (error && error != boost::asio::error::eof)
            throw std::system_error(error, failure);
        // A probe can contain several independent calls. Clang leaves the
        // successful aliases in its AST when a sibling is ill-formed.
        const auto status = child.wait();
        if (status != 0 && !(query == clang_query::cpp_expressions && status == 1)) {
            if (messages) {
                const auto marker = messages->find("error: ");
                if (marker != std::string::npos) {
                    const auto start = messages->rfind('\n', marker) + 1;
                    const auto end = messages->find('\n', marker);
                    throw std::runtime_error(failure + " (" + messages->substr(start, end - start) + ")");
                }
            }
            throw std::runtime_error(failure + " (" + std::to_string(status) + ")");
        }
        return bytes;
    }

    std::string run_clang(std::vector<std::string> command, clang_query query, const std::string& header, const language_pack& language, std::string_view input, std::string* messages) {
        return invoke_clang(std::move(command), query, header, language, input, messages, {});
    }

    void stream_c_declarations(std::vector<std::string> command, const std::string& header, const language_pack& language, const std::function<void(std::string_view)>& consume) {
        invoke_clang(std::move(command), clang_query::declarations, header, language, {}, nullptr, consume);
    }

    std::vector<std::string> clang_include_paths(std::vector<std::string> command, const language_pack& language) {
        std::vector<std::string> paths;
        std::istringstream input(run_clang(std::move(command), clang_query::include_paths, "<stdin>", language));
        bool listing = false;
        for (std::string line; std::getline(input, line);) {
            if (line.ends_with('\r')) line.pop_back();
            if (line == "#include <...> search starts here:") {
                listing = true;
                continue;
            }
            if (!listing) continue;
            if (!line.starts_with(' ')) break;
            if (!line.ends_with(" (framework directory)")) paths.emplace_back(line.substr(line.find_first_not_of(' ')));
        }
        return paths;
    }
} // namespace mamba
