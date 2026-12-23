#include "helicopter.h"

#include <boost/nowide/args.hpp>
#include <boost/nowide/iostream.hpp>

namespace {
    using namespace jvav;
    using namespace jvav::helicopter;

    void show(const resolution& graph, const std::string& why) {
        std::set<std::string> visited;
        auto walk = [&](auto& self, const project& node, const std::string& chain, int depth) -> void {
            auto label = node.name + " " + node.version;
            if (node.checkout) label += " (" + node.checkout->source.url + "@" + node.checkout->commit.substr(0, 12) + ")";
            const auto route = chain.empty() ? label : chain + " -> " + label;
            if (why.empty()) {
                const bool first = visited.insert(node.name).second;
                boost::nowide::cout << std::string(depth * 2, ' ') << label << (first ? "\n" : " (*)\n");
                if (!first) return;
            } else if (node.name == why) {
                boost::nowide::cout << route << '\n';
                return;
            }
            for (const auto& key : node.dependencies) self(self, graph.packages.at(key), route, depth + 1);
        };
        walk(walk, graph.root, {}, 0);
    }

    int execute(const arguments& args) {
        const auto& command = args.command;
        if (command == "help") {
            boost::nowide::cout << message(msg::heli_help) << '\n' << message(msg::kdj_help_language) << '\n';
            return 0;
        }
        request options;
        options.build = build_options::from(args);
        options.offline = args.has("--offline");
        if (command == "add") {
            args.require_options({"--path", "--git", "--rev", "--offline", "--target", "--release", "--emit"});
            if (args.has("--path") == args.has("--git") || (args.has("--rev") && !args.has("--git")))
                throw usage_error(message(msg::heli_path));
            if (args.has("--git")) options.add_git = git_source{args.get("--git"), args.has("--rev") ? args.get("--rev") : "HEAD"};
            else options.add = path_from(args.get("--path"));
        } else if (command == "remove" || command == "why") {
            args.require_options({"--target", "--release", "--emit", "--offline"}, 1);
            if (args.positional.empty()) throw usage_error(message(msg::heli_name_required, command));
            if (command == "remove") options.remove = args.positional.front();
            else options.read_only = true;
        } else if (command == "tree") {
            args.require_options({"--target", "--release", "--emit", "--offline"});
            options.read_only = true;
        } else if (command == "resolve") {
            args.require_options({"--json", "--read-only", "--locked", "--offline", "--target", "--release", "--emit"});
            if (!args.has("--json")) throw usage_error(message(msg::kdj_requires_json, command));
            options.read_only = args.has("--read-only");
            options.allow_missing = options.read_only && !args.has("--locked");
        } else if (command == "install") args.require_options({"--locked", "--offline", "--target", "--release", "--emit"});
        else if (command == "update") args.require_options({"--target", "--release", "--emit"}, 1);
        else throw usage_error(message(msg::kdj_unknown_command, command));

        const auto root = args.root();
        options.locked = args.has("--locked");
        const auto name = args.positional.empty() ? std::string{} : args.positional.front();
        if (command == "update") options.update = name;
        const auto graph = restore(root, options);
        if (command == "resolve") boost::nowide::cout << json::serialize(graph.plan()) << '\n';
        else if (command == "tree" || command == "why") {
            if (command == "why" && !graph.packages.contains(name)) throw error(message(msg::heli_missing, name));
            show(graph, name);
        } else boost::nowide::cerr << message(msg::heli_count, std::to_string(graph.order.size())) << '\n';
        return 0;
    }
}

int main(int argc, char** argv) try {
    boost::nowide::args utf8_args(argc, argv);
    return execute(jvav::parse_arguments(argc, argv, {"--path", "--git", "--rev", "--target", "--emit"}));
} catch (const jvav::usage_error& e) {
    boost::nowide::cerr << "heli: " << jvav::message(jvav::msg::error) << ": " << e.what() << '\n';
    return 2;
} catch (const std::exception& e) {
    boost::nowide::cerr << "heli: " << jvav::message(jvav::msg::error) << ": " << e.what() << '\n';
    return 1;
}
