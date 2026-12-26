#include "projects.h"

#ifndef _WIN32
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace jvav::lakers {
    namespace {
        // Keep test identities separate from source trees, disposable build caches and system trust stores.
        fs::path signing_directory(const fs::path& root) {
#ifdef _WIN32
            auto base = path_from(environment("LOCALAPPDATA"));
#else
            auto base = path_from(environment("HOME"));
#ifdef __APPLE__
            if (base.is_absolute()) base /= "Library/Application Support";
#else
            auto data = path_from(environment("XDG_DATA_HOME"));
            if (data.is_absolute()) base = data;
            else if (base.is_absolute()) base /= ".local/share";
#endif
#endif
            if (!base.is_absolute()) throw error(message(msg::lakers_sign_home));
            fs::create_directories(base);
            base = fs::canonical(base);
            for (auto parent = base; ; parent = parent.parent_path()) {
                if (fs::equivalent(parent, root)) throw error(message(msg::lakers_sign_workspace));
                if (parent == parent.root_path()) break;
            }
            const auto directory = base / "jvav-test-signing";
#ifdef _WIN32
            // Inherit the current user's LocalAppData ACL.
            ensure_directory(directory);
#else
            struct stat info{};
            if ((::mkdir(directory.c_str(), 0700) && errno != EEXIST) ||
                ::lstat(directory.c_str(), &info) || !S_ISDIR(info.st_mode) ||
                info.st_uid != ::geteuid() || (info.st_mode & (S_IRWXG | S_IRWXO)))
                throw error(message(msg::lakers_sign_private, utf8(directory)));
#endif
            return directory;
        }

        void create_identity(const fs::path& directory) {
            temporary_directory fresh(directory.parent_path());
            const auto& path = fresh.path();
            create_file(path / "request.cnf", R"([req]
prompt = no
distinguished_name = subject
x509_extensions = extensions
[subject]
CN = Jvav Driver Test
[extensions]
basicConstraints = critical,CA:FALSE
keyUsage = critical,digitalSignature
extendedKeyUsage = codeSigning
subjectKeyIdentifier = hash
)");
            command_output("openssl", {"req", "-batch", "-newkey", "rsa:2048", "-nodes", "-x509", "-sha256", "-days", "365", "-config", "request.cnf", "-keyout", "key.pem", "-out", "certificate.pem"}, path, "OPENSSL_", {});
#ifndef _WIN32
            fs::permissions(path / "key.pem", fs::perms::owner_read | fs::perms::owner_write);
#endif
            fs::remove(path / "request.cnf");
            fs::rename(path, directory);
        }

        fs::path certificate_for(fs::path driver) {
            return driver.replace_extension(".cer");
        }
    }

    void test_sign_driver(const fs::path& root, const fs::path& driver) {
        const auto store = signing_directory(root);
        const auto id = script_digest(utf8(fs::canonical(root)) + '\0' + utf8(driver.stem()));
        const auto identity = store / id;
        if (!fs::exists(fs::symlink_status(identity))) create_identity(identity);
        if (!fs::is_directory(fs::symlink_status(identity)) || fs::canonical(identity) != identity ||
            !fs::is_regular_file(fs::symlink_status(identity / "key.pem")) ||
            !fs::is_regular_file(fs::symlink_status(identity / "certificate.pem")))
            throw error(message(msg::lakers_sign_identity, utf8(identity)));

        // Use relative ASCII paths even when a host tool cannot open a Unicode project path.
        // Only the public certificate and verified image leave the private directory.
        temporary_directory work(identity);
        const auto& path = work.path();
        fs::copy_file(driver, path / "input.sys");
        try {
            command_output("openssl", {"x509", "-in", "../certificate.pem", "-outform", "DER", "-out", "public.cer"}, path, "OPENSSL_", {});
            command_output("osslsigncode", {"sign", "-certs", "../certificate.pem", "-key", "../key.pem", "-h", "sha256", "-in", "input.sys", "-out", "signed.sys"}, path, "OPENSSL_", {});
            const auto fingerprint = "sha256:" + file_digest(path / "public.cer");
            command_output("osslsigncode", {"verify", "-CAfile", "../certificate.pem", "-require-leaf-hash", fingerprint, "-in", "signed.sys"}, path, "OPENSSL_", {});
        } catch (const error& failure) {
            throw error(message(msg::lakers_sign_failed, utf8(identity), failure.what()));
        }
        fs::copy_file(path / "public.cer", certificate_for(driver));
        fs::copy_file(path / "signed.sys", driver, fs::copy_options::overwrite_existing);
    }

    void publish_driver(const fs::path& output, const fs::path& program, bool signed_image) {
        const auto certificate = certificate_for(output);
        const auto installed = certificate_for(program);
        const auto backup = output.parent_path() / "certificate.backup";
        const auto status = fs::symlink_status(installed);
        const bool previous = fs::is_regular_file(status);
        if (fs::exists(status) && !previous) throw error(message(msg::kdj_create, utf8(installed)));
        // Publish the image last. An unsigned rebuild also retires the old certificate.
        bool replaced = false;
        if (previous) fs::rename(installed, backup);
        try {
            if (signed_image) {
                fs::rename(certificate, installed);
                replaced = true;
            }
            fs::rename(output, program);
        } catch (...) {
            if (previous) fs::rename(backup, installed);
            else if (replaced) fs::remove(installed);
            throw;
        }
    }
}
