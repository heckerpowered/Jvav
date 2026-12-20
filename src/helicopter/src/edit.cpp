#include "resolver.h"

namespace jvav::helicopter {
    namespace {
        std::size_t removal_index(const project& item, const std::string& name) {
            std::optional<std::size_t> found;
            for (std::size_t i = 0; i < item.paths.size(); ++i) {
                const auto directory = fs::weakly_canonical(item.root / path_from(item.paths[i]));
                if (fs::is_regular_file(directory / "build.jvav")) {
                    if (load(directory, {}).name != name) continue;
                } else {
                    // A missing checkout can still be removed if the old lock
                    // assigns this exact path to the requested package.
                    const auto lock = item.root / "jvav.lock";
                    if (!fs::exists(lock)) continue;
                    const auto previous = json::parse(read_file(lock));
                    const auto* path = previous.at("dependencies").as_object().if_contains(name);
                    if (!path || text(*path) != item.paths[i]) continue;
                }
                if (found) throw error(message(msg::heli_ambiguous, name));
                found = i;
            }
            if (!found) throw error(message(msg::heli_indirect, name));
            return *found;
        }

        std::pair<std::size_t, std::size_t> range(const json::value& span, const std::string& source) {
            const auto begin = span.as_array().at(0).to_number<std::size_t>();
            const auto end = span.as_array().at(1).to_number<std::size_t>();
            if (begin >= end || end > source.size()) throw error(message(msg::heli_edit_range));
            return {begin, end};
        }

        void insert_call(std::string& script, const json::object& locations, const std::string& path) {
            const auto [start, end] = range(locations.at("return"), script);
            const auto line = script.rfind('\n', start) + 1;
            auto indent = script.substr(line, start - line);
            if (indent.find_first_not_of(" \t") != indent.npos) indent = "    ";
            const std::string newline = script.contains("\r\n") ? "\r\n" : "\n";
            const auto separator = newline + indent;
            auto receiver = text(locations.at("receiver"));
            const bool direct = receiver.empty();
            if (direct) receiver = "app";
            const auto call = receiver + ".dependency(path: " + json::serialize(json::value(path)) + ")";
            if (!direct) {
                script.insert(start, call + separator);
                return;
            }
            // Retain the constructor's original spelling and comments.
            const bool expression = script[start] == '=';
            const auto constructor = start + (expression ? 1 : 6);
            if (constructor > end || (!expression && script.compare(start, 6, "return") != 0))
                throw error(message(msg::heli_return));
            auto body = "var app =" + script.substr(constructor, end - constructor) + separator + call + separator + "return app";
            if (expression) body = "{" + separator + body + newline + "}";
            script.replace(start, end - start, body);
        }

        void erase_call(std::string& script, const json::value& statement) {
            auto [start, end] = range(statement, script);
            if (end < script.size() && script[end] == ';') ++end;
            const auto line = script.rfind('\n', start) + 1;
            const auto next = script.find('\n', end);
            if (next != script.npos && script.find_first_not_of(" \t", line) == start &&
                script.find_first_not_of(" \t\r", end) == next) {
                start = line;
                end = next + 1;
            }
            script.erase(start, end - start);
        }
    }

    void edit(project& item, const request& options) {
        if (!options.add && !options.remove) return;
        fs::path directory;
        if (options.add) {
            directory = fs::canonical(*options.add);
            for (const auto& path : item.paths)
                if (fs::weakly_canonical(item.root / path_from(path)) == directory) return;
        }
        const auto* location = item.description.if_contains("edit");
        if (!location) throw error(message(msg::heli_dynamic, utf8(item.root / "build.jvav")));
        auto source = item.script;
        auto expected = item.paths;
        if (options.add) {
            const auto relative = directory.lexically_relative(item.root);
            if (relative.empty()) throw error(message(msg::heli_relative_required));
            expected.push_back(utf8(relative));
            insert_call(source, location->as_object(), expected.back());
        } else {
            const auto i = removal_index(item, *options.remove);
            expected.erase(expected.begin() + i);
            erase_call(source, location->at("statements").at(i));
        }
        auto updated = load(item.root, options.emit, &source);
        if (updated.paths != expected || updated.name != item.name || updated.version != item.version ||
            updated.description.at("kind") != item.description.at("kind"))
            throw error(message(msg::heli_edit_settings));
        item = std::move(updated);
    }
}
