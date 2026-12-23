#pragma once

#include <code_analysis/compilation.h>

namespace mamba {
    std::string_view visibility_spelling(member_visibility visibility);

    struct inaccessible_member {
        type_symbol owner;
        member_visibility visibility;
    };

    // Access is determined at the lexical call site. Extension methods and
    // nested closures retain that site even when binding a generated body.
    struct member_access_scope {
        const compilation_context& context;
        const compilation_unit_result& file;
        std::string_view source;
        std::optional<symbol_id> caller;
        source_span access_owner;
        type_symbol implicit_owner = type_symbol::error;

        bool allows(member_visibility visibility, std::size_t owner_file, source_span owner, std::span<const friend_declaration> friends, type_symbol receiver = type_symbol::error) const;
        bool allows(const native_type& record, std::size_t field, type_symbol receiver) const;
        bool allows(symbol_id method, type_symbol receiver = type_symbol::error) const;
        std::optional<inaccessible_member> denied(type_symbol type, lifetime_operation operation) const;

    private:
        type_symbol enclosing_type() const;
        bool is_friend(const friend_declaration& grant, std::size_t owner_file) const;
    };
}
