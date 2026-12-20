#include "crash_debugger.h"
#include <messages.h>

#include <llvm/ADT/StringRef.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/raw_ostream.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace mamba {
    namespace {
        namespace fs = std::filesystem;

        // Only generated relative names enter debugger commands. Pass user
        // filenames and program arguments as separate process arguments.
        struct capture {
            fs::path directory;
            fs::path script;

            explicit capture(bool report) {
                if (report) return;
                std::random_device random;
                do {
                    directory = "jvav-crash-" + std::to_string(random());
                } while (!fs::create_directory(directory));
#ifndef _WIN32
                fs::permissions(directory, fs::perms::owner_all);
#endif
            }

            ~capture() {
                std::error_code ignored;
                if (!script.empty()) fs::remove(script, ignored);
                if (!directory.empty()) fs::remove(directory, ignored); // Only if empty.
            }
        };

        std::string input(const char* path, const language_pack& language) {
            if (!fs::is_regular_file(path)) throw std::invalid_argument(language(msg::crash_input, path));
            return fs::absolute(path).string();
        }

#if defined(_WIN32)
        constexpr auto debugger = "cdb";
        constexpr auto filename = "memory.dmp";

        void commands(std::vector<std::string>& args, const std::string& exe, const std::string& dump, capture& output) {
            args.emplace_back("-sins");
            if (output.directory.empty()) {
                const auto folder = fs::path(exe).parent_path().string();
                args.insert(args.end(), { "-i", folder, "-y", folder, "-z", dump, "-c", "~* k; ~* r; .ecxr; k; r; q" });
                return;
            }
            // '*' covers unnamed exceptions. Named exceptions have separate
            // filters, including the trap used for Jvav fast failures.
            std::string setup = "sxd bpec; ";
            for (auto code : { "*", "av", "ii", "dz", "iov", "sov", "ip", "bpe", "asrt", "dm",
                               "c000008e", "eh", "gp", "isc", "lsq", "sbo", "ch", "c0000374" }) {
                setup += "sxd -c2 \"~* k; ~* r; .dump /mA " + dump + "; q\" " + code + "; ";
            }
            args.insert(args.end(), { "-G", "-c", setup + "gh", exe });
        }
#elif defined(__APPLE__)
        constexpr auto debugger = "lldb";
        constexpr auto filename = "memory.core";

        void commands(std::vector<std::string>& args, const std::string& exe, const std::string& dump, capture& output) {
            const bool report = output.directory.empty();
            args.insert(args.end(), { "--no-lldbinit", "--batch" });
            if (report) args.insert(args.end(), { "--core", dump });
            else args.insert(args.end(), { "-o", "run" });
            const auto action = report ? "-o" : "-k";
            args.insert(args.end(), { action, "thread backtrace all", action,
                "script for t in lldb.process: print('Thread', t.GetThreadID(), *(str(r) for group in "
                "t.GetFrameAtIndex(0).GetRegisters() for r in group), sep='\\n')" });
            if (!report) args.insert(args.end(), { "-k", "process save-core --style full " + dump });
            args.insert(args.end(), { "--", exe });
        }
#elif defined(__linux__)
        constexpr auto debugger = "gdb";
        constexpr auto filename = "memory.core";

        void commands(std::vector<std::string>& args, const std::string& exe, const std::string& dump, capture& output) {
            args.insert(args.end(), { "-nx", "--batch", "-iex", "set auto-load off" });
            constexpr auto stacks = "thread apply all -c bt";
            constexpr auto registers = "thread apply all -c info all-registers";
            if (output.directory.empty()) {
                args.insert(args.end(), { "-ex", stacks, "-ex", registers, "--se", exe, "--core", dump });
                return;
            }
            output.script = output.directory / "capture.gdb";
            std::ofstream script;
            script.exceptions(std::ios::failbit | std::ios::badbit);
            script.open(output.script);
            // A nonzero application exit is not a crash. Ignore ordinary
            // notifications and leave the program's address randomization on.
            script << "set confirm off\nset disable-randomization off\n"
                      "handle all nostop noprint pass\n"
                      "handle SIGSEGV SIGILL SIGBUS SIGFPE SIGABRT SIGSYS stop print pass\n"
                      "run\nif $_isvoid($_exitcode) && $_isvoid($_exitsignal)\n"
                   << stacks << '\n' << registers << "\ngenerate-core-file " << dump << "\nend\n";
            script.close();
            args.insert(args.end(), { "--return-child-result", "-x", output.script.string(), "--args", exe });
        }
#endif
    }

    int crash_debugger(bool report, std::span<char* const> arguments, const language_pack& language) {
        if (arguments.empty() || (report && arguments.size() != 2))
            throw std::invalid_argument(language(msg::crash_usage));
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
        const auto exe = input(arguments.front(), language);
        const auto driver = llvm::sys::findProgramByName(debugger);
        if (!driver) throw std::runtime_error(language(msg::crash_debugger, debugger));
        capture output(report);
        const auto dump = report ? input(arguments[1], language) : (output.directory / filename).string();
        std::vector<std::string> command{ *driver };
        commands(command, exe, dump, output);
        if (!report) command.insert(command.end(), arguments.begin() + 1, arguments.end());
        const std::vector<llvm::StringRef> args(command.begin(), command.end());
        const auto status = llvm::sys::ExecuteAndWait(args.front(), args);
        if (!report && fs::is_regular_file(dump)) {
            llvm::errs() << language(fs::file_size(dump) ? msg::crash_output : msg::crash_incomplete,
                                     fs::absolute(dump).string()) << '\n';
            return EXIT_FAILURE;
        }
        if (status < 0) throw std::runtime_error(language(msg::crash_debugger, debugger));
        return status;
#else
        throw std::invalid_argument(language(msg::crash_dump_option));
#endif
    }
}
