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
                if (!local.empty()) lock.direct = local.at("dependencies").as_object();
                auto include = [&](const json::value& graph) {
                    for (const auto& edge : graph.at("dependencies").as_object())
                        lock.direct.emplace(edge.key(), edge.value());
                    for (const auto& item : graph.at("packages").as_array()) {
                        if (!item.as_object().contains("git")) continue;
                        if (options.update && (options.update->empty() || *options.update == text(item.at("name")))) continue;
                        git_checkout pin{{text(item.at("git")), text(item.at("rev"))}, text(item.at("commit")), text(item.at("checksum"))};
                        lock.pins.emplace(pin.source, pin);
                    }
                };
                // Prefer the selected profile. New targets reuse previously
                // pinned sources, including those shared by several profiles.
                if (const auto* current = profiles.if_contains(profile)) include(*current);
                for (const auto& entry : profiles)
                    if (entry.key() != profile) include(entry.value());
                return lock;
            }

            std::string encode_graph(const resolution& graph) {
                auto result = locked_project(graph.root);
                result["packageVersion"] = graph.root.version;
                json::array items;
                bool has_git = false;
                for (const auto& name : graph.order) {
                    const auto& p = graph.packages.at(name);
                    auto item = locked_project(p);
                    if (p.checkout) {
                        has_git = true;
                        item["git"] = p.checkout->source.url;
                        item["rev"] = p.checkout->source.revision;
                        item["commit"] = p.checkout->commit;
                        item["checksum"] = p.checkout->checksum;
                    } else item["path"] = utf8(p.root.lexically_relative(graph.root.root));
                    item["version"] = p.version;
                    items.push_back(std::move(item));
                }
                result["packages"] = std::move(items);
                if (!has_git && (profiles.empty() || (profiles.size() == 1 && profiles.contains(profile)))) {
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

        request options;
        options.read_only = options.allow_missing = true;
        const auto lock = previous.select(options);
        git_packages git(root, options, lock);
        for (const auto& item : graph->at("packages").as_array()) {
            const auto name = text(item.at("name"));
            require_package_name(name);
            fs::path directory;
            if (item.as_object().contains("git")) {
                const git_source source{text(item.at("git")), text(item.at("rev"))};
                if (const auto checkout = git.restore(source, false)) directory = git.directory(*checkout);
                else {
                    result.at("missing").as_array().emplace_back(json::object{{"name", name}, {"git", source.url}, {"rev", source.revision},
                        {"root", utf8(root / ".lakers" / "git")}, {"route", name}});
                    continue;
                }
            } else {
                const auto relative = path_from(text(item.at("path")));
                if (relative.empty() || relative.has_root_path()) throw error(message(msg::heli_stale));
                directory = fs::weakly_canonical(root / relative);
            }
            if (!fs::is_regular_file(directory / "build.jvav") || !fs::is_directory(directory / "src")) {
                result.at("missing").as_array().emplace_back(json::object{{"name", name}, {"root", utf8(directory)}, {"route", name}});
                continue;
            }
            // Lock order is already topological. This listing does not compile or require missing packages.
            json::object package{{"name", name}, {"root", utf8(directory)}, {"dependencies", json::array{}}};
            if (auto defines = cached_script_defines(root, directory, build.profile()); !defines.empty()) package["defines"] = std::move(defines);
            result.at("packages").as_array().emplace_back(std::move(package));
        }
        return result;
    }

    resolution restore(const fs::path& root, request options) {
        options.build.workspace = root;
        const auto script = root / "build.jvav";
        const auto lock = root / "jvav.lock";
        const auto pending = root / ".lakers" / "install.pending";
        const bool writable = !options.locked && !options.read_only;
        std::optional<workspace_lock> guard;
        if (writable) guard.emplace(state_directory(root) / "install.lock");
        std::optional<std::string> old;
        if (fs::exists(lock)) old = read_file(lock);
        project_lock previous(old, options.build);
        if (fs::exists(pending)) {
            if (!writable) throw error(message(msg::heli_interrupted));
            // The last successful script replacement determines which graph survived.
            request recovery;
            recovery.build = options.build;
            recovery.offline = options.offline;
            const auto recovered = resolve(load(root, options.build), recovery, previous.select(recovery));
            old = previous.encode_graph(recovered);
            replace_file(lock, *old);
            fs::remove(pending);
            previous = project_lock(old, options.build);
        }

        auto item = load(root, options.build);
        const auto original = item.script;
        const auto selected = previous.select(options);
        edit(item, options, selected.direct);
        auto graph = resolve(std::move(item), options, selected);
        require_unchanged(script, original);
        for (const auto& [name, p] : graph.packages) require_unchanged(p.root / "build.jvav", p.script);
        if (fs::exists(pending)) throw error(message(msg::heli_changed));
        if (options.read_only && !options.locked) return graph;

        if (old ? !fs::exists(lock) || read_file(lock) != *old : fs::exists(lock)) throw error(message(msg::heli_changed));
        const bool changed = original != graph.root.script;
        if (!changed && !old && graph.packages.empty()) return graph;
        const auto next = previous.encode_graph(graph);
        if (options.locked) {
            if (old != next) throw error(message(msg::heli_stale));
        } else if (changed) {
            commit(lock, pending, old, next, graph.root, original);
        } else if (old != next) {
            replace_file(lock, next);
        }
        return graph;
    }
}
