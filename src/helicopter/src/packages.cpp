#include "resolver.h"

#include <regex>
#include <queue>

namespace jvav::helicopter {
    void require_package_name(const std::string& name) {
        static const std::regex pattern("[a-zA-Z][a-zA-Z0-9_-]*");
        if (!std::regex_match(name, pattern)) throw error(message(msg::heli_name, name));
    }

    project load(const fs::path& root, const std::string& emit, const std::string* candidate) {
        project item;
        item.root = root;
        item.script = candidate ? *candidate : read_file(root / "build.jvav");
        auto command = compiler_command({"--describe-project", "--json", "--project"});
        std::optional<temporary_directory> snapshot;
        if (candidate) {
            snapshot.emplace();
            create_file(snapshot->path() / "build.jvav", *candidate);
            command.insert(command.end(), {utf8(snapshot->path()), "--script-only"});
        } else command.push_back(utf8(root));
        if (!emit.empty()) command.push_back(output_flag(emit));
        item.description = compiler_report(command, root);
        if (!candidate && read_file(root / "build.jvav") != item.script)
            throw error(message(msg::heli_script_changed, utf8(root / "build.jvav")));
        const auto& data = item.description;
        if (data.at("version").to_number<int>() != 1 || !data.contains("dependencyPaths") || !data.contains("packageVersion"))
            throw error(message(msg::heli_metadata));
        item.name = text(data.at("name"));
        item.version = text(data.at("packageVersion"));
        static const std::regex version(R"((0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*))");
        if (!std::regex_match(item.version, version)) throw error(message(msg::heli_version, utf8(root)));
        item.paths = json::value_to<strings>(data.at("dependencyPaths"));
        for (const auto& path : item.paths) {
            if (path.empty() || path_from(path).has_root_path()) throw error(message(msg::heli_relative, utf8(root)));
        }
        return item;
    }

    namespace {
        class resolver {
            resolution graph;
            const request& options;
            std::map<fs::path, std::string> active, seen;
            std::map<std::string, std::string> origins;

            void visit(project& owner, const std::string& chain) {
                if (active.size() >= 1024) throw error(message(msg::heli_depth));
                active.emplace(owner.root, chain);
                std::set<std::string> direct;
                for (const auto& relative : owner.paths) {
                    const auto path = fs::weakly_canonical(owner.root / path_from(relative));
                    if (active.contains(path)) throw error(message(msg::heli_cycle, chain, active.at(path)));
                    if (!fs::is_regular_file(path / "build.jvav") || !fs::is_directory(path / "src")) {
                        const auto route = chain + " -> " + relative;
                        if (!options.allow_missing) throw error(message(msg::heli_incomplete, route, utf8(path)));
                        graph.missing.push_back(json::object{{"name", utf8(path.filename())}, {"root", utf8(path)}, {"route", route}});
                        continue;
                    }
                    if (!seen.contains(path)) {
                        auto child = load(path, options.emit);
                        const auto name = child.name;
                        require_package_name(name);
                        const auto route = chain + " -> " + name;
                        if (name == graph.root.name) throw error(message(msg::heli_root_conflict, route, name));
                        if (graph.packages.contains(name))
                            throw error(message(msg::heli_conflict, name, origins.at(name),
                                utf8(graph.packages.at(name).root), route, utf8(path)));
                        origins.emplace(name, route);
                        seen.emplace(path, name);
                        visit(graph.packages.emplace(name, std::move(child)).first->second, route);
                    }
                    const auto& name = seen.at(path);
                    if (!direct.insert(name).second) throw error(message(msg::heli_duplicate, chain, name));
                    owner.dependencies.push_back(name);
                }
                active.erase(owner.root);
            }

            // Select the smallest available package at every step. This also
            // fixes the initialization order of unrelated source packages.
            void order_packages() {
                std::map<std::string, std::size_t> waiting;
                std::map<std::string, strings> parents;
                std::priority_queue<std::string, strings, std::greater<>> ready;
                for (const auto& [name, item] : graph.packages) {
                    waiting[name] = item.dependencies.size();
                    if (!waiting[name]) ready.push(name);
                    for (const auto& dep : item.dependencies) parents[dep].push_back(name);
                }
                while (!ready.empty()) {
                    auto name = ready.top();
                    ready.pop();
                    graph.order.push_back(name);
                    for (const auto& parent : parents[name])
                        if (!--waiting[parent]) ready.push(parent);
                }
            }

        public:
            explicit resolver(const request& options) : options(options) {}
            resolution run(project root) {
                graph.root = std::move(root);
                visit(graph.root, graph.root.name);
                order_packages();
                return std::move(graph);
            }
        };
    }

    resolution resolve(project root, const request& options) {
        return resolver(options).run(std::move(root));
    }

    json::object resolution::plan() const {
        json::array packages_json;
        for (const auto& key : order) {
            const auto& item = packages.at(key);
            packages_json.push_back(json::object{{"name", key}, {"version", item.version}, {"root", utf8(item.root)},
                {"dependencies", json::value_from(item.dependencies)}});
        }
        return {{"version", 1}, {"root", utf8(root.root)}, {"name", root.name}, {"packageVersion", root.version},
            {"kind", root.description.at("kind")}, {"dependencies", json::value_from(root.dependencies)},
            {"packages", std::move(packages_json)}, {"missing", missing}};
    }
}
