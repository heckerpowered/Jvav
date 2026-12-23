#include <code_analysis/binding/access.h>

#include <algorithm>

namespace mamba {
    using enum type_symbol;

    std::string_view visibility_spelling(member_visibility visibility) {
        using enum member_visibility;
        switch (visibility) {
            case public_: return "public";
            case protected_internal: return "protected internal";
            case internal: return "internal";
            case protected_: return "protected";
            case private_protected: return "private protected";
            case private_: return "private";
        }
        return {};
    }

    type_symbol member_access_scope::enclosing_type() const {
        if (implicit_owner != error) return implicit_owner;
        if (!caller || !access_owner.length) return error;
        const auto& fn = std::get<function_symbol>(context[*caller].value);
        if (context.function_syntax(*caller).constructor != constructor_kind::none) return fn.return_type;
        if (context.function_syntax(*caller).has_receiver() && !fn.parameters.empty()) return std::get<parameter_symbol>(context[fn.parameters.front()].value).type;
        bool ambiguous = false;
        return context.declarations.resolve(file.scope, access_owner.text(source), ambiguous);
    }

    bool member_access_scope::is_friend(const friend_declaration& grant, std::size_t owner_file) const {
        const auto& scope = context.files[owner_file].scope;
        auto matches = [&](std::string_view local) {
            const auto path = qualify(file.scope.name, local);
            if (grant.name == path) return true;
            if (grant.name != local) return false;
            return scope.name == file.scope.name || std::ranges::contains(scope.imports, file.scope.name);
        };
        if (implicit_owner != error) {
            const std::string_view path = context.declarations.native_definition(implicit_owner).name;
            return !grant.parameters && matches(short_name(path.substr(0, path.find('<'))));
        }
        if (!caller) return false;
        const auto owner = access_owner.text(source);
        const auto name = context[*caller].name_span.text(source);
        if (access_owner.length && !grant.parameters && matches(owner)) return true;
        if (!matches(access_owner.length ? qualify(owner, name) : std::string(name))) return false;
        if (!grant.parameters) return true;
        const auto& fn = std::get<function_symbol>(context[*caller].value);
        const auto params = std::span(fn.parameters).subspan(context.function_syntax(*caller).has_receiver());
        if (params.size() != grant.parameters->size()) return false;
        for (std::size_t i = 0; i < params.size(); ++i) {
            const auto& arg = grant.parameters->at(i);
            bool ambiguous = false;
            const auto required = context.declarations.resolve(scope, arg, ambiguous);
            const auto actual = std::get<parameter_symbol>(context[params[i]].value).type;
            if (ambiguous || (actual != required && context.declarations.spelling(actual) != arg)) return false;
        }
        return true;
    }

    bool member_access_scope::allows(member_visibility visibility, std::size_t owner_file, source_span owner, std::span<const friend_declaration> friends, type_symbol receiver) const {
        using enum member_visibility;
        if (visibility == public_) return true;
        if (access_owner.length && owner_file == file.scope.file_index && access_owner.offset == owner.offset) return true;
        const bool same_module = context.module(owner_file) == context.module(file.scope.file_index);
        if (same_module && (visibility == internal || visibility == protected_internal)) return true;
        if (std::ranges::any_of(friends, [&](const auto& grant) { return is_friend(grant, owner_file); })) return true;
        if (visibility == protected_ || visibility == protected_internal || (same_module && visibility == private_protected)) {
            const auto current = enclosing_type();
            if (is_native_type(current) && (receiver == error || context.declarations.derives(receiver, current))) {
                for (auto parent = context.declarations.native_definition(current).base; parent != error; parent = context.declarations.native_definition(parent).base) {
                    const auto& record = context.declarations.native_definition(parent);
                    if (record.file_index != owner_file) continue;
                    const auto& decl = std::get<native_type_declaration>(context.files[owner_file].syntax.tree[node_id{ record.node_index }].value);
                    if (decl.name.offset == owner.offset) return true;
                }
            }
        }
        return false;
    }

    bool member_access_scope::allows(const native_type& record, std::size_t field, type_symbol receiver) const {
        if (field >= record.visibility.size() || record.visibility[field] == member_visibility::public_) return true;
        const auto& tree = context.files[record.file_index].syntax.tree;
        const auto& declaration = std::get<native_type_declaration>(tree[node_id{ record.node_index }].value);
        return allows(record.visibility[field], record.file_index, declaration.name, declaration.fields->at(field).friends, receiver);
    }

    std::optional<inaccessible_member> member_access_scope::denied(type_symbol type, lifetime_operation operation) const {
        while (inline_optional(type) || is_fixed_array(type))
            type = inline_optional(type) ? element_type(type) : fixed_element(type);
        if (!is_native_type(type) || (is_class_type(type) && (operation != lifetime_operation::destroy || implicit_owner != error))) return {};
        const auto& record = context.declarations.native_definition(type);
        if (record.invalid_layout || record.recursive || record.incomplete || record.file_index >= context.files.size()) return {};
        const auto& tree = context.files[record.file_index].syntax.tree;
        if (record.node_index >= tree.nodes.size()) return {};
        const auto* decl = std::get_if<native_type_declaration>(&tree[node_id{ record.node_index }].value);
        if (!decl) return {};
        for (const auto& rule : decl->lifetime_permissions) {
            if (rule.operation == operation && !allows(rule.visibility, record.file_index, decl->name, rule.friends))
                return inaccessible_member{ type, rule.visibility };
        }
        if ((operation == lifetime_operation::copy && record.copy == special_member::custom) ||
            (operation == lifetime_operation::move && record.move == special_member::custom)) return {};
        // A generated operation accesses each subobject as a member of
        // the enclosing record, even when its caller is a friend as well.
        const member_access_scope member{ context, context.files[record.file_index], {}, {}, decl->name, type };
        if (is_struct_type(record.base)) {
            if (auto denied = member.denied(record.base, operation)) return denied;
        }
        for (std::size_t i = 0; i < record.fields.size(); ++i) {
            if (auto denied = member.denied(record.storage_type(i), operation)) return denied;
        }
        return {};
    }

    bool member_access_scope::allows(symbol_id method, type_symbol receiver) const {
        const auto& fn = context.function_syntax(method);
        return allows(fn.visibility, method.file_index, fn.owner, fn.friends, fn.has_receiver() ? receiver : error);
    }
}
