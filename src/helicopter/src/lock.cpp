#include "resolver.h"

#include <boost/hash2/sha2.hpp>

namespace jvav::helicopter {
    namespace {
        // Lock format 2 hashes the same sorted, two-space JSON representation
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
                dependencies[item.dependencies[i]] = item.paths.at(i);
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
    }

    std::string resolution::lock() const {
        auto result = locked_project(root);
        result["version"] = 2;
        result["packageVersion"] = root.version;
        json::array items;
        for (const auto& name : order) {
            const auto& p = packages.at(name);
            auto item = locked_project(p);
            item["path"] = utf8(p.root.lexically_relative(root.root));
            item["version"] = p.version;
            items.push_back(std::move(item));
        }
        result["packages"] = std::move(items);
        return encode(result);
    }

    resolution restore(const fs::path& root, const request& options) {
        const auto script = root / "build.jvav";
        const auto lock = root / "jvav.lock";
        const auto pending = root / ".lakers" / "install.pending";
        const bool writable = !options.locked && !options.read_only;
        std::optional<workspace_lock> guard;
        if (writable) guard.emplace(state_directory(root) / "install.lock");
        if (fs::exists(pending)) {
            if (!writable) throw error(message(msg::heli_interrupted));
            // The last successful script replacement determines which graph survived.
            request recovery;
            recovery.emit = options.emit;
            replace_file(lock, resolve(load(root, options.emit), recovery).lock());
            fs::remove(pending);
        }

        auto item = load(root, options.emit);
        const auto original = item.script;
        edit(item, options);
        auto graph = resolve(std::move(item), options);
        require_unchanged(script, original);
        for (const auto& [name, p] : graph.packages) require_unchanged(p.root / "build.jvav", p.script);
        if (fs::exists(pending)) throw error(message(msg::heli_changed));
        if (options.read_only && !options.locked) return graph;

        std::optional<std::string> old;
        if (fs::exists(lock)) old = read_file(lock);
        const bool changed = original != graph.root.script;
        if (!changed && !old && graph.packages.empty()) return graph;
        const auto next = graph.lock();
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
