#include <code_analysis/binding/file_binding.h>
#include <code_analysis/standard_library.h>
#include <messages.h>

#include <algorithm>

namespace mamba::detail {
    namespace {
        bool matches(const compilation_context& context, symbol_id id, type_symbol receiver, type_symbol result, std::size_t arity) {
            const auto& declaration = context.function_syntax(id);
            const auto& fn = std::get<function_symbol>(context[id].value);
            if (declaration.external() || declaration.contracts.constant_time || !declaration.patterns.empty() || declaration.evaluation != evaluation_policy::ordinary ||
                fn.return_type != result || fn.parameters.size() != arity || !fn.is_noexcept() || fn.variadic || fn.noreturn ||
                fn.default_inputs || context[id].scalar) return false;
            for (std::size_t i = 0; i < arity; ++i) {
                const auto& param = std::get<parameter_symbol>(context[fn.parameters[i]].value);
                if (param.requires_constant || param.by_address() || context[fn.parameters[i]].scalar ||
                    param.type != (i == 0 ? receiver : type_symbol::integer)) return false;
            }
            return true;
        }

        bool owns_factory(const compilation_context& context, const namespace_scope& scope, symbol_id factory, type_symbol receiver) {
            const auto& declaration = context.function_syntax(factory);
            return is_class_type(receiver) && !declaration.external() && !declaration.has_constant_parameters() &&
                context.files[factory.file_index].scope.name == scope.name &&
                context.files[context.declarations.native_definition(receiver).file_index].scope.name == scope.name;
        }

        // A bundled rule relies on the original specializations in its own
        // namespace and imports. A replacement may have different effects.
        bool original_dependencies(const compilation_context& context, const namespace_scope& scope, const std::function<std::string_view(std::size_t)>& source) {
            auto bundled = [&](std::size_t index) {
                const auto text = source(index);
                return std::ranges::any_of(all_library_sources(), [&](const auto& entry) { return text == entry.text; });
            };
            if (!bundled(scope.file_index)) return true;
            for (const auto& file : context.files) {
                if ((file.scope.name == scope.name || std::ranges::contains(scope.imports, file.scope.name)) &&
                    !bundled(file.scope.file_index)) return false;
            }
            return true;
        }

        // Container growth and cleanup must not invoke a replacement allocator
        // or a user specialization that could invalidate the lending slots.
        std::optional<std::size_t> bundled_vector(const compilation_context& context, const std::function<std::string_view(std::size_t)>& source) {
            if (!context.declarations.namespaces.contains("std.collections")) return {};
            std::optional<std::size_t> vector;
            const auto library = all_library_sources();
            for (const auto& file : context.files) {
                if (!file.scope.name.starts_with("std.")) continue;
                const auto text = source(file.scope.file_index);
                auto it = std::ranges::find_if(library, [&](const auto& item) { return text == item.text; });
                if (it == library.end()) return {};
                if (std::string_view(it->path) == "stdlib/collections/vector.jvav") vector = file.scope.file_index;
            }
            return vector;
        }
    }

    void bind_loop_specializations(compilation_context& context, const std::function<std::string_view(std::size_t)>& source, std::span<const symbol_id> batches) {
        context.vector_source = bundled_vector(context, source);
        auto& rules = context.loop_specializations;
        rules.clear();
        for (const auto batch : batches) {
            const auto& declaration = context.function_syntax(batch);
            const auto& contracts = declaration.contracts;
            auto& owner = context.files[batch.file_index];
            const auto& scope = owner.scope;
            if (!original_dependencies(context, scope, source)) continue;
            const auto text = source(batch.file_index);
            const auto op = path_name(contracts.batch->operation.text(text));
            const auto dot = op.rfind('.');
            const auto space = dot == op.npos ? scope.name : op.substr(0, dot);
            bool ambiguous = false;
            const auto factory = scope.lookup_function(context.functions, path_name(contracts.batch->factory.text(text)), ambiguous);
            const auto receiver = factory == context.functions.end() ? type_symbol::error :
                std::get<function_symbol>(context[factory->second].value).return_type;
            // Only the owner of a class and its factory can supply this rule.
            if (ambiguous || factory == context.functions.end() || !context.function_overloads(factory->second).empty() ||
                !owns_factory(context, scope, factory->second, receiver) ||
                (space != scope.name && !std::ranges::contains(scope.imports, space)) ||
                !matches(context, batch, receiver, type_symbol::integer, 3) || !contracts.conditions.empty() ||
                !contracts.ownership.empty() || !contracts.memory.empty()) {
                owner.binding_diagnostics.push_back({ declaration.name, owner.syntax.language(msg::invalid_batch_specialization) });
                continue;
            }
            // Inspect instantiated definitions after overload and template selection.
            // A call to any other function, even with identical spelling, stays scalar.
            const auto member = short_name(op);
            for (const auto& [key, id] : context.functions) {
                if (context.files[id.file_index].scope.name != space) continue;
                const auto& scalar = context.function_syntax(id);
                if (scalar.name.text(source(id.file_index)) != member || (scalar.owner.length && !scalar.extension) ||
                    (scalar.contracts.file_private && id.file_index != batch.file_index) ||
                    !matches(context, id, receiver, type_symbol::boolean, 2)) continue;
                if (std::ranges::any_of(rules, [&](const auto& rule) { return rule.operation == id && rule.factory == factory->second; })) {
                    owner.binding_diagnostics.push_back({ contracts.batch->operation, owner.syntax.language(msg::duplicate_declaration, op) });
                    break;
                }
                rules.push_back({ id, factory->second, batch });
            }
        }
    }
}
