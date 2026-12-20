#include "toolchain.h"

#include <boost/nowide/convert.hpp>
#include <boost/nowide/cstdio.hpp>
#include <cstdio>
#include <fstream>
#include <random>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace jvav {
    std::string utf8(const fs::path& path) {
        const auto bytes = path.generic_u8string();
        return { reinterpret_cast<const char*>(bytes.data()), bytes.size() };
    }

    fs::path path_from(std::string_view value) {
        if (value.find('\0') != value.npos) throw error(message(msg::kdj_invalid_path));
#ifdef _WIN32
        return boost::nowide::widen(std::string(value));
#else
        return fs::path(value);
#endif
    }

    std::string text(const json::value& value) {
        return json::value_to<std::string>(value);
    }

    std::string read_file(const fs::path& file) {
        std::ifstream input(file, std::ios::binary);
        if (!input) throw error(message(msg::kdj_open, utf8(file)));
        input.exceptions(std::ios::badbit);
        return { std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>() };
    }

    static bool sync_file(std::FILE* file) {
        if (std::fflush(file)) return false;
#ifdef _WIN32
        return ::_commit(::_fileno(file)) == 0;
#else
        return ::fsync(::fileno(file)) == 0;
#endif
    }

    static void write_new(const fs::path& file, std::string_view data, bool sync) {
        auto* out = boost::nowide::fopen(utf8(file).c_str(), "wbx");
        if (!out) throw error(message(msg::kdj_create, utf8(file)));
        const auto written = std::fwrite(data.data(), 1, data.size(), out);
        const bool complete = written == data.size() && (!sync || sync_file(out));
        if (std::fclose(out) || !complete) {
            std::error_code ignored;
            fs::remove(file, ignored);
            throw error(message(msg::kdj_write, utf8(file)));
        }
    }

    void create_file(const fs::path& file, std::string_view data) {
        write_new(file, data, false);
    }

    void replace_file(const fs::path& file, std::string_view data) {
        if (fs::is_symlink(file)) throw error(message(msg::kdj_symlink, utf8(file)));
        temporary_directory stage(file.parent_path());
        const auto next = stage.path() / "next";
        write_new(next, data, true);
        if (fs::exists(file)) fs::permissions(next, fs::status(file).permissions() & fs::perms::all);
        fs::rename(next, file);
    }

    void ensure_directory(const fs::path& directory) {
        fs::create_directory(directory);
        if (fs::is_symlink(directory) || fs::canonical(directory) != directory)
            throw error(message(msg::kdj_redirect, utf8(directory)));
    }

    fs::path state_directory(const fs::path& root) {
        auto directory = root / ".lakers";
        ensure_directory(directory);
        return directory;
    }

    temporary_directory::temporary_directory(const fs::path& parent) {
        std::random_device random;
        do {
            directory = parent / ("jvav-" + std::to_string(random()) + "-" + std::to_string(random()));
        } while (!fs::create_directory(directory));
#ifndef _WIN32
        fs::permissions(directory, fs::perms::owner_all);
#endif
    }

    temporary_directory::~temporary_directory() {
        std::error_code ignored;
        fs::remove_all(directory, ignored);
    }

    workspace_lock::workspace_lock(const fs::path& path) {
#ifdef _WIN32
        handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle != INVALID_HANDLE_VALUE) return;
#else
        descriptor = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (descriptor >= 0) {
            if (::flock(descriptor, LOCK_EX | LOCK_NB) == 0) return;
            ::close(descriptor);
        }
#endif
        throw error(message(msg::kdj_lock, utf8(path)));
    }

    workspace_lock::~workspace_lock() {
#ifdef _WIN32
        CloseHandle(handle);
#else
        ::close(descriptor);
#endif
    }
}
