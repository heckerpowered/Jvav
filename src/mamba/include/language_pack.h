#pragma once

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace mamba {
    // The catalog compiler assigns each message a range of Arity + 1 fragments.
    template<std::size_t Arity>
    struct message_id {
        std::size_t first;
    };

    // Immutable and shared across workers. The default preserves the Chinese
    // diagnostics of clients that do not request a language.
    class language_pack {
    public:
        language_pack();
        static std::optional<language_pack> for_locale(std::string_view locale);
        static language_pack from_environment();

        // Resolve --locale, including "auto". Report unsupported tags in this pack.
        [[nodiscard]] language_pack select_locale(std::string_view locale) const;

        // Load a complete binary catalog. The file can be released after return.
        // Errors are reported in the language of the current pack.
        [[nodiscard]] language_pack load(const char* path) const;

        // Parameterless messages borrow storage from this pack.
        [[nodiscard]] const char* operator()(message_id<0> id) const;

        template<std::size_t Arity, typename... Args>
        requires (Arity > 0 && sizeof...(Args) == Arity)
        [[nodiscard]] std::string operator()(message_id<Arity> id, const Args&... args) const {
            const std::array<std::string_view, Arity> values{args...};
            return render(id.first, values);
        }

    private:
        struct catalog;
        std::shared_ptr<const catalog> entries;

        explicit language_pack(std::string_view bytes);
        std::string render(std::size_t first, std::span<const std::string_view> arguments) const;
    };
} // namespace mamba
