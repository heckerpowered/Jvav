#include "resolver.h"

namespace jvav::helicopter {
    namespace {
        std::size_t removal_index(const project& item, const std::string& name, const build_options& build, const json::object& direct) {
            std::optional<std::size_t> found;
            for (std::size_t i = 0; i < item.sources.size(); ++i) {
                const auto* local = std::get_if<std::string>(&item.sources[i]);
                if (local && fs::is_regular_file(item.root / path_from(*local) / "build.jvav")) {
                    if (load(fs::canonical(item.root / path_from(*local)), build).name != name) continue;
                } else {
                    // A missing checkout can still be removed if the old lock
                    // assigns this exact source to the requested package.
                    const auto* path = direct.if_contains(name);
                    if (!path || *path != describe(item.sources[i])) continue;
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

        std::string dependency_arguments(const dependency_source& source) {
            const auto quote = [](const std::string& value) { return json::serialize(json::value(value)); };
            if (const auto* path = std::get_if<std::string>(&source)) return "path: " + quote(*path);
            const auto& git = std::get<git_source>(source);
            auto arguments = "git: " + quote(git.url);
            if (git.revision != "HEAD") arguments += ", rev: " + quote(git.revision);
            return arguments;
        }

        void insert_call(std::string& script, const json::object& locations, const dependency_source& source) {
            const auto [start, end] = range(locations.at("return"), script);
            const auto line = script.rfind('\n', start) + 1;
            auto indent = script.substr(line, start - line);
            if (indent.find_first_not_of(" \t") != indent.npos) indent = "    ";
            const std::string newline = script.contains("\r\n") ? "\r\n" : "\n";
            const auto separator = newline + indent;
            auto receiver = text(locations.at("receiver"));
            const bool direct = receiver.empty();
            if (direct) receiver = "app";
            const auto call = receiver + ".dependency(" + dependency_arguments(source) + ")";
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

    void edit(project& item, const request& options, const json::object& direct) {
        if (!options.add && !options.add_git && !options.remove) return;
        auto expected = item.sources;
        if (options.add) {
            const auto directory = fs::canonical(*options.add);
            for (const auto& entry : expected) {
                const auto* local = std::get_if<std::string>(&entry);
                if (local && fs::weakly_canonical(item.root / path_from(*local)) == directory) return;
            }
            const auto relative = directory.lexically_relative(item.root);
            if (relative.empty()) throw error(message(msg::heli_relative_required));
            expected.emplace_back(utf8(relative));
        } else if (options.add_git) {
            for (const auto& entry : expected)
                if (const auto* git = std::get_if<git_source>(&entry); git && *git == *options.add_git) return;
            expected.emplace_back(*options.add_git);
        }
        const auto* location = item.description.if_contains("edit");
        if (!location) throw error(message(msg::heli_dynamic, utf8(item.root / "build.jvav")));
        auto source = item.script;
        if (!options.remove) {
            insert_call(source, location->as_object(), expected.back());
        } else {
            const auto i = removal_index(item, *options.remove, options.build, direct);
            expected.erase(expected.begin() + i);
            erase_call(source, location->at("statements").at(i));
        }
        auto updated = load(item.root, options.build, &source);
        if (updated.sources != expected || updated.name != item.name || updated.version != item.version ||
            updated.description.at("kind") != item.description.at("kind"))
            throw error(message(msg::heli_edit_settings));
        item = std::move(updated);
    }
}
