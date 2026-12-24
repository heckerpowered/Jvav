#include "toolchain.h"
#include <project_target.h>

#include <boost/hash2/sha2.hpp>
#include <array>
#include <fstream>
#ifndef _WIN32
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace jvav {
    namespace {
        fs::path user_cache() {
#ifdef _WIN32
            return path_from(environment("LOCALAPPDATA"));
#else
            auto base = path_from(environment("XDG_CACHE_HOME"));
            if (base.is_absolute()) return base;
            auto home = path_from(environment("HOME"));
#ifdef __APPLE__
            return home / "Library" / "Caches";
#else
            return home / ".cache";
#endif
#endif
        }

        bool private_directory(const fs::path& path, bool create) {
#ifdef _WIN32
            if (create) fs::create_directory(path);
            return fs::is_directory(fs::symlink_status(path)) && fs::canonical(path) == path;
#else
            if (create && ::mkdir(path.c_str(), 0700) && errno != EEXIST) return false;
            struct stat info{};
            return ::lstat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode) &&
                info.st_uid == ::geteuid() && !(info.st_mode & (S_IWGRP | S_IWOTH));
#endif
        }
    }

    fs::path script_cache_directory(const fs::path& workspace, bool create) {
        auto base = user_cache();
        if (!base.is_absolute()) return {};
        if (create) fs::create_directories(base);
        if (!fs::is_directory(base)) return {};
        base = fs::canonical(base);
        const auto scripts = base / "jvav-build-scripts";
        const auto project = scripts / script_digest(utf8(fs::canonical(workspace)));
        if (!private_directory(scripts, create) || !private_directory(project, create)) return {};
        return project;
    }

    std::string script_digest(std::string_view source) {
        boost::hash2::sha2_256 hash;
        hash.update(source.data(), source.size());
        return boost::hash2::to_string(hash.result());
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

    fs::path script_cache_entry(const fs::path& cache, const fs::path& package, std::string_view profile) {
        const auto id = utf8(fs::canonical(package)) + '\0' + mamba::host_project_target.name() + '\0' + std::string(profile);
        return cache / "entries" / script_digest(id);
    }

    json::object cached_script_defines(const fs::path& workspace, const fs::path& package, std::string_view profile) {
        try {
            const auto cache = script_cache_directory(workspace, false);
            if (cache.empty()) return {};
            const auto file = script_cache_entry(cache, package, profile) / "state.json";
            if (!fs::is_regular_file(fs::symlink_status(file)) || fs::canonical(file) != file) return {};
            const auto state = json::parse(read_file(file));
            const auto* values = state.as_object().if_contains("defines");
            if (!values || state.at("script").as_string() != script_digest(read_file(package / "build.jvav"))) return {};
            return values->as_object();
        } catch (const std::exception&) {
            return {};
        }
    }

    void clean_script_cache(const fs::path& workspace) {
        const auto directory = script_cache_directory(workspace, false);
        if (directory.empty()) return;
        workspace_lock guard(directory / "scripts.lock");
        fs::remove_all(directory / "entries");
    }
}
