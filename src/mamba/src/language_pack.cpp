#include <language_pack.h>
#include <messages.h>

#include <cstdlib>
#include <stdexcept>
#include <utility>
#include <vector>

#ifndef __EMSCRIPTEN__
#include <fast_io.h>
#endif

namespace mamba {
    namespace {
#include <builtin_packs.inc>

        struct fragment {
            std::string literal;
            unsigned char slot;
        };

        struct invalid_pack {};

        // Decode little-endian lengths without alignment or host byte-order assumptions.
        fragment read_fragment(std::string_view& input) {
            if (input.size() < 3) throw invalid_pack{};
            const auto low = static_cast<unsigned char>(input[0]);
            const auto high = static_cast<unsigned char>(input[1]);
            const std::size_t length = low + 256u * high;
            const auto slot = static_cast<unsigned char>(input[2]);
            input.remove_prefix(3);
            if (length > input.size()) throw invalid_pack{};
            const auto literal = input.substr(0, length);
            if (literal.find('\0') != std::string_view::npos) throw invalid_pack{};
            input.remove_prefix(length);
            return { std::string(literal), slot };
        }
    } // namespace

    struct language_pack::catalog {
        std::vector<fragment> fragments;

        explicit catalog(std::string_view input) {
            constexpr std::string_view header(pack_header, sizeof(pack_header) - 1);
            if (!input.starts_with(header)) throw invalid_pack{};
            input.remove_prefix(header.size());
            for (const auto arity : arities) {
                std::array<bool, 256> used{};
                for (unsigned i = 0; i <= arity; ++i) {
                    auto part = read_fragment(input);
                    if (part.slot > arity || used[part.slot] || (part.slot == 0) != (i == arity)) throw invalid_pack{};
                    used[part.slot] = true;
                    fragments.push_back(std::move(part));
                }
            }
            if (!input.empty()) throw invalid_pack{};
        }
    };

    language_pack::language_pack(std::string_view bytes) : entries(std::make_shared<catalog>(bytes)) {}

    language_pack::language_pack() {
        static const language_pack chinese(std::string_view(chinese_pack, sizeof(chinese_pack) - 1));
        entries = chinese.entries;
    }

    std::optional<language_pack> language_pack::for_locale(std::string_view locale) {
        auto primary = locale.substr(0, locale.find_first_of("-_.@"));
        if (primary == "C" || primary == "POSIX") primary = "en";
        if (primary.size() != 2) return std::nullopt;
        const auto matches = [](char c, char lower) { return c == lower || c == lower - 'a' + 'A'; };
        if (matches(primary[0], 'z') && matches(primary[1], 'h')) return language_pack{};
        if (!matches(primary[0], 'e') || !matches(primary[1], 'n')) return std::nullopt;
        static const language_pack english(std::string_view(english_pack, sizeof(english_pack) - 1));
        return english;
    }

    language_pack language_pack::from_environment() {
        for (const auto* variable : { "LC_ALL", "LC_MESSAGES", "LANG" }) {
            const auto* value = std::getenv(variable);
            if (!value || !*value) continue;
            if (auto selected = for_locale(value)) return *selected;
            return *for_locale("en");
        }
        return {};
    }

    language_pack language_pack::select_locale(std::string_view locale) const {
        if (locale == "auto") return from_environment();
        if (auto selected = for_locale(locale)) return *selected;
        throw std::invalid_argument((*this)(msg::unknown_locale, locale));
    }

    language_pack language_pack::load(const char* path) const {
#ifdef __EMSCRIPTEN__
        // The web compiler uses the embedded catalogs and has no file system.
        throw std::runtime_error((*this)(msg::pack_open, path));
#else
        try {
            fast_io::native_file_loader mapping(fast_io::mnp::os_c_str(path));
            if (mapping.empty()) throw invalid_pack{};
            return language_pack(std::string_view(mapping.data(), mapping.size()));
        } catch (const invalid_pack&) {
            throw std::invalid_argument((*this)(msg::invalid_pack, path));
        } catch (fast_io::error) {
            throw std::runtime_error((*this)(msg::pack_open, path));
        }
#endif
    }

    const char* language_pack::operator()(message_id<0> id) const {
        return entries->fragments.at(id.first).literal.c_str();
    }

    std::string language_pack::render(std::size_t first, std::span<const std::string_view> arguments) const {
        std::string result;
        for (std::size_t i = 0; i <= arguments.size(); ++i) {
            const auto& part = entries->fragments.at(first + i);
            result.append(part.literal);
            if (part.slot == 0) return result;
            if (part.slot > arguments.size()) break;
            result.append(arguments[part.slot - 1]);
        }
        throw std::invalid_argument("invalid message ID");
    }
} // namespace mamba
