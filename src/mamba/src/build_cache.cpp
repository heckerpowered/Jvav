#include "build_script.h"

#include <boost/hash2/sha2.hpp>
#include <boost/nowide/cstdlib.hpp>
#include <boost/process/v2/ext/exe.hpp>
#include <boost/process/v2/process.hpp>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <set>

namespace mamba {
    namespace fs = std::filesystem;
    namespace json = boost::json;
    namespace bp = boost::process::v2;
    using jvav::utf8;

    namespace {
        // Length prefixes keep paths, contents and environment values unambiguous.
        class fingerprint {
            boost::hash2::sha2_256 hash;
        public:
            void add(std::string_view value) {
                const auto header = std::to_string(value.size()) + ":";
                hash.update(header.data(), header.size());
                hash.update(value.data(), value.size());
            }

            void metadata(const fs::path& path) {
                add(std::to_string(fs::file_size(path)));
                const auto modified = fs::last_write_time(path).time_since_epoch();
                add(std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(modified).count()));
            }

            std::string finish() { return boost::hash2::to_string(hash.result()); }
        };

        std::string digest(std::string_view bytes) {
            fingerprint hash;
            hash.add(bytes);
            return hash.finish();
        }

        std::string file_digest(const fs::path& path) {
            std::ifstream stream(path, std::ios::binary);
            boost::hash2::sha2_256 hash;
            std::array<char, 65536> block;
            while (stream) {
                stream.read(block.data(), block.size());
                hash.update(block.data(), stream.gcount());
            }
            if (!stream.eof() || stream.bad()) throw std::ios_base::failure("cache input");
            return boost::hash2::to_string(hash.result());
        }

        bool regular(const fs::path& file) {
            return fs::is_regular_file(fs::symlink_status(file));
        }

        // Walk in a stable order. Remember physical directories so links cannot
        // recurse indefinitely or lead us back into the script cache itself.
        class input_tree {
            fingerprint& hash;
            const bool explicit_inputs;
            std::set<fs::path> visited;
        public:
            input_tree(fingerprint& hash, bool explicit_inputs, const fs::path& cache) : hash(hash), explicit_inputs(explicit_inputs), visited{cache} {}

            void add(const fs::path& path) {
                hash.add(utf8(path));
                if (fs::is_symlink(fs::symlink_status(path))) {
                    hash.add("link");
                    hash.add(utf8(fs::read_symlink(path)));
                }
                const auto status = fs::status(path);
                if (!fs::exists(status)) return hash.add("missing");
                if (fs::is_regular_file(status)) {
                    hash.add("file");
                    hash.metadata(path);
                    if (explicit_inputs) hash.add(file_digest(path));
                    return;
                }
                if (!fs::is_directory(status)) throw std::ios_base::failure("cache input");
                const auto directory = fs::canonical(path);
                hash.add("directory");
                hash.add(utf8(directory));
                if (!visited.insert(directory).second) return;
                std::vector<fs::path> children;
                for (const auto& child : fs::directory_iterator(directory)) {
                    const auto name = child.path().filename();
                    if (!explicit_inputs && (name == ".lakers" || name == ".git" || name == "jvav.lock")) continue;
                    children.push_back(child.path());
                }
                std::ranges::sort(children);
                for (const auto& child : children) add(child);
            }
        };

        build_edit read_edit(const json::object& edit, std::size_t source_size) {
            auto range = [&](const json::value& value) {
                const auto begin = value.at(0).to_number<std::size_t>();
                const auto end = value.at(1).to_number<std::size_t>();
                if (begin >= end || end > source_size) throw std::out_of_range("script span");
                return source_span{begin, end - begin};
            };
            build_edit result{range(edit.at("return")), jvav::text(edit.at("receiver")), {}};
            for (const auto& statement : edit.at("statements").as_array()) result.dependencies.push_back(range(statement));
            return result;
        }
    }

    build_script::build_script(const fs::path& workspace, const fs::path& package, std::string_view source, build_context target)
        : root(fs::canonical(package)), source_size(source.size()) {
        // Candidate edits and machines without a usable cache still run in isolation.
        try {
            const auto cache = workspace.empty() ? fs::path{} : jvav::script_cache_directory(workspace, true);
            if (!cache.empty()) {
                guard.emplace(cache / "scripts.lock");
                cache_root = cache.parent_path();
                const auto profile = target.machine() + (target.release ? "/release" : "/debug");
                jvav::ensure_directory(cache / "entries");
                directory = jvav::script_cache_entry(cache, root, profile);
                jvav::ensure_directory(directory);

                const auto compiler = fs::canonical(bp::ext::exe(bp::current_pid()));
                fingerprint program;
                program.add("build-script-v1");
                program.add(utf8(directory));
                program.add(utf8(compiler));
                program.metadata(compiler);
                script_id = jvav::script_digest(source);
                program.add(script_id);
                key = program.finish();
            }
        } catch (const std::exception&) {
            guard.reset();
        }
        if (!guard) directory = scratch.emplace().path();
#ifdef _WIN32
        executable = directory / "build.exe";
#else
        executable = directory / "build";
#endif
    }

    std::string build_script::inputs() const {
        fingerprint hash;
        const bool declared = !files.empty() || !environment.empty();
        input_tree tree(hash, declared, cache_root);
        if (!declared) tree.add(root);
        for (const auto& file : files) tree.add(root / jvav::path_from(file));
        for (const auto& name : environment) {
            hash.add(name);
            const auto* value = boost::nowide::getenv(name.c_str());
            hash.add(value ? "set" : "unset");
            if (value) hash.add(value);
        }
        return hash.finish();
    }

    std::optional<build_script::signature> build_script::load_program() const {
        if (!guard) return {};
        try {
            const auto program = directory / "program.json";
            if (!regular(program) || !regular(executable)) return {};
#ifndef _WIN32
            if ((fs::status(executable).permissions() & fs::perms::owner_exec) == fs::perms::none) return {};
#endif
            const auto saved = json::parse(jvav::read_file(program));
            if (saved.at("key").as_string() != key || saved.at("binary").as_string() != file_digest(executable)) return {};
            signature info{saved.at("library").as_bool(), {}};
            if (const auto* edit = saved.as_object().if_contains("edit")) info.edit = read_edit(edit->as_object(), source_size);
            return info;
        } catch (const std::exception&) {
            return {};
        }
    }

    std::optional<project_description> build_script::cached_result(const language_pack& language) {
        if (!guard) return {};
        try {
            const auto state = directory / "state.json";
            const auto result = directory / "result";
            if (!regular(state) || !regular(result)) return {};
            const auto saved = json::parse(jvav::read_file(state));
            if (saved.at("key").as_string() != key) return {};
            bytes = jvav::read_file(result);
            if (saved.at("result").as_string() != digest(bytes)) return {};
            auto project = read_result(language);
            if (always || saved.at("inputs").as_string() != inputs()) return {};
            return project;
        } catch (const std::exception&) {
            // Missing, unreadable or incompatible entries are cache misses.
            return {};
        }
    }

    void build_script::prepare_run() {
        always = false;
        files.clear();
        environment.clear();
        if (!guard) return;
        // Invalidate the old success before any code that can fail or be interrupted.
        fs::remove(directory / "state.json");
        fs::remove(directory / "result");
    }

    void build_script::record_program(const signature& info) const {
        if (!guard) return;
        try {
            json::object state{{"key", key}, {"binary", file_digest(executable)}, {"library", info.library}};
            if (info.edit) state["edit"] = info.edit->to_json();
            jvav::replace_file(directory / "program.json", json::serialize(state));
        } catch (const std::exception&) {
            // Failure to save a cache entry must not prevent the script from running.
        }
    }

    void build_script::record_result(const definitions& defines) const {
        if (!guard) return;
        try {
            json::object state{{"script", script_id}};
            if (!defines.empty()) state["defines"] = json::value_from(defines);
            if (!always) {
                state["key"] = key;
                state["result"] = digest(bytes);
                state["inputs"] = inputs();
            }
            jvav::replace_file(directory / "state.json", json::serialize(state));
        } catch (const std::exception&) {
            // An input may have disappeared or become inaccessible during the run.
        }
    }
}
