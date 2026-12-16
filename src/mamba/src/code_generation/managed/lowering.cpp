#include <code_generation/managed/module.h>
#include <code_generation/managed/binary.h>
#include <messages.h>

#include <algorithm>
#include <iterator>
#include <span>
#include <stdexcept>
#include <unordered_map>

#include <boost/nowide/utf/utf.hpp>

namespace mamba::managed {
    namespace {
        using enum type_symbol;
        using enum token_kind;

        opcode binary_operation(token_kind token) {
            switch (token) {
                case plus:           return opcode::add;
                case minus:          return opcode::subtract;
                case star:           return opcode::multiply;
                case slash:          return opcode::divide;
                case ampersand:      return opcode::bit_and;
                case token_kind::pipe: return opcode::bit_or;
                case hat:            return opcode::bit_xor;
                case double_equals:  return opcode::equal;
                case bang_equals:    return opcode::unequal;
                case less:           return opcode::less;
                case less_equals:    return opcode::less_equal;
                case greater:        return opcode::greater;
                case greater_equals: return opcode::greater_equal;
                default: throw std::logic_error("invalid binary operator");
            }
        }

        using indices = std::unordered_map<std::size_t, std::size_t>;

        struct file_layout {
            indices globals;
            std::optional<std::size_t> initializer;
        };

        class lowering {
        public:
            lowering(const compilation_context& context, const compilation_unit_result& file, const indices& globals, const std::map<std::string, std::size_t>& functions, method& body) :
                context(context), file(file), globals(globals), functions(functions), body(body) {}

            void emit(const control_flow_graph& graph, std::span<const symbol_id> parameters = {}) {
                // Slot indices are logical. Only the JVM expands double to two slots.
                for (const auto id : parameters) slots.emplace(id.index, slots.size());
                for (const auto& block : graph.blocks) {
                    if (!block.reachable) continue;
                    for (const auto node : block.operations) {
                        if (!std::holds_alternative<variable_declaration>(file.syntax.tree[node].value)) continue;
                        const auto id = file.symbol_for(node).value();
                        if (globals.contains(id.index)) continue;
                        slots.emplace(id.index, slots.size());
                        body.locals.push_back(std::get<variable_symbol>(context[id].value).type.value());
                    }
                }

                body.labels = graph.blocks.size();
                emit(opcode::jump, void_type, graph.entry.index);
                for (std::size_t i = 0; i < graph.blocks.size(); ++i) {
                    const auto& block = graph.blocks[i];
                    if (!block.reachable) continue;
                    // A transfer to the very next block is simple fallthrough.
                    if (body.code.back().op == opcode::jump && body.code.back().index == i) body.code.pop_back();
                    emit(opcode::label, void_type, i);
                    for (const auto node : block.operations) statement(node);
                    terminate(block.terminator);
                }
            }

        private:
            const compilation_context& context;
            const compilation_unit_result& file;
            const indices& globals;
            const std::map<std::string, std::size_t>& functions;
            method& body;
            indices slots;

            void emit(opcode op, type_symbol type = void_type, std::size_t index = 0) {
                body.code.push_back({ op, type, index });
            }

            void access(symbol_id id, type_symbol type, bool store) {
                if (const auto it = slots.find(id.index); it != slots.end()) {
                    emit(store ? opcode::store : opcode::load, type, it->second);
                } else {
                    emit(store ? opcode::store_static : opcode::load_static, type, globals.at(id.index));
                }
            }

            void statement(node_id node) {
                if (const auto* var = std::get_if<variable_declaration>(&file.syntax.tree[node].value)) {
                    expression(var->initializer);
                    access(file.symbol_for(node).value(), file.expression_for(var->initializer)->converted_type(), true);
                    return;
                }
                expression(node);
                const auto type = file.expression_for(node)->converted_type();
                if (type != void_type) emit(opcode::discard, type);
            }

            void terminate(const block_terminator& terminator) {
                if (const auto* edge = std::get_if<jump>(&terminator)) {
                    emit(opcode::jump, void_type, edge->target.index);
                    return;
                }
                if (const auto* branch = std::get_if<conditional_jump>(&terminator)) {
                    expression(branch->condition);
                    emit(opcode::if_true, boolean, branch->if_true.index);
                    emit(opcode::jump, void_type, branch->if_false.index);
                    return;
                }
                if (const auto* exit = std::get_if<return_terminator>(&terminator)) {
                    const auto& result = std::get<return_statement>(file.syntax.tree[exit->statement].value);
                    if (result.expression) expression(*result.expression);
                }
                emit(opcode::ret, body.result);
            }

            // depth counts live values below this expression. Two words per
            // value cover double, duplication and the temporaries used by !/~.
            void expression(node_id node, std::size_t depth = 0) {
                body.max_stack = std::max(body.max_stack, 2 * (depth + 2));
                std::vector<node_id> parents;
                while (std::holds_alternative<std::monostate>(file.expression_for(node)->constant)) {
                    const auto* binary = std::get_if<binary_expression>(&file.syntax.tree[node].value);
                    if (!binary) break;
                    parents.push_back(node);
                    node = binary->left;
                }
                value(node, *file.expression_for(node), depth);
                for (;;) {
                    if (file.expression_for(node)->conversion == implicit_conversion::integer_to_double) emit(opcode::to_double);
                    if (parents.empty()) return;
                    node = parents.back();
                    parents.pop_back();
                    const auto& binary = std::get<binary_expression>(file.syntax.tree[node].value);
                    if (binary.operation == double_ampersand || binary.operation == double_pipe) {
                        // Keep the left value on the taken edge. Otherwise
                        // replace it with the value of the right operand.
                        const auto join = body.labels++;
                        emit(opcode::duplicate, boolean);
                        emit(binary.operation == double_ampersand ? opcode::if_false : opcode::if_true, boolean, join);
                        emit(opcode::discard, boolean);
                        expression(binary.right, depth);
                        emit(opcode::label, void_type, join);
                    } else {
                        expression(binary.right, depth + 1);
                        emit(binary_operation(binary.operation), file.expression_for(node)->operation->operand_type);
                    }
                }
            }

            void value(node_id node, const bound_expression& bound, std::size_t depth) {
                if (!std::holds_alternative<std::monostate>(bound.constant)) {
                    emit(opcode::constant, bound.type, body.constants.size());
                    body.constants.push_back(bound.constant);
                    return;
                }
                const auto& syntax = file.syntax.tree[node].value;
                if (std::holds_alternative<name_expression>(syntax)) {
                    access(file.symbol_for(node).value(), bound.type, false);
                } else if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                    expression(group->expression, depth);
                } else if (const auto* call = std::get_if<call_expression>(&syntax)) {
                    const auto id = file.symbol_for(node).value();
                    if (context.function_syntax(id).external()) {
                        throw std::invalid_argument(file.syntax.language(msg::managed_external, context[id].name));
                    }
                    for (const auto argument : call->arguments) {
                        expression(argument, depth);
                        ++depth;
                    }
                    emit(opcode::call, bound.type, functions.at(context[id].name));
                } else if (const auto* assignment = std::get_if<assignment_expression>(&syntax)) {
                    const auto id = file.symbol_for(assignment->target).value();
                    if (bound.operation) access(id, bound.type, false);
                    expression(assignment->value, depth + bound.operation.has_value());
                    if (bound.operation) emit(binary_operation(bound.operation->operation), bound.operation->operand_type);
                    emit(opcode::duplicate, bound.type);
                    access(id, bound.type, true);
                } else if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
                    expression(unary->operand, depth);
                    switch (unary->operation) {
                        case plus:  return;
                        case minus: return emit(opcode::negate, bound.type);
                        case bang:  return emit(opcode::logical_not, boolean);
                        case tilde: return emit(opcode::complement, integer);
                        default: throw std::logic_error(file.syntax.language(msg::emit_expression));
                    }
                } else {
                    throw std::logic_error(file.syntax.language(msg::emit_expression));
                }
            }
        };

        module lower(const compilation_context& context, std::string_view name) {
            module program{ std::string(name) };
            std::vector<file_layout> files(context.files.size());
            std::map<std::string, std::size_t> functions;
            for (const auto& [spelling, id] : context.functions) {
                if (context.function_syntax(id).external()) continue;
                const auto& signature = std::get<function_symbol>(context[id].value);
                functions.emplace(spelling, program.methods.size());
                method body{ spelling, method_kind::function, signature.return_type };
                for (const auto param : signature.parameters) {
                    body.parameters.push_back(std::get<parameter_symbol>(context[param].value).type);
                }
                program.methods.push_back(std::move(body));
            }

            // Allocate every static field before any initializer can run.
            method startup{ "", method_kind::type_initializer, void_type };
            for (std::size_t i = 0; i < files.size(); ++i) {
                const auto& file = context.files[i];
                const auto& tree = file.syntax.tree;
                for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
                    if (!std::holds_alternative<variable_declaration>(tree[node].value)) continue;
                    const auto id = file.symbol_for(node).value();
                    const auto type = std::get<variable_symbol>(context[id].value).type.value();
                    const auto field = program.fields.size();
                    files[i].globals.emplace(id.index, field);
                    program.fields.push_back(type);
                    if (type == string) {
                        if (startup.constants.empty()) startup.constants.emplace_back(std::make_shared<const std::string>());
                        startup.code.push_back({ opcode::constant, string, 0 });
                        startup.code.push_back({ opcode::store_static, string, field });
                        startup.max_stack = 1;
                    }
                }
                if (const auto* graph = file.flow_for(tree.root)) {
                    files[i].initializer = program.methods.size();
                    method init{ "$init" + std::to_string(i), method_kind::file_initializer, void_type };
                    lowering(context, file, files[i].globals, functions, init).emit(*graph);
                    program.methods.push_back(std::move(init));
                }
            }
            for (const auto& [spelling, index] : functions) {
                const auto id = context.functions.at(spelling);
                const auto& signature = std::get<function_symbol>(context[id].value);
                const auto& file = context.files[id.file_index];
                const auto& graph = file.control_flow.at(signature.declaration.index);
                lowering(context, file, files[id.file_index].globals, functions, program.methods[index]).emit(graph, signature.parameters);
            }
            for (const auto& file : files) {
                if (file.initializer) startup.code.push_back({ opcode::call, void_type, *file.initializer });
            }
            if (!startup.code.empty()) {
                startup.code.push_back({ opcode::ret });
                program.methods.push_back(std::move(startup));
            }
            return program;
        }
    } // namespace

    std::u16string utf16(std::string_view value) {
        std::u16string result;
        auto cursor = value.begin();
        while (cursor != value.end()) {
            using namespace boost::nowide::utf;
            const auto ch = utf_traits<char>::decode(cursor, value.end());
            if (!is_valid_codepoint(ch)) throw std::range_error("UTF-8");
            utf_traits<char16_t>::encode(ch, std::back_inserter(result));
        }
        return result;
    }
} // namespace mamba::managed

namespace mamba {
    std::string emit_managed(const compilation_context& compilation, managed_target target, std::string_view name) {
        for (const auto& file : compilation.files) {
            for (const auto& diagnostic : diagnostics_for(file)) {
                if (diagnostic.severity == diagnostic_severity::error) throw std::invalid_argument(file.syntax.language(msg::frontend_errors));
            }
        }
        const auto language = compilation.files.empty() ? language_pack{} : compilation.files.front().syntax.language;
        if (name.empty() || name.find_first_of(".;[/\\:<>") != std::string_view::npos || name.find('\0') != std::string_view::npos) {
            throw std::invalid_argument(language(msg::managed_name, name));
        }
        try {
            if (target == managed_target::dotnet) {
                managed::utf16(name);
                managed::require_size(name.size() <= 1019);
            }
            const auto program = managed::lower(compilation, name);
            return target == managed_target::jvm ? managed::class_file(program) : managed::assembly(program);
        } catch (const std::length_error&) {
            throw std::runtime_error(language(msg::managed_limit));
        } catch (const std::range_error&) {
            throw std::runtime_error(language(msg::managed_utf8));
        }
    }
} // namespace mamba
