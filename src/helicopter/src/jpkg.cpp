#include "resolver.h"

#include <boost/crc.hpp>
#include <cstdint>
#include <regex>

namespace jvav::helicopter {
    namespace {
        using entries = std::map<std::string, std::string>;

        error invalid_package() { return error(message(msg::heli_archive_invalid)); }

        // Version 1 uses a reproducible ZIP32 subset. Store regular files in name
        // order with fixed timestamps and no platform-specific extra fields.
        void append(std::string& output, std::size_t value, unsigned width) {
            for (unsigned i = 0; i < width; ++i) {
                output.push_back(static_cast<char>(value & 255));
                value >>= 8;
            }
            if (value) throw invalid_package();
        }

        std::string encode_archive(const entries& files) {
            std::string output, directory;
            for (const auto& [name, bytes] : files) {
                boost::crc_32_type crc;
                crc.process_bytes(bytes.data(), bytes.size());
                std::string header;
                append(header, 20, 2);
                append(header, 0x0800, 2); // UTF-8
                append(header, 0, 2); // stored
                append(header, 0x00210000, 4); // 1980-01-01
                append(header, crc.checksum(), 4);
                append(header, bytes.size(), 4);
                append(header, bytes.size(), 4);
                append(header, name.size(), 2);
                append(header, 0, 2);

                append(directory, 0x02014b50, 4);
                append(directory, 20, 2);
                directory += header;
                directory.append(10, '\0');
                append(directory, output.size(), 4);
                directory += name;

                append(output, 0x04034b50, 4);
                output += header;
                output += name;
                output += bytes;
            }
            const auto offset = output.size();
            output += directory;
            append(output, 0x06054b50, 4);
            output.append(4, '\0');
            append(output, files.size(), 2);
            append(output, files.size(), 2);
            append(output, directory.size(), 4);
            append(output, offset, 4);
            append(output, 0, 2);
            return output;
        }

        bool source_file(std::string_view name) {
            if (!name.starts_with("src/") || !name.ends_with(".jvav")) return false;
            static const std::regex device(R"((con|prn|aux|nul|com[0-9]|lpt[0-9])(\..*)?)", std::regex::icase);
            while (!name.empty()) {
                const auto slash = name.find('/');
                const auto part = name.substr(0, slash);
                if (part.empty() || part.back() == '.' || part.back() == ' ' || part.find_first_of("\\:\"<>|?*") != part.npos ||
                    std::regex_match(std::string(part), device)) return false;
                for (unsigned char c : part) if (c < 32) return false;
                if (slash == name.npos) break;
                name.remove_prefix(slash + 1);
            }
            return true;
        }

        void validate(const entries& files) {
            if (!files.contains("manifest.json") || !files.contains("build.jvav")) throw invalid_package();
            bool sources = false;
            std::set<std::string> seen;
            for (const auto& [name, bytes] : files) {
                if (name == "manifest.json" || name == "build.jvav" || name == "runtimes.json" || name == "README.md" || name == "LICENSE") continue;
                if (!source_file(name)) throw invalid_package();
                auto folded = name;
                for (auto& c : folded) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                if (!seen.insert(folded).second) throw invalid_package();
                sources = true;
            }
            if (!sources) throw invalid_package();
        }

        entries decode_archive(std::string_view archive) {
            auto remaining = archive;
            auto take = [&](std::size_t count) {
                if (count > remaining.size()) throw invalid_package();
                auto part = remaining.substr(0, count);
                remaining.remove_prefix(count);
                return part;
            };
            auto number = [&](unsigned width) {
                auto data = take(width);
                std::size_t result = 0;
                while (width) result = (result << 8) | static_cast<unsigned char>(data[--width]);
                return result;
            };
            entries files;
            while (number(4) == 0x04034b50) {
                take(14);
                const auto size = number(4);
                take(4);
                const auto length = number(2);
                if (number(2) != 0) throw invalid_package();
                const auto name = take(length);
                if (!files.emplace(name, take(size)).second) throw invalid_package();
            }
            validate(files);
            // Check the directory, checksums, flags and sizes before writing any file.
            if (encode_archive(files) != archive) throw invalid_package();
            return files;
        }

        void check_cache(const fs::path& root, const entries& files) {
            if (!fs::is_directory(fs::symlink_status(root)) || fs::canonical(root) != root) throw invalid_package();
            std::size_t count = 0;
            for (const auto& item : fs::recursive_directory_iterator(root)) {
                if (item.is_symlink()) throw invalid_package();
                if (item.is_directory()) continue;
                const auto it = files.find(utf8(item.path().lexically_relative(root)));
                if (!item.is_regular_file() || it == files.end() || read_file(item.path()) != it->second)
                    throw error(message(msg::heli_archive_cache, utf8(root)));
                ++count;
            }
            if (count != files.size()) throw error(message(msg::heli_archive_cache, utf8(root)));
        }
    }

    fs::path pack(const fs::path& root, build_options build, const fs::path& output_directory) {
        build.workspace = root;
        auto item = load(root, build);
        if (build.product.empty()) {
            if (const auto* products = item.description.if_contains("products")) {
                for (const auto& [name, kind] : products->as_object()) {
                    if (text(kind) != "library") continue;
                    if (!build.product.empty()) throw error(message(msg::heli_pack_library));
                    build.product = std::string(name);
                }
                if (!build.product.empty() && item.name != build.product) item = load(root, build);
            }
        }
        if (text(item.description.at("kind")) != "library") throw error(message(msg::heli_pack_library));
        require_package_name(item.name);
        for (const auto& source : item.sources)
            if (!std::holds_alternative<git_source>(source)) throw error(message(msg::heli_pack_local));
        const auto base = item.source_root();
        json::object manifest{{"format", 1}, {"name", item.name}, {"version", item.version}, {"grouped", base != root}};
        for (const auto key : {"description", "license"})
            if (const auto* value = item.description.if_contains(key)) manifest[key] = *value;
        entries files{{"manifest.json", json::serialize(manifest) + "\n"}, {"build.jvav", item.script}};
        for (const auto& entry : item.description.at("sources").as_array()) {
            const auto path = path_from(text(entry));
            if (fs::canonical(path) != path || !fs::is_regular_file(path) || path.extension() != ".jvav") throw invalid_package();
            files.emplace(utf8(path.lexically_relative(base)), read_file(path));
        }
        read_runtimes(base);
        for (const auto name : {"runtimes.json", "README.md", "LICENSE"}) {
            auto path = base / name;
            if (!fs::exists(path) && base != root && std::string_view(name) != "runtimes.json") path = root / name;
            if (fs::is_regular_file(fs::symlink_status(path))) files.emplace(name, read_file(path));
        }
        validate(files);
        const auto output = output_directory.empty() ? state_directory(root) / "packages" : fs::weakly_canonical(output_directory);
        if (!output_directory.empty()) fs::create_directories(output);
        ensure_directory(output);
        const auto file = output / (item.name + "-" + item.version + ".jpkg");
        replace_file(file, encode_archive(files));
        return file;
    }

    fs::path archive_directory(const fs::path& workspace, const std::string& checksum) {
        if (checksum.size() != 64 || checksum.find_first_not_of("0123456789abcdef") != checksum.npos) throw invalid_package();
        return workspace / ".lakers" / "jpkg" / checksum;
    }

    std::optional<package_archive> restore_archive(const fs::path& file, const request& options, const locked_dependencies& lock) {
        if (!fs::is_regular_file(file)) {
            if (options.allow_missing) return {};
            throw error(message(msg::kdj_open, utf8(file)));
        }
        const auto bytes = read_file(file);
        const auto digest = script_digest(bytes);
        const auto pin = lock.archives.find(file);
        if (options.locked && (pin == lock.archives.end() || pin->second != digest)) throw error(message(msg::heli_stale));
        const auto directory = archive_directory(options.build.workspace, digest);
        if (options.read_only && !fs::exists(directory)) {
            if (options.allow_missing) return {};
            throw error(message(msg::heli_archive_cache, utf8(directory)));
        }
        auto files = decode_archive(bytes);
        const auto manifest = json::parse(files.at("manifest.json"));
        if (manifest.at("format").as_int64() != 1) throw invalid_package();
        package_archive result{file, digest, text(manifest.at("name")), text(manifest.at("version")), manifest.at("grouped").as_bool()};
        require_package_name(result.name);
        if (result.grouped) {
            entries grouped;
            for (auto& [name, data] : files)
                grouped.emplace(name.starts_with("src/") || name == "runtimes.json" ? result.name + "/" + name : name, std::move(data));
            files = std::move(grouped);
        }
        if (!fs::exists(directory)) {
            ensure_directory(state_directory(options.build.workspace) / "jpkg");
            temporary_directory stage(directory.parent_path());
            for (const auto& [name, data] : files) {
                const auto path = stage.path() / path_from(name);
                fs::create_directories(path.parent_path());
                create_file(path, data);
            }
            fs::rename(stage.path(), directory);
        }
        check_cache(directory, files);
        return result;
    }
}
