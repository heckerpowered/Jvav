#include <code_analysis/binding/file_binding.h>
#include <messages.h>

#include <algorithm>
#include <iterator>

namespace mamba {
    // Encode resolved names, not type table indices. File and declaration
    // order must not affect the symbol chosen by separately emitted calls.
    void detail::append_overload_type(std::string& name, const declaration_index& declarations, type_symbol type) {
        const auto distinct = is_distinct_type(type);
        const auto spelling = declarations.spelling(type);
        name += distinct ? "$d" : "$t";
        for (const unsigned char c : spelling) {
            if (('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || ('0' <= c && c <= '9')) {
                name += c;
            } else {
                constexpr auto hex = "0123456789abcdef";
                name += '_';
                name += hex[c >> 4];
                name += hex[c & 15];
            }
        }
    }

    namespace {
        std::string overload_name(const compilation_context& context, symbol_id id) {
            const auto& item = context[id];
            if (!context.function_syntax(id).patterns.empty()) return context.template_key(id) + "$template";
            std::string name = item.name + "$overload";
            const auto& declaration = context.function_syntax(id);
            if (declaration.overloaded_operator == token_kind::index_get && declaration.has_receiver() && declaration.receiver_access != borrow_kind::none)
                name += declaration.receiver_access == borrow_kind::mut ? "$mut_this" : "$view_this";
            for (const auto param : std::get<function_symbol>(item.value).parameters) {
                const auto& symbol = context[param];
                const auto& value = std::get<parameter_symbol>(symbol.value);
                if (context.function_syntax(id).overloaded_operator != token_kind::bad_token && value.reference)
                    name += value.borrow == borrow_kind::mut ? "$mutref" : "$ref";
                detail::append_overload_type(name, context.declarations, value.type);
                // Distinct selectors can have identical erased argument types.
                // Keep both candidates until the normal label matcher runs.
                if (context.c_calls.objc_binding_file == id.file_index && context.function_syntax(id).owner.length)
                    name += "$label$" + symbol.name;
            }
            if (context.function_syntax(id).overloaded_operator == token_kind::conversion_operator)
                detail::append_overload_type(name, context.declarations, std::get<function_symbol>(item.value).return_type);
            return name;
        }

        void set_linkage(compilation_context& context, symbol_id id, std::string name) {
            auto& file = context.files[id.file_index];
            auto& fn = std::get<function_symbol>(file.symbols[id.index].value);
            fn.overload_linkage = std::move(name);
            for (std::size_t i = 0; i < fn.parameters.size(); ++i) {
                const auto helper = std::get<parameter_symbol>(context[fn.parameters[i]].value).default_function;
                if (helper) file.symbols[helper->index].name = context.linkage_name(id) + "$default$" + std::to_string(i);
            }
        }

        std::optional<symbol_id> add_overload(compilation_context& context, symbol_id first, symbol_id id) {
            const auto& previous = context.function_syntax(first);
            const auto& next = context.function_syntax(id);
            const auto& name = context[id].name;
            if (name == "main" || previous.external() || next.external() || (previous.is_static != next.is_static && next.overloaded_operator == token_kind::bad_token))
                return first;

            auto linkage = overload_name(context, id);
            const auto group = context.overloads.find(name);
            if (group == context.overloads.end()) {
                auto initial = overload_name(context, first);
                if (initial == linkage) return first;
                set_linkage(context, first, std::move(initial));
                context.overloads[name].push_back(first);
            } else if (context.linkage_name(first) == linkage) {
                return first;
            } else if (const auto it = context.functions.find(linkage); it != context.functions.end()) {
                return it->second;
            }
            context.functions.emplace(linkage, id);
            set_linkage(context, id, std::move(linkage));
            context.overloads.at(name).push_back(id);
            return {};
        }
    }

    void detail::publish_functions(compilation_context& context, std::span<const symbol_id> functions, std::string_view source, bool diagnose_duplicates) {
        auto hint = context.functions.end();
        for (const auto id : functions) {
            const auto& declaration = context[id];
            // An incremental compilation can remove the last sibling of a
            // cached function. Restore its original external name in that case.
            if (!std::get<function_symbol>(declaration.value).overload_linkage.empty()) {
                // An alias may already have requested this overload set.
                if (std::ranges::contains(context.function_overloads(id), id)) continue;
                set_linkage(context, id, {});
            }
            const auto count = context.functions.size();
            const auto it = context.functions.emplace_hint(hint, declaration.name, id);
            hint = std::next(it);
            std::optional<symbol_id> duplicate;
            if (context.functions.size() == count && it->second != id) duplicate = add_overload(context, it->second, id);
            if (diagnose_duplicates && (duplicate || context.declarations.types.contains(declaration.name))) {
                auto& file = context.files[id.file_index];
                const auto name = declaration.name.contains('$') ? declaration.name_span.text(source) : std::string_view(declaration.name);
                auto issue = binding_diagnostic::at(declaration.name_span, file.syntax.language, msg::duplicate_declaration, name);
                if (duplicate) issue.candidates.push_back(context.function_source(*duplicate));
                file.binding_diagnostics.push_back(std::move(issue));
            }
        }
    }

    type_symbol compilation_context::declaring_receiver(type_symbol receiver, symbol_id method) const {
        const auto& fn = function_syntax(method);
        if (!fn.has_receiver() || fn.extension || fn.interface_default) return receiver;
        for (auto type = receiver; is_native_type(type);) {
            const auto& record = declarations.native_definition(type);
            if (record.object || record.closure_environment) break;
            if (record.file_index == method.file_index) {
                const auto& syntax = files[record.file_index].syntax.tree[node_id{ record.node_index }];
                const auto* declaration = std::get_if<native_type_declaration>(&syntax.value);
                if (declaration && declaration->name.offset == fn.owner.offset) return type;
            }
            type = record.base;
        }
        return receiver;
    }

    std::optional<symbol_id> compilation_context::corresponding_function(const compilation_context& original, symbol_id id) const {
        const auto& name = original[id].name;
        const auto found = functions.find(name);
        if (found == functions.end()) return {};
        const auto group = function_overloads(found->second);
        if (group.empty() && original.function_overloads(id).empty()) return found->second;
        const auto key = overload_name(original, id);
        if (group.empty()) return overload_name(*this, found->second) == key ? std::optional(found->second) : std::nullopt;
        for (const auto candidate : group)
            if (linkage_name(candidate) == key) return candidate;
        return {};
    }
} // namespace mamba
