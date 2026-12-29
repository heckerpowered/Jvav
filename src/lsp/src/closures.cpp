#include <analysis.h>

#include <algorithm>

namespace jvav {
    using namespace mamba;

    symbol_id analysis::source_binding(symbol_id id) const {
        // Each nested closure can copy the previous closure's copy.
        while (true) {
            const auto& sources = files[id.file_index].capture_sources;
            const auto found = sources.find(id.index);
            if (found == sources.end()) return id;
            id = found->second;
        }
    }

    std::vector<std::string_view> analysis::lambda_parameter_names(std::size_t index, node_id expression) const {
        const auto& tree = context.files[index].syntax.tree;
        while (const auto* group = std::get_if<parenthesized_expression>(&tree[expression].value)) expression = group->expression;
        const auto* lambda = std::get_if<lambda_expression>(&tree[expression].value);
        if (!lambda) return {};
        const auto& declaration = std::get<function_declaration>(tree[lambda->declaration].value);
        std::vector<std::string_view> result;
        for (const auto& parameter : declaration.parameters) result.push_back(parameter.name.text(*files[index].text));
        return result;
    }

    std::string analysis::closure_signature(std::size_t index, std::size_t node) const {
        const auto& unit = context.files[index];
        const auto& tree = unit.syntax.tree;
        const auto& lambda = std::get<lambda_expression>(tree.nodes[node].value);
        const auto& decl = std::get<function_declaration>(tree[lambda.declaration].value);
        const auto bound = unit.closures.find(node);
        const auto* fn = bound == unit.closures.end() ? nullptr : std::get_if<function_symbol>(&context[bound->second.function].value);
        const auto& types = context.declarations;
        const std::string_view text = *files[index].text;
        std::string result = "(";
        for (std::size_t i = 0; i < decl.parameters.size(); ++i) {
            if (i) result += ", ";
            const auto& parameter = decl.parameters[i];
            result += parameter.name.text(text);
            const auto type = fn && i < fn->parameters.size() ? binding_type(fn->parameters[i]) : type_symbol::error;
            if (parameter.type.length && (node < tree.root.index || type == type_symbol::error))
                result.append(": ").append(parameter.type.text(text));
            else if (type != type_symbol::error) result += ": " + types.spelling(type);
        }
        result += ")";
        if (fn && fn->return_type != type_symbol::error) result += " -> " + types.spelling(fn->return_type);
        if (bound == unit.closures.end()) return result;
        const auto& captures = bound->second.captures;
        for (std::size_t i = 0; i < captures.size(); ++i) {
            const auto source = source_binding(captures[i].source);
            result += i ? ", " : "\n// Captures ";
            result += context[source].name;
            const auto type = binding_type(source);
            if (type != type_symbol::error) result += ": " + types.spelling(type);
        }
        return result;
    }

    void analysis::suggest_closure_locals(std::size_t index, std::size_t byte, std::map<std::string, symbol_id, std::less<>>& visible, const std::function<void(node_id)>& visit) const {
        const auto& unit = context.files[index];
        const auto& tree = unit.syntax.tree;
        const std::string_view text = *files[index].text;
        // Template source bindings are suggested before ordinary locals.
        for (const auto& [offset, local] : files[index].locals) {
            if (local.kind != binding_kind::closure_parameter || byte < offset || byte >= local.scope.offset + local.scope.length) continue;
            if (auto it = visible.find(local.name.text(text)); it != visible.end()) visible.erase(it);
        }
        // A lambda is an expression and can occur in any initializer or argument.
        // Visit enclosing expressions from outside in, in reverse postorder.
        for (auto it = unit.closures.rbegin(); it != unit.closures.rend(); ++it) {
            if (it->first >= tree.root.index) continue;
            const auto span = tree.nodes[it->first].span;
            const auto end = span.offset + span.length;
            if (byte <= span.offset) continue;
            if (byte >= end && (span.text(text).ends_with('}') || text.substr(end, byte - end).find_first_not_of(" \r\n\t") != text.npos)) continue;
            const auto& decl = context.function_syntax(it->second.function);
            if (!decl.name.length || byte < decl.name.offset + decl.name.length) continue;
            const auto& fn = std::get<function_symbol>(context[it->second.function].value);
            for (std::size_t i = 0; i < std::min(decl.parameters.size(), fn.parameters.size()); ++i) {
                const auto name = decl.parameters[i].name.text(text);
                if (!name.empty() && !mamba::symbol::implicit_local_name(name)) visible.insert_or_assign(std::string(name), fn.parameters[i]);
            }
            if (const auto* body = decl.body()) visit(*body);
        }
    }

    std::optional<source_span> analysis::local_rename_scope(symbol_id id) const {
        const auto& unit = context.files[id.file_index];
        const auto& tree = unit.syntax.tree;
        const auto& item = context[id];
        const auto* param = std::get_if<parameter_symbol>(&item.value);
        const auto* variable = std::get_if<variable_symbol>(&item.value);
        if (!param && !variable) return {};
        if (param) {
            const auto& lambdas = files[id.file_index].lambda_nodes;
            if (const auto it = lambdas.find(param->function.index); it != lambdas.end()) return tree.nodes[it->second].span;
            const auto& fn = std::get<function_symbol>(context[param->function].value);
            return tree[fn.declaration].span;
        }
        // A lowered iteration still spans the original trailing block.
        const auto& declaration = tree[variable->declaration];
        if (const auto* local = std::get_if<variable_declaration>(&declaration.value); local && local->iteration_parameter) return declaration.span;
        // The first enclosing block in postorder is the local's lexical scope.
        for (auto i = variable->declaration.index + 1; i < tree.root.index; ++i) {
            const auto& node = tree.nodes[i];
            if (!std::holds_alternative<block_statement>(node.value)) continue;
            if (node.span.offset <= item.name_span.offset && item.name_span.offset < node.span.offset + node.span.length) return node.span;
        }
        const auto& members = std::get<compilation_unit>(tree[tree.root].value).members;
        if (std::ranges::contains(members, variable->declaration.index, &node_id::index)) return source_span{ 0, files[id.file_index].text->size() };
        return {};
    }
} // namespace jvav
