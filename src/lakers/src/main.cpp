#include "projects.h"

#include <boost/nowide/args.hpp>
#include <boost/nowide/iostream.hpp>

namespace {
    using namespace jvav;

    int execute(const arguments& args) {
        const auto& command = args.command;
        if (command == "help") {
            boost::nowide::cout << message(msg::lakers_help) << '\n' << message(msg::kdj_help_language) << '\n';
            return 0;
        }
        if (command == "new" || command == "init") {
            const bool fresh = command == "new";
            args.require_options({"--lib"}, fresh ? 1 : 0);
            if (fresh && args.positional.empty()) throw usage_error(message(msg::lakers_directory));
            auto path = fresh ? args.positional.front() : args.has("--project") ? args.get("--project") : ".";
            auto root = fs::weakly_canonical(fs::absolute(path_from(path)));
            if (!root.has_filename()) root = root.parent_path();
            lakers::create(root, args.has("--lib"), fresh);
            return 0;
        }
        if (command == "clean") {
            args.require_options({});
            lakers::clean(args.root());
            return 0;
        }

        fs::path report;
        if (command == "metadata") {
            args.require_options({"--json", "--target", "--release", "--emit", "--sources-only", "--product"});
            if (!args.has("--json")) throw usage_error(message(msg::kdj_requires_json, command));
        } else if (command == "check") {
            args.require_options({"--locked", "--offline", "--target", "--release", "--product"});
        } else if (command == "build") {
            args.require_options({"--locked", "--offline", "--release", "--emit", "--target", "--launch", "--output-dir", "--no-debug", "--cpu-features", "--product"});
            if (args.has("--launch") && args.has("--target")) throw usage_error(message(msg::lakers_target_launch));
        } else if (command == "test") {
            args.require_options({"--locked", "--offline", "--release", "--list", "--product"}, 1);
        } else if (command == "run") {
            args.require_options({"--locked", "--offline", "--release", "--report", "--product"});
            if (args.has("--report")) {
                report = fs::absolute(path_from(args.get("--report")));
                if (!fs::is_directory(report.parent_path()) || fs::exists(report) || fs::is_symlink(report))
                    throw error(message(msg::lakers_report, utf8(report)));
            }
        } else throw usage_error(message(msg::kdj_unknown_command, command));

        fs::path root, program;
        try {
            root = args.root();
            helicopter::request options;
            options.locked = args.has("--locked");
            options.offline = args.has("--offline");
            options.install_runtimes = command == "build";
            options.read_only = options.allow_missing = command == "metadata";
            options.build = helicopter::build_options::from(args);
            if (args.has("--sources-only")) {
                lakers::list_sources(root, helicopter::locked_sources(root, options.build));
                return 0;
            }
            auto graph = helicopter::restore(root, options);
            if (command == "test") return lakers::test(graph, args);
            const auto* products = graph.root.description.if_contains("products");
            const bool all = (command == "build" || command == "check") && !args.has("--product") &&
                !args.has("--launch") && !args.has("--output-dir") && !args.has("--emit");
            if (all && products && products->as_object().size() > 1) {
                // Build libraries first. Each executable resolves its own transitive source graph.
                for (const auto kind : {"library", "application"}) {
                    for (const auto& [name, type] : products->as_object()) {
                        if (text(type) != kind) continue;
                        if (name == graph.root.name) lakers::build(graph, args);
                        else {
                            options.build.product = std::string(name);
                            lakers::build(helicopter::restore(root, options), args);
                        }
                    }
                }
                return 0;
            }
            program = lakers::build(graph, args);
        } catch (...) {
            lakers::report(report, "build_failed");
            throw;
        }
        if (command == "run") return lakers::run(program, root, args.forwarded, report);
        return 0;
    }
}

int main(int argc, char** argv) try {
    boost::nowide::args utf8_args(argc, argv);
    return execute(jvav::parse_arguments(argc, argv, {"--emit", "--target", "--output-dir", "--report", "--cpu-features", "--product"}));
} catch (const jvav::usage_error& e) {
    boost::nowide::cerr << "lakers: " << jvav::message(jvav::msg::error) << ": " << e.what() << '\n';
    return 2;
} catch (const std::exception& e) {
    boost::nowide::cerr << "lakers: " << jvav::message(jvav::msg::error) << ": " << e.what() << '\n';
    return 1;
}
