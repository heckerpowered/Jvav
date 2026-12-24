#include "git.h"

#include <algorithm>
#include <array>
#include <boost/hash2/sha2.hpp>
#include <fstream>
#include <sstream>

namespace jvav::helicopter {
    namespace {
        constexpr auto package_repository = "https://github.com/heckerpowered/Jvav.git";

        bool commit_id(std::string_view value) {
            return value.size() == 40 && value.find_first_not_of("0123456789abcdef") == value.npos;
        }

        void validate(const git_source& source, bool nested) {
            const std::string_view url = source.url;
            const auto slash = url.find('/', 8);
            const bool remote = url.starts_with("https://") && slash != url.npos && slash > 8 &&
                url.substr(8, slash - 8).find('@') == url.npos;
            const bool local = !nested && url.starts_with("file:///") && !url.starts_with("file:////");
            if ((!remote && !local) || url.size() <= 8 || url.find_first_of("?#\\") != url.npos ||
                std::ranges::any_of(url, [](unsigned char ch) { return ch <= 32 || ch == 127; }))
                throw error(message(msg::heli_git_url));
            const std::string_view rev = source.revision;
            if (rev.empty() || rev.starts_with('-') || rev.starts_with('/') || rev.ends_with('/') ||
                rev.contains("..") || rev.contains("//") || rev.find_first_not_of(
                    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._/-") != rev.npos)
                throw error(message(msg::heli_git_revision, rev));
        }

        // Hash relative filenames and file contents separately. Filesystem
        // timestamps, enumeration order and permissions vary across checkouts.
        std::string checksum(const fs::path& directory) {
            if (!fs::is_directory(directory) || fs::canonical(directory) != directory)
                throw error(message(msg::heli_git_changed, utf8(directory)));
            strings names;
            for (const auto& entry : fs::recursive_directory_iterator(directory)) {
                if (entry.is_symlink() || (!entry.is_directory() && !entry.is_regular_file()))
                    throw error(message(msg::heli_git_files));
                if (entry.is_regular_file()) names.push_back(utf8(entry.path().lexically_relative(directory)));
            }
            std::ranges::sort(names);
            boost::hash2::sha2_256 tree;
            std::array<char, 65536> buffer;
            for (const auto& name : names) {
                std::ifstream file(directory / path_from(name), std::ios::binary);
                boost::hash2::sha2_256 content;
                while (file) {
                    file.read(buffer.data(), buffer.size());
                    content.update(buffer.data(), static_cast<std::size_t>(file.gcount()));
                }
                if (!file.eof() || file.bad()) throw error(message(msg::kdj_open, name));
                const auto digest = content.result();
                tree.update(name.c_str(), name.size() + 1);
                tree.update(digest.data(), digest.size());
            }
            return boost::hash2::to_string(tree.result());
        }

        std::string git(const fs::path& cwd, const strings& args) {
            // A parent Git hook may export GIT_DIR and GIT_INDEX_FILE. Keep
            // fetches isolated from the caller's repository and checkout rules.
            const strings env{
                "GIT_CONFIG_NOSYSTEM=1", "GIT_TERMINAL_PROMPT=0", "GIT_ATTR_NOSYSTEM=1",
#ifdef _WIN32
                "GIT_CONFIG_GLOBAL=NUL"
#else
                "GIT_CONFIG_GLOBAL=/dev/null"
#endif
            };
            return command_output("git", args, cwd, "GIT_", env);
        }

        std::string fetch_commit(const fs::path& root, const std::string& url, const std::string& revision, bool filter_blobs) {
            git(root, {"init", "--quiet", "--template=", "."});
            const auto protocol = url.starts_with("https://") ? "https" : "file";
            strings args{"-c", "protocol.allow=never", "-c", std::string("protocol.") + protocol + ".allow=always",
                "fetch", "--quiet", "--no-tags", "--no-recurse-submodules", "--depth=1"};
            if (filter_blobs) {
                // A named remote lets checkout retrieve just the selected package's blobs later.
                git(root, {"remote", "add", "origin", url});
                git(root, {"config", "--local", "remote.origin.promisor", "true"});
                args.insert(args.end(), {"--filter=blob:none", "--", "origin", revision});
            } else args.insert(args.end(), {"--", url, revision});
            git(root, args);
            auto commit = git(root, {"rev-parse", "--verify", "FETCH_HEAD^{commit}"});
            while (!commit.empty() && (commit.back() == '\r' || commit.back() == '\n')) commit.pop_back();
            if (!commit_id(commit) || (commit_id(revision) && commit != revision)) throw error(message(msg::heli_git_revision, revision));
            return commit;
        }
    }

    git_source named_package(const std::string& name, const std::string& revision) {
        require_package_name(name);
        return {package_repository, revision, name};
    }

    strings list_packages(const std::string& revision) {
        validate({package_repository, revision, {}}, false);
        temporary_directory stage;
        const auto commit = fetch_commit(stage.path(), package_repository, revision, true);
        std::istringstream files(git(stage.path(), {"ls-tree", "-r", "--name-only", commit, "--", "packages/"}));
        strings names;
        for (std::string path; std::getline(files, path);) {
            if (!path.starts_with("packages/") || !path.ends_with("/build.jvav")) continue;
            const auto directory = path_from(path).parent_path();
            if (directory.parent_path() != "packages") continue;
            const auto name = utf8(directory.filename());
            require_package_name(name);
            names.push_back(name);
        }
        return names;
    }

    fs::path git_packages::directory(const git_checkout& checkout) const {
        auto key = checkout.source.url + "\n" + checkout.source.revision + "\n" + checkout.commit;
        if (!checkout.source.package.empty()) key += "\npackages/" + checkout.source.package;
        boost::hash2::sha2_256 hash;
        hash.update(key.data(), key.size());
        return cache / boost::hash2::to_string(hash.result());
    }

    git_checkout git_packages::fetch(const git_source& source, const git_checkout* pin) {
        const auto& revision = pin ? pin->commit : source.revision;
        ensure_directory(cache.parent_path());
        ensure_directory(cache);
        temporary_directory stage(cache);
        const auto& root = stage.path();
        const bool named = !source.package.empty();
        const auto commit = fetch_commit(root, source.url, revision, named);

        // Materialize only regular tracked files. The Git database stays in
        // the temporary directory and is never part of the package.
        const auto prefix = "packages/" + source.package;
        strings listing{"ls-tree", "-r", commit};
        if (named) listing.insert(listing.end(), {"--", prefix + "/"});
        const auto files = git(root, listing);
        if (named && files.empty()) throw error(message(msg::heli_package_missing, source.package, revision));
        for (std::size_t pos = 0; pos < files.size();) {
            if (files.compare(pos, 7, "100644 ") && files.compare(pos, 7, "100755 "))
                throw error(message(msg::heli_git_files));
            const auto end = files.find('\n', pos);
            if (end == files.npos) throw error(message(msg::heli_git_files));
            pos = end + 1;
        }
        const auto worktree = root / "source";
        fs::create_directory(worktree);
        strings args{"--git-dir=" + utf8(root / ".git"), "--work-tree=" + utf8(worktree), "-c", "core.autocrlf=false"};
        if (named) {
            args.insert(args.end(), {"-c", "protocol.allow=never", "-c", "protocol.https.allow=always",
                "checkout", "--quiet", commit, "--", prefix + "/"});
        } else args.insert(args.end(), {"checkout", "--quiet", "--detach", commit});
        git(worktree, args);
        const auto tree = named ? worktree / path_from(prefix) : worktree;
        if (named && (!fs::is_regular_file(tree / "build.jvav") || !fs::is_directory(tree / "src")))
            throw error(message(msg::heli_package_invalid, source.package));
        git_checkout checkout{source, commit, checksum(tree)};
        const auto destination = directory(checkout);
        if (pin && checkout.checksum != pin->checksum) throw error(message(msg::heli_git_checksum, source.url, commit));
        // Another locked build may have populated the same cache entry.
        if (!fs::exists(destination)) {
            std::error_code ec;
            fs::rename(tree, destination, ec);
            if (!ec) return checkout;
            if (!fs::exists(destination)) throw fs::filesystem_error("rename", tree, destination, ec);
        }
        if (checksum(destination) != checkout.checksum) throw error(message(msg::heli_git_changed, utf8(destination)));
        return checkout;
    }

    std::optional<git_checkout> git_packages::restore(const git_source& source, bool nested) {
        validate(source, nested);
        if (!source.package.empty() && source != named_package(source.package, source.revision))
            throw error(message(msg::heli_stale));
        if (auto found = resolved.find(source); found != resolved.end()) return found->second;
        const auto& pinned = lock.pins;
        const auto pin = pinned.find(source);
        if (options.locked && pin == pinned.end()) throw error(message(msg::heli_stale));
        if (pin != pinned.end()) {
            const auto path = directory(pin->second);
            if (!commit_id(pin->second.commit) || (commit_id(source.revision) && source.revision != pin->second.commit))
                throw error(message(msg::heli_stale));
            if (fs::exists(path)) {
                if (checksum(path) != pin->second.checksum) throw error(message(msg::heli_git_changed, utf8(path)));
                resolved.emplace(source, pin->second);
                return pin->second;
            }
        }
        if (options.allow_missing) return {};
        if (options.read_only || options.offline) throw error(message(msg::heli_git_missing, source.url, source.revision));
        const auto checkout = fetch(source, pin == pinned.end() ? nullptr : &pin->second);
        resolved.emplace(source, checkout);
        return checkout;
    }
}
