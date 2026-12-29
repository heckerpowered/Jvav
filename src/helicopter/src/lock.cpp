#include "resolver.h"
#include "git.h"

#include <boost/hash2/sha2.hpp>

namespace jvav::helicopter {
    namespace {
        // Locks hash the same sorted, two-space JSON representation
        // used on disk, including its final newline.
        void append_json(std::string& output, const json::value& value, unsigned depth) {
            if (!value.is_array() && !value.is_object()) {
                output += json::serialize(value);
                return;
            }
            const bool object = value.is_object();
            output += object ? '{' : '[';
            bool first = true;
            auto line = [&] {
                output += first ? "\n" : ",\n";
                first = false;
                output.append(depth + 2, ' ');
            };
            if (object) {
                std::map<std::string, const json::value*> fields;
                for (const auto& entry : value.as_object()) fields.emplace(std::string(entry.key()), &entry.value());
                for (const auto& [key, field] : fields) {
                    line();
                    output += json::serialize(json::value(key)) + ": ";
                    append_json(output, *field, depth + 2);
                }
            } else {
                for (const auto& element : value.as_array()) {
                    line();
                    append_json(output, element, depth + 2);
                }
            }
            if (!first) {
                output += '\n';
                output.append(depth, ' ');
            }
            output += object ? '}' : ']';
        }

        std::string encode(const json::value& value) {
            std::string result;
            append_json(result, value, 0);
            result += '\n';
            return result;
        }

        json::object locked_project(const project& item) {
            json::object dependencies;
            for (std::size_t i = 0; i < item.dependencies.size(); ++i)
                dependencies[item.dependencies[i]] = describe(item.sources.at(i));
            const auto fields = encode(json::array{item.name, item.version, dependencies});
            boost::hash2::sha2_256 hash;
            hash.update(fields.data(), fields.size());
            return {{"name", item.name}, {"description", boost::hash2::to_string(hash.result())},
                {"dependencies", std::move(dependencies)}};
        }

        void require_unchanged(const fs::path& path, const std::string& original) {
            if (read_file(path) != original) throw error(message(msg::heli_script_changed, utf8(path)));
        }

        void commit(const fs::path& lock, const fs::path& pending, const std::optional<std::string>& old,
                    const std::string& next, const project& updated, const std::string& original) {
            const auto script = updated.root / "build.jvav";
            if (fs::is_symlink(script) || fs::is_symlink(lock))
                throw error(message(msg::heli_symlink));
            replace_file(pending, next);
            try {
                replace_file(lock, next);
            } catch (...) {
                fs::remove(pending);
                throw;
            }
            try {
                require_unchanged(script, original);
                replace_file(script, updated.script);
            } catch (...) {
                if (old) replace_file(lock, *old);
                else fs::remove(lock);
                fs::remove(pending);
                throw;
            }
            fs::remove(pending);
        }

        git_source locked_source(const json::value& item) {
            const auto revision = text(item.at("rev"));
            const auto url = text(item.at("git"));
            const auto* package = item.as_object().if_contains("package");
            if (!package) return {url, revision, {}};
            auto source = named_package(text(*package), revision);
            if (source.url != url || source.package != text(item.at("name"))) throw error(message(msg::heli_stale));
            return source;
        }

        class project_lock {
            json::object local, profiles;
            std::string profile;

        public:
            project_lock(const std::optional<std::string>& old, const build_options& build) : profile(build.profile()) {
                if (!old) return;
                const auto previous = json::parse(*old);
                const auto version = previous.at("version").as_int64();
                if (version == 2) local = previous.as_object();
                else if (version == 3) profiles = previous.at("profiles").as_object();
                else throw error(message(msg::heli_stale));
            }

            const json::object* current() const {
                if (!local.empty()) return &local;
                if (const auto* graph = profiles.if_contains(profile)) return &graph->as_object();
                return nullptr;
            }

            locked_dependencies select(const request& options) const {
                locked_dependencies lock;
                auto include = [&](const json::value& graph) {
                    for (const auto& edge : graph.at("dependencies").as_object())
                        lock.direct.emplace(edge.key(), edge.value());
                    for (const auto& item : graph.at("packages").as_array()) {
                        if (const auto* archive = item.as_object().if_contains("archive")) {
                            const auto path = fs::weakly_canonical(options.build.workspace / path_from(text(*archive)));
                            lock.archives.emplace(path, text(item.at("checksum")));
                        }
                        if (!item.as_object().contains("git")) continue;
                        if (options.update && (options.update->empty() || *options.update == text(item.at("name")))) continue;
                        git_checkout pin{locked_source(item), text(item.at("commit")), text(item.at("checksum"))};
                        lock.pins.emplace(pin.source, pin);
                    }
                };
                // Prefer the selected profile. New targets reuse previously
                // pinned sources, including those shared by several profiles.
                if (!local.empty()) include(local);
                if (const auto* current = profiles.if_contains(profile)) include(*current);
                for (const auto& entry : profiles)
                    if (entry.key() != profile) include(entry.value());
                return lock;
            }

            std::string encode_graph(const resolution& graph) {
                auto result = locked_project(graph.root);
                result["packageVersion"] = graph.root.version;
                const bool grouped = graph.root.source_root() != graph.root.root;
                if (grouped) result["product"] = graph.root.name;
                json::array items;
                bool has_git = false;
                for (const auto& name : graph.order) {
                    const auto& p = graph.packages.at(name);
                    auto item = locked_project(p);
                    // Pin all targets together so a host restore also pins cross builds.
                    if (!p.runtimes.empty()) item["runtimeManifest"] = script_digest(encode(p.runtimes));
                    if (p.source_root() != p.root) item["product"] = p.name;
                    if (p.archive) {
                        item["archive"] = utf8(p.archive->path.lexically_relative(graph.root.root));
                        item["checksum"] = p.archive->checksum;
                    } else if (p.checkout) {
                        has_git = true;
                        item["git"] = p.checkout->source.url;
                        item["rev"] = p.checkout->source.revision;
                        if (!p.checkout->source.package.empty()) item["package"] = p.checkout->source.package;
                        item["commit"] = p.checkout->commit;
                        item["checksum"] = p.checkout->checksum;
                    } else item["path"] = utf8(p.root.lexically_relative(graph.root.root));
                    item["version"] = p.version;
                    items.push_back(std::move(item));
                }
                result["packages"] = std::move(items);
                if (!grouped && !has_git && (profiles.empty() || (profiles.size() == 1 && profiles.contains(profile)))) {
                    result["version"] = 2;
                    return encode(result);
                }
                // The same dependency graph can satisfy --locked on another
                // target without rewriting the file just to record its name.
                if (!profiles.contains(profile)) {
                    for (const auto& entry : profiles)
                        if (entry.value().as_object() == result) return encode(json::object{{"version", 3}, {"profiles", profiles}});
                }
                profiles[profile] = std::move(result);
                return encode(json::object{{"version", 3}, {"profiles", profiles}});
            }
        };
    }

    std::string resolution::lock() const {
        return project_lock(std::nullopt, build).encode_graph(*this);
    }

    json::object locked_sources(const fs::path& root, const build_options& build) {
        json::object result{{"version", 1}, {"profile", build.profile()}, {"root", utf8(root)}, {"packages", json::array{}}, {"missing", json::array{}}};
        if (fs::exists(root / ".lakers" / "install.pending")) throw error(message(msg::heli_interrupted));
        if (auto defines = cached_script_defines(root, root, build.profile()); !defines.empty()) result["defines"] = std::move(defines);
        const auto path = root / "jvav.lock";
        if (!fs::exists(path)) return result;
        const project_lock previous(read_file(path), build);
        const auto* graph = previous.current();
        if (!graph) return result;
        if (const auto* product = graph->if_contains("product")) {
            require_package_name(text(*product));
            result["sourceRoot"] = utf8(root / path_from(text(*product)));
        }

        request options;
        options.build = build;
        options.build.workspace = root;
        options.read_only = options.allow_missing = true;
        const auto lock = previous.select(options);
        git_packages git(root, options, lock);
        for (const auto& item : graph->at("packages").as_array()) {
            const auto name = text(item.at("name"));
            require_package_name(name);
            fs::path directory;
            if (item.as_object().contains("archive")) {
                directory = archive_directory(root, text(item.at("checksum")));
            } else if (item.as_object().contains("git")) {
                const auto source = locked_source(item);
                if (const auto checkout = git.restore(source, false)) directory = git.directory(*checkout);
                else {
                    result.at("missing").as_array().emplace_back(json::object{{"name", name}, {"git", source.url}, {"rev", source.revision},
                        {"root", utf8(root / ".lakers" / "git")}, {"route", name}});
                    continue;
                }
            } else {
                if (!item.as_object().contains("path")) throw error(message(msg::heli_stale));
                const auto relative = path_from(text(item.at("path")));
                if (relative.empty() || relative.has_root_path()) throw error(message(msg::heli_stale));
                directory = fs::weakly_canonical(root / relative);
            }
            auto package_build = build;
            package_build.product.clear();
            if (item.as_object().contains("product")) package_build.product = name;
            const auto sources = package_build.product.empty() ? directory : directory / name;
            if (!fs::is_regular_file(directory / "build.jvav") || !fs::is_directory(sources / "src")) {
                result.at("missing").as_array().emplace_back(json::object{{"name", name}, {"root", utf8(directory)}, {"route", name}});
                continue;
            }
            // Lock order is already topological. This listing does not compile or require missing packages.
            json::object package{{"name", name}, {"root", utf8(sources)}, {"dependencies", json::array{}}};
            if (auto defines = cached_script_defines(root, directory, package_build.profile()); !defines.empty()) package["defines"] = std::move(defines);
            result.at("packages").as_array().emplace_back(std::move(package));
        }
        return result;
    }

    resolution restore(const fs::path& root, request options) {
        options.build.workspace = root;
        const auto script = root / "build.jvav";
        const auto lock_path = root / "jvav.lock";
        const auto pending = root / ".lakers" / "install.pending";

        const bool writable = !options.locked && !options.read_only;
        std::optional<workspace_lock> guard;
        if (writable) guard.emplace(state_directory(root) / "install.lock");
        std::optional<std::string> saved_lock;
        if (fs::exists(lock_path)) saved_lock = read_file(lock_path);

        auto item = load(root, options.build);
        // Resolve dependencies and select the lock profile for the product,
        // even when the caller did not pass --target.
        if (const auto* native = item.description.if_contains("native"); native && options.build.target.empty())
            options.build.target = text(native->at("target"));
        project_lock lock_model(saved_lock, options.build);
        if (fs::exists(pending)) {
            if (!writable) throw error(message(msg::heli_interrupted));
            // The last successful script replacement determines which graph survived.
            request recovery;
            recovery.build = options.build;
            recovery.offline = options.offline;
            const auto recovered = resolve(load(root, options.build), recovery, lock_model.select(recovery));
            saved_lock = lock_model.encode_graph(recovered);
            replace_file(lock_path, *saved_lock);
            fs::remove(pending);
            lock_model = project_lock(saved_lock, options.build);
        }

        const auto original_script = item.script;
        const auto selected = lock_model.select(options);
        edit(item, options, selected.direct);
        auto graph = resolve(std::move(item), options, selected);

        const bool script_changed = original_script != graph.root.script;
        const bool needs_lock = (writable || options.locked) &&
            (script_changed || saved_lock || !graph.packages.empty() || graph.root.source_root() != root);
        const auto next_lock = needs_lock ? lock_model.encode_graph(graph) : std::string{};
        if (options.locked && needs_lock && saved_lock != next_lock) throw error(message(msg::heli_stale));
        if (options.install_runtimes && !options.read_only) install_runtimes(graph, options.offline);

        require_unchanged(script, original_script);
        for (const auto& [name, p] : graph.packages) {
            require_unchanged(p.root / "build.jvav", p.script);
            if (read_runtimes(p.source_root()) != p.runtimes) throw error(message(msg::heli_changed));
            if (p.archive && file_digest(p.archive->path) != p.archive->checksum) throw error(message(msg::heli_changed));
        }
        if (fs::exists(pending)) throw error(message(msg::heli_changed));
        if (options.read_only && !options.locked) return graph;

        const bool lock_changed = saved_lock
            ? !fs::exists(lock_path) || read_file(lock_path) != *saved_lock
            : fs::exists(lock_path);
        if (lock_changed) throw error(message(msg::heli_changed));
        if (!needs_lock || options.locked) return graph;

        if (script_changed) {
            commit(lock_path, pending, saved_lock, next_lock, graph.root, original_script);
        } else if (saved_lock != next_lock) {
            replace_file(lock_path, next_lock);
        }
        return graph;
    }
}
