#include "resolver.h"
#include "git.h"

#include <project_target.h>
#include <regex>
#include <queue>

namespace jvav::helicopter {
    build_options build_options::from(const arguments& args) {
        build_options result{args.get("--target"), args.get("--emit"), args.has("--release")};
        result.product = args.get("--product");
        if (!result.product.empty()) require_package_name(result.product);
        if (!result.emit.empty()) output_flag(result.emit);
        if (!result.target.empty()) {
            const auto target = mamba::native_project_target(result.target);
            if (target.os.empty()) throw usage_error(message(msg::llvm_target, result.target));
            if (result.emit == "jvm" || result.emit == "msil") throw usage_error(message(msg::native_target_option));
            result.target = target.name();
        }
        return result;
    }

    void build_options::append_to(strings& command) const {
        if (!target.empty()) command.insert(command.end(), {"--target", target});
        if (release) command.push_back("--release");
    }

    std::string build_options::profile() const {
        const auto platform = emit == "jvm" || emit == "msil" ? emit : mamba::native_project_target(target).name();
        return platform + (release ? "/release" : "/debug") + (product.empty() ? "" : "/" + product);
    }

    fs::path project::source_root() const {
        const auto* products = description.if_contains("products");
        return products && products->as_object().size() > 1 ? root / path_from(name) : root;
    }

    json::value describe(const dependency_source& source) {
        if (const auto* path = std::get_if<std::string>(&source)) return json::value(*path);
        if (const auto* product = std::get_if<product_source>(&source)) return json::object{{"product", product->name}};
        const auto& git = std::get<git_source>(source);
        if (!git.package.empty()) return json::object{{"package", git.package}, {"rev", git.revision}};
        return json::object{{"git", git.url}, {"rev", git.revision}};
    }

    void require_package_name(const std::string& name) {
        static const std::regex pattern("[a-zA-Z][a-zA-Z0-9_-]*");
        if (!std::regex_match(name, pattern)) throw error(message(msg::heli_name, name));
    }

    project load(const fs::path& root, const build_options& build, const std::string* candidate) {
        project item;
        item.root = root;
        item.script = candidate ? *candidate : read_file(root / "build.jvav");
        auto command = compiler_command({"--describe-project", "--json", "--project"});
        std::optional<temporary_directory> snapshot;
        if (candidate) {
            snapshot.emplace();
            create_file(snapshot->path() / "build.jvav", *candidate);
            command.insert(command.end(), {utf8(snapshot->path()), "--script-only"});
        } else {
            command.push_back(utf8(root));
            if (!build.workspace.empty() && build.workspace != root)
                command.insert(command.end(), {"--build-workspace", utf8(build.workspace)});
        }
        build.append_to(command);
        if (!build.product.empty()) command.insert(command.end(), {"--product", build.product});
        if (!build.emit.empty()) command.push_back(output_flag(build.emit));
        item.description = compiler_report(command, root);
        if (!candidate && read_file(root / "build.jvav") != item.script)
            throw error(message(msg::heli_script_changed, utf8(root / "build.jvav")));
        const auto& data = item.description;
        if (data.at("version").to_number<int>() != 1 || !data.contains("dependencyPaths") || !data.contains("packageVersion"))
            throw error(message(msg::heli_metadata));
        item.name = text(data.at("name"));
        if (const auto* products = data.if_contains("products"); products && products->as_object().size() > 1)
            for (const auto& entry : products->as_object()) require_package_name(std::string(entry.key()));
        item.version = text(data.at("packageVersion"));
        static const std::regex version(R"((0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*))");
        if (!std::regex_match(item.version, version)) throw error(message(msg::heli_version, utf8(root)));
        const auto& sources = data.at(data.contains("dependencySources") ? "dependencySources" : "dependencyPaths");
        for (const auto& source : sources.as_array()) {
            if (source.is_object()) {
                if (const auto* product = source.as_object().if_contains("product")) {
                    item.sources.emplace_back(product_source{text(*product)});
                    continue;
                }
                const auto revision = text(source.at("rev"));
                if (const auto* name = source.as_object().if_contains("package"))
                    item.sources.emplace_back(named_package(text(*name), revision));
                else item.sources.emplace_back(git_source{text(source.at("git")), revision, {}});
                continue;
            }
            auto path = text(source);
            if (path.empty() || path_from(path).has_root_path()) throw error(message(msg::heli_relative, utf8(root)));
            item.sources.emplace_back(std::move(path));
        }
        return item;
    }

    namespace {
        class resolver {
            resolution graph;
            const request& options;
            const locked_dependencies& lock;
            git_packages git;
            std::map<fs::path, std::string> active, seen;
            std::map<std::string, std::string> origins;

            void visit(project& owner, const std::string& chain, const fs::path& repository) {
                if (active.size() >= 1024) throw error(message(msg::heli_depth));
                active.emplace(owner.source_root(), chain);
                std::set<std::string> direct;
                for (const auto& source : owner.sources) {
                    fs::path path;
                    auto boundary = repository;
                    std::optional<git_checkout> checkout;
                    std::optional<package_archive> archive;
                    auto build = options.build;
                    build.product.clear();
                    if (const auto* product = std::get_if<product_source>(&source)) {
                        path = owner.root;
                        build.product = product->name;
                    } else if (const auto* local = std::get_if<std::string>(&source)) {
                        path = fs::weakly_canonical(owner.root / path_from(*local));
                        if (!repository.empty()) {
                            const auto relative = path.lexically_relative(repository);
                            if (relative.empty() || *relative.begin() == "..") throw error(message(msg::heli_git_escape, *local));
                        }
                        if (path.extension() == ".jpkg" && !fs::is_directory(path)) {
                            archive = restore_archive(path, options, lock);
                            if (!archive) {
                                graph.missing.emplace_back(json::object{{"name", utf8(path.filename())}, {"root", utf8(path)}, {"route", chain + " -> " + *local}});
                                continue;
                            }
                            path = boundary = archive_directory(graph.root.root, archive->checksum);
                            if (archive->grouped) build.product = archive->name;
                        }
                    } else {
                        const auto& remote = std::get<git_source>(source);
                        checkout = git.restore(remote, !repository.empty());
                        if (!checkout) {
                            const auto& label = remote.package.empty() ? remote.url : remote.package;
                            graph.missing.emplace_back(json::object{{"name", label}, {"git", remote.url}, {"rev", remote.revision},
                                {"root", utf8(graph.root.root / ".lakers" / "git")}, {"route", chain + " -> " + label}});
                            continue;
                        }
                        path = boundary = git.directory(*checkout);
                    }
                    const auto identity = build.product.empty() ? path : path / path_from(build.product);
                    if (active.contains(identity)) throw error(message(msg::heli_cycle, chain, active.at(identity)));
                    if (!fs::is_regular_file(path / "build.jvav") || !fs::is_directory(identity / "src")) {
                        const auto route = chain + " -> " + (checkout ? checkout->source.url : utf8(identity));
                        if (!options.allow_missing) throw error(message(msg::heli_incomplete, route, utf8(path)));
                        graph.missing.push_back(json::object{{"name", utf8(path.filename())}, {"root", utf8(path)}, {"route", route}});
                        continue;
                    }
                    if (!seen.contains(identity)) {
                        auto child = load(path, build);
                        if (archive && (archive->name != child.name || archive->version != child.version ||
                            archive->grouped != (child.source_root() != path) || text(child.description.at("kind")) != "library"))
                            throw error(message(msg::heli_archive_invalid));
                        child.archive = std::move(archive);
                        child.runtimes = read_runtimes(child.source_root());
                        if (!build.product.empty() && text(child.description.at("kind")) != "library")
                            throw error(message(msg::heli_package_invalid, build.product));
                        if (checkout && !checkout->source.package.empty() &&
                            (child.name != checkout->source.package || text(child.description.at("kind")) != "library"))
                            throw error(message(msg::heli_package_invalid, checkout->source.package));
                        child.checkout = std::move(checkout);
                        const auto name = child.name;
                        require_package_name(name);
                        const auto route = chain + " -> " + name;
                        if (name == graph.root.name) throw error(message(msg::heli_root_conflict, route, name));
                        if (graph.packages.contains(name))
                            throw error(message(msg::heli_conflict, name, origins.at(name),
                                utf8(graph.packages.at(name).root), route, utf8(path)));
                        origins.emplace(name, route);
                        seen.emplace(identity, name);
                        visit(graph.packages.emplace(name, std::move(child)).first->second, route, boundary);
                    }
                    const auto& name = seen.at(identity);
                    if (!direct.insert(name).second) throw error(message(msg::heli_duplicate, chain, name));
                    owner.dependencies.push_back(name);
                }
                active.erase(owner.source_root());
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
            resolver(const fs::path& root, const request& options, const locked_dependencies& lock) : options(options), lock(lock), git(root, options, lock) {}
            resolution run(project root) {
                graph.build = options.build;
                graph.root = std::move(root);
                visit(graph.root, graph.root.name, {});
                if (options.update && !options.update->empty() && !graph.packages.contains(*options.update))
                    throw error(message(msg::heli_missing, *options.update));
                order_packages();
                return std::move(graph);
            }
        };
    }

    resolution resolve(project root, const request& options, const locked_dependencies& lock) {
        return resolver(root.root, options, lock).run(std::move(root));
    }

    json::object resolution::plan() const {
        json::array packages_json;
        for (const auto& key : order) {
            const auto& item = packages.at(key);
            json::object data{{"name", key}, {"version", item.version}, {"root", utf8(item.source_root())},
                {"dependencies", json::value_from(item.dependencies)}};
            if (const auto* defines = item.description.if_contains("defines")) data["defines"] = *defines;
            if (const auto* libraries = item.runtimes.if_contains(build.target)) data["runtimes"] = *libraries;
            if (item.archive) {
                data["archive"] = utf8(item.archive->path);
                data["checksum"] = item.archive->checksum;
            }
            if (item.checkout) {
                data["git"] = item.checkout->source.url;
                data["rev"] = item.checkout->source.revision;
                if (!item.checkout->source.package.empty()) data["package"] = item.checkout->source.package;
                data["commit"] = item.checkout->commit;
            }
            packages_json.push_back(std::move(data));
        }
        json::object plan{{"version", 1}, {"profile", build.profile()}, {"root", utf8(root.root)}, {"name", root.name}, {"packageVersion", root.version},
            {"kind", root.description.at("kind")}, {"dependencies", json::value_from(root.dependencies)},
            {"packages", std::move(packages_json)}, {"missing", missing}};
        if (const auto* native = root.description.if_contains("native")) plan["native"] = *native;
        if (const auto* signing = root.description.if_contains("testSign")) plan["testSign"] = *signing;
        if (const auto* defines = root.description.if_contains("defines")) plan["defines"] = *defines;
        if (const auto* products = root.description.if_contains("products")) plan["products"] = *products;
        if (root.source_root() != root.root) plan["sourceRoot"] = utf8(root.source_root());
        if (!runtimes.empty()) {
            json::array libraries;
            for (const auto& [name, file] : runtimes) libraries.emplace_back(name);
            plan["runtimeLibraries"] = std::move(libraries);
        }
        return plan;
    }
}
