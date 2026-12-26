#include "resolver.h"

#include <project_target.h>
#include <regex>

namespace jvav::helicopter {
    namespace {
        bool valid_library(const std::string& name, std::string_view os) {
            static const std::regex windows(R"([A-Za-z0-9_][A-Za-z0-9_.+-]*\.dll)", std::regex::icase);
            static const std::regex device(R"((con|prn|aux|nul|com[0-9]|lpt[0-9])\..*)", std::regex::icase);
            static const std::regex linux_library(R"(lib[A-Za-z0-9_.+-]+\.so(\.[0-9]+)*)");
            static const std::regex darwin(R"(lib[A-Za-z0-9_.+-]+\.dylib)");
            if (os == "windows") return std::regex_match(name, windows) && !std::regex_match(name, device);
            if (os == "linux") return std::regex_match(name, linux_library);
            return os == "darwin" && std::regex_match(name, darwin);
        }

        bool valid_source(const json::value& source) {
            if (!source.is_object()) return false;
            const auto& fields = source.as_object();
            const auto* url = fields.if_contains("url");
            const auto* digest = fields.if_contains("sha256");
            const auto* member = fields.if_contains("member");
            if (fields.size() != 3 || !url || !digest || !member) return false;
            if (!url->is_string() || !digest->is_string() || !member->is_string()) return false;
            static const std::regex archive(R"(https://[A-Za-z0-9.-]+(:[0-9]+)?/[A-Za-z0-9_./%+-]+\.(zip|tar\.gz))");
            static const std::regex path(R"(([A-Za-z0-9_][A-Za-z0-9_.+-]*/)*[A-Za-z0-9_][A-Za-z0-9_.+-]*)");
            const auto hash = text(*digest);
            return hash.size() == 64 && hash.find_first_not_of("0123456789abcdef") == hash.npos &&
                std::regex_match(text(*url), archive) && std::regex_match(text(*member), path);
        }

        fs::path restore_archive(const fs::path& directory, const json::value& source, const std::string& name, const std::string& target, bool offline) {
            const auto url = text(source.at("url"));
            const auto digest = text(source.at("sha256"));
            const auto archive = directory / (digest + (url.ends_with(".zip") ? ".zip" : ".tgz"));
            const auto status = fs::symlink_status(archive);
            if (fs::exists(status)) {
                if (!fs::is_regular_file(status) || file_digest(archive) != digest)
                    throw error(message(msg::heli_runtime_checksum, utf8(archive)));
                return archive;
            }
            if (offline) throw error(message(msg::heli_runtime_missing, name, target));
            temporary_directory stage(directory);
            const auto download = stage.path() / "download";
            invoke("curl", {"--disable", "--fail", "--silent", "--show-error", "--location", "--globoff", "--proto", "=https", "--proto-redir", "=https", "--connect-timeout", "30", "--output", "download", "--", url}, stage.path());
            if (file_digest(download) != digest) throw error(message(msg::heli_runtime_checksum, url));
            fs::rename(download, archive);
            return archive;
        }

        std::string extract(const runtime_file& file) {
            const auto& archive = file.archive;
            // Read only the selected member on stdout. Archive paths never become output paths.
#ifdef __linux__
            if (archive.extension() == ".zip")
                return command_output("unzip", {"-p", utf8(archive.filename()), file.member}, archive.parent_path(), "UNZIP", {});
#endif
            return command_output("tar", {"-xOf", utf8(archive.filename()), file.member}, archive.parent_path(), "TAR_", {});
        }
    }

    json::object read_runtimes(const fs::path& root) {
        const auto path = root / "runtimes.json";
        const auto status = fs::symlink_status(path);
        if (!fs::exists(status)) return {};
        auto invalid = [&] { return error(message(msg::heli_runtime_manifest, utf8(path))); };
        if (!fs::is_regular_file(status)) throw invalid();
        boost::system::error_code ec;
        auto manifest = json::parse(read_file(path), ec);
        if (ec || !manifest.is_object()) throw invalid();
        for (const auto& [key, libraries] : manifest.as_object()) {
            const std::string platform(key);
            const auto target = mamba::native_project_target(platform);
            if (target.os.empty() || target.name() != platform || !libraries.is_object()) throw invalid();
            for (const auto& [name, source] : libraries.as_object())
                if (!valid_library(std::string(name), target.os) || !valid_source(source)) throw invalid();
        }
        return std::move(manifest.as_object());
    }

    void install_runtimes(resolution& graph, bool offline) {
        const auto& target = graph.build.target;
        if (target.empty() || !graph.build.emit.empty() || text(graph.root.description.at("kind")) != "application") return;
        std::map<std::string, const json::value*> selected;
        std::set<std::string> filenames;
        for (const auto& [package, item] : graph.packages) {
            const auto* libraries = item.runtimes.if_contains(target);
            if (!libraries) continue;
            for (const auto& [key, source] : libraries->as_object()) {
                const std::string name(key);
                if (selected.contains(name) && *selected.at(name) == source) continue;
                auto filename = name;
                for (char& c : filename) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                if (!filenames.insert(filename).second) throw error(message(msg::heli_runtime_conflict, name, target));
                selected.emplace(name, &source);
            }
        }
        if (selected.empty()) return;
        const auto directory = state_directory(graph.root.root) / "runtimes";
        ensure_directory(directory);
        for (const auto& [name, source] : selected) {
            auto archive = restore_archive(directory, *source, name, target, offline);
            graph.runtimes.emplace(name, runtime_file{std::move(archive), text(source->at("member"))});
        }
    }

    void resolution::stage_runtimes(const fs::path& directory) const {
        for (const auto& [name, file] : runtimes) {
            const auto bytes = extract(file);
            if (bytes.empty()) throw error(message(msg::heli_runtime_member, file.member, utf8(file.archive)));
            create_file(directory / name, bytes);
        }
    }
}
