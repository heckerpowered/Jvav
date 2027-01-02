#pragma once
#include "cpp_imports.h"
#include <algorithm>
#include <ranges>

namespace mamba::cpp::profiles {
    // These signatures are shared by the editor and the Clang call probe.
    // Conditions are Jvav expressions over the generated parameter names.
    inline constexpr std::string_view integers[] = {"int", "int64", "uint32", "uint64"};

    enum class obligation { total, ordered_bounds, representable_magnitudes };
    struct algorithm {
        std::string_view qualified;
        const char* parameters;
        unsigned arity;
        obligation proof;

        std::string name() const { return std::string(qualified.substr(qualified.rfind("::") + 2)); }
    };

    // Both absolute values must be representable in the common type.
    inline std::string_view representable_magnitudes(std::string_view type) {
        if (type == "int") return "arg0 > -2147483648 && arg1 > -2147483648";
        if (type == "int64") return "arg0 > -9223372036854775808 && arg1 > -9223372036854775808";
        return {};
    }

    inline constexpr algorithm integer_algorithms[] = {
#include <cpp_algorithm.inc>
    };

    struct value_operation {
        std::string_view owner, name, argument, result;
    };

    inline constexpr value_operation value_operations[] = {
#include <cpp_value.inc>
    };

    inline std::optional<std::string_view> safe_when(const call& query, std::string_view result) {
        constexpr std::string_view checked{};
        if (query.types.size() == 1 && query.kind != call_kind::function) {
            for (const auto& op : value_operations) {
                if (query.qualified != op.owner) continue;
                if (op.argument == "-" ? !query.arguments.empty() : query.arguments != query.types) continue;
                if (op.name == "-") {
                    if (query.kind == call_kind::constructor) return checked;
                } else if (query.kind == call_kind::method && query.name == op.name &&
                    result == (op.result == "T" ? std::string_view(query.types.front()) : op.result)) return checked;
            }
            return std::nullopt;
        }
        if (query.kind != call_kind::function || !std::ranges::contains(integers, result)) return std::nullopt;
        if (!std::ranges::all_of(query.arguments, [&](const auto& arg) { return arg == result; })) return std::nullopt;
        for (const auto& entry : integer_algorithms) {
            if (entry.qualified != query.qualified || entry.arity != query.arguments.size()) continue;
            switch (entry.proof) {
                case obligation::total: return checked;
                case obligation::ordered_bounds: return "arg1 <= arg2";
                case obligation::representable_magnitudes: return representable_magnitudes(result);
            }
        }
        return std::nullopt;
    }

    // Audited operations copy values across the boundary. Neither proxies
    // nor iterators can outlive a call. Clang still checks each instantiation.
#include <cpp_subscript.inc>

    enum class action { construct, call, read, write };
    struct method {
        std::string_view group, name, arguments, result;
        action kind;
        std::string_view guard;

        operation bind() const {
            operation op;
            if (kind != action::construct) {
                op.name = name;
                op.result = result;
            }
            if (arguments != "-") {
                for (const auto part : arguments | std::views::split(' ')) {
                    const std::string_view field(part.begin(), part.end());
                    const auto colon = field.find(':');
                    op.parameters.push_back({std::string(field.substr(0, colon)), std::string(field.substr(colon + 1))});
                }
            }
            op.receiver_guard = guard;
            if (kind == action::read) op.indexing = subscript::read;
            if (kind == action::write) op.indexing = subscript::write;
            return op;
        }
    };

    inline constexpr method methods[] = {
#include <cpp_method.inc>
    };

    struct sequence {
        const char *name, *owner, *header, *required_member;
        std::string_view groups;

        binding bind(const std::string& path) const {
            binding type{name, owner, 1, true, {path, std::string(owner) + "<T>"}};
            for (const auto part : groups | std::views::split(' ')) {
                const std::string_view group(part.begin(), part.end());
                for (const auto& op : methods)
                    if (op.group == group) type.operations.push_back(op.bind());
            }
            return type;
        }
    };

    inline constexpr sequence sequences[] = {
#include <cpp_sequence.inc>
    };

    // Paired source files keep the language-level declarations and the
    // C++ implementation together, including ordinary operator overloads.
    struct extension {
        const char* header;
        const char* native_type;
        std::initializer_list<std::pair<const char*, const char*>> required;
        std::initializer_list<const char*> names;
        std::string_view declarations, implementation;

        void emit(std::string& source, std::string& adapter, std::map<std::size_t, c_origin>& origins, const std::string& path) const {
            for (const auto& [name, qualified] : required) {
                constexpr std::string_view prefix = "constexpr val ";
                const auto offset = declarations.find(std::string(prefix) + name + ":");
                if (offset != std::string_view::npos)
                    origins.emplace(source.size() + offset + prefix.size(), c_origin{path, std::string(native_type) + "& " + qualified, std::string::npos});
            }
            source += declarations;
            adapter += implementation;
        }
    };

    inline constexpr std::string_view boundary =
#include <cpp_guard.inc>
        ;
    inline const extension extensions[] = {
#include <cpp_extension.inc>
    };
}
