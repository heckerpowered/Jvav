#pragma once

#include <code_analysis/compilation.h>

namespace mamba::detail {
    // The source must be owned by the embedded library for the lifetime of the compilation.
    void read_embedded_operations(compilation_unit_result& file, std::string_view source);
    void register_operations(compilation_unit_result& file, std::string_view source);

    inline std::string_view operation(const compilation_context& context, symbol_id id, std::string_view kind) {
        const auto& file = context.files[id.file_index];
        if (file.operations.empty() || !std::holds_alternative<function_symbol>(context[id].value)) return {};
        const auto& syntax = context.function_syntax(id);
        const auto& origin = syntax.template_origin ? std::get<function_declaration>(file.syntax.tree[*syntax.template_origin].value) : syntax;
        return file.operation(origin.name, kind);
    }

    // Only explicitly audited operations may loop over public lengths
    // when called from a constant_time function.
    inline bool public_length_primitive(const compilation_context& context, symbol_id id) {
        return !context.files[id.file_index].syntax.tree.primitive_annotations.empty() &&
               operation(context, id, "native_kernel").starts_with("public_length.");
    }

    inline bool provides_model(const compilation_unit_result& file, std::string_view layout) {
        return std::ranges::any_of(file.operations, [&](const auto& item) {
            return item.second.kind == "storage_model" && item.second.argument == layout;
        });
    }

    inline std::string_view model(const compilation_context& context, const native_type& record, std::string_view kind = "storage_model") {
        if (record.file_index >= context.files.size()) return {};
        const auto& file = context.files[record.file_index];
        if (file.operations.empty() || record.node_index >= file.syntax.tree.nodes.size()) return {};
        const auto* declaration = std::get_if<native_type_declaration>(&file.syntax.tree[node_id{record.node_index}].value);
        return declaration ? file.operation(declaration->name, kind) : std::string_view{};
    }

    inline std::string_view enum_operation(const compilation_context& context, const enumeration& type, std::string_view kind) {
        if (type.file_index >= context.files.size()) return {};
        const auto& file = context.files[type.file_index];
        if (file.operations.empty() || type.node_index >= file.syntax.tree.nodes.size()) return {};
        const auto* declaration = std::get_if<enum_declaration>(&file.syntax.tree[node_id{type.node_index}].value);
        return declaration ? file.operation(declaration->name, kind) : std::string_view{};
    }

    inline std::string_view field_operation(const compilation_context& context, const native_type& record, std::size_t index, std::string_view kind) {
        if (record.file_index >= context.files.size()) return {};
        const auto& file = context.files[record.file_index];
        if (file.operations.empty() || record.node_index >= file.syntax.tree.nodes.size()) return {};
        const auto* declaration = std::get_if<native_type_declaration>(&file.syntax.tree[node_id{record.node_index}].value);
        if (!declaration || !declaration->fields || index >= declaration->fields->size()) return {};
        return file.operation((*declaration->fields)[index].name, kind);
    }
}
