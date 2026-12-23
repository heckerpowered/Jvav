#include "projects.h"

#include <boost/nowide/iostream.hpp>
#include <chrono>
#include <cstdint>
#include <format>

namespace jvav::lakers {
    namespace {
        using namespace std::chrono;

        struct test_case {
            std::size_t index;
            std::string name;
            std::optional<std::string> ignore;
            milliseconds timeout{};
        };

        std::vector<test_case> select_tests(const json::array& manifest, std::string_view filter) {
            std::vector<test_case> tests;
            for (std::size_t i = 0; i < manifest.size(); ++i) {
                const auto* item = manifest[i].if_object();
                if (!item || !item->contains("name") || !item->at("name").is_string())
                    throw error(message(msg::lakers_test_manifest));
                test_case test{i, text(item->at("name")), {}};
                if (!test.name.contains(filter)) continue;
                if (const auto* reason = item->if_contains("ignore")) {
                    if (!reason->is_string()) throw error(message(msg::lakers_test_manifest));
                    test.ignore = text(*reason);
                }
                if (const auto* limit = item->if_contains("timeout")) {
                    if (!limit->is_int64() || limit->as_int64() <= 0 || limit->as_int64() > INT32_MAX)
                        throw error(message(msg::lakers_test_manifest));
                    test.timeout = milliseconds(limit->as_int64());
                }
                tests.push_back(std::move(test));
            }
            if (tests.empty() && !filter.empty()) throw error(message(msg::lakers_test_filter, std::string(filter)));
            return tests;
        }

        std::string failure(const process_result& result, const process_exit& exit, milliseconds timeout) {
            if (result.timed_out) return message(msg::lakers_test_timeout, std::to_string(timeout.count()));
            if (exit.kind == exit_kind::crashed) return message(msg::lakers_test_crash, exit.reason);
            if (exit.kind == exit_kind::terminated) return exit.reason;
            return message(msg::lakers_test_failure, std::to_string(result.code));
        }
    }

    int run_tests(const fs::path& program, const fs::path& root, const json::array& manifest, const arguments& args) {
        auto& out = boost::nowide::cout;
        const auto tests = select_tests(manifest, args.positional.empty() ? std::string_view{} : args.positional.front());
        if (args.has("--list")) {
            for (const auto& test : tests) out << test.name << '\n';
            return 0;
        }

        out << message(msg::lakers_tests, std::to_string(tests.size())) << '\n';
        std::size_t failed = 0, skipped = 0;
        for (const auto& test : tests) {
            if (test.ignore) {
                ++skipped;
                out << "  SKIP  " << test.name;
                if (!test.ignore->empty()) out << "  " << *test.ignore;
                out << '\n';
                continue;
            }
            out.flush();
            const auto start = steady_clock::now();
            const auto result = launch(program, {std::to_string(test.index)}, root, test.timeout);
            const auto elapsed = duration<double, std::milli>(steady_clock::now() - start);
            const auto exit = classify_exit(result);
            if (exit.kind == exit_kind::interrupted) {
                boost::nowide::cerr << message(msg::lakers_interrupted) << '\n';
                return 130;
            }
            out << (result.code ? "  FAIL  " : "  PASS  ") << test.name << std::format("  {:.2f} ms", elapsed.count());
            if (result.code) {
                ++failed;
                out << "  " << failure(result, exit, test.timeout);
            }
            out << '\n';
        }
        out << message(msg::lakers_test_summary, std::to_string(tests.size() - failed - skipped), std::to_string(failed), std::to_string(skipped)) << '\n';
        return failed ? 1 : 0;
    }
}
